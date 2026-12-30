// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ProjectUtils.h"

#include "FileUtils.h"
#include "Out.h"
#include "Catalog.h"
#include "Stream.h"
#include "shaders.h"
#include "graph/Graph.h"
#include "logic/LogicGraphCompiler.h"
#include "shader/ShaderParameterParser.h"
#include "util/Util.h"
#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <unordered_set>

#include "component/ActionComponent.h"
#include "component/AnimationComponent.h"
#include "component/BoneComponent.h"
#include "component/Bone2DComponent.h"
#include "component/BundleComponent.h"
#include "component/Ragdoll2DComponent.h"
#include "component/Skin2DComponent.h"
#include "component/ButtonComponent.h"
#include "component/ModelComponent.h"
#include "component/Transform.h"
#include "component/MeshComponent.h"
#include "component/SkyComponent.h"
#include "component/FogComponent.h"
#include "component/LightComponent.h"
#include "component/CameraComponent.h"
#include "component/SpriteComponent.h"
#include "component/PointsComponent.h"
#include "component/LinesComponent.h"
#include "component/TerrainComponent.h"
#include "component/SoundComponent.h"
#include "component/UIContainerComponent.h"
#include "component/UIComponent.h"
#include "component/TextComponent.h"
#include "component/TextEditComponent.h"
#include "component/ImageComponent.h"
#include "component/PanelComponent.h"
#include "component/ScrollbarComponent.h"
#include "component/ScrollViewComponent.h"
#include "component/ProgressbarComponent.h"
#include "component/PolygonComponent.h"
#include "component/MeshPolygonComponent.h"
#include "component/Body2DComponent.h"
#include "subsystem/UISystem.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/PhysicsSystem.h"
#include "component/Body3DComponent.h"
#include "component/Joint2DComponent.h"
#include "component/Joint3DComponent.h"

#include "component/TilemapComponent.h"
#include "component/InstancedMeshComponent.h"
#include "command/type/AddComponentCmd.h"
#include "command/type/MultiPropertyCmd.h"
#include "command/type/PropertyCmd.h"

#include "EntityHandle.h"
#include "Object.h"
#include "Mesh.h"
#include "Shape.h"
#include "Model.h"
#include "Points.h"
#include "Sprite.h"
#include "Light.h"
#include "Camera.h"

#include "resources/sky/Daylight_Box_Back_png.h"
#include "resources/sky/Daylight_Box_Bottom_png.h"
#include "resources/sky/Daylight_Box_Front_png.h"
#include "resources/sky/Daylight_Box_Left_png.h"
#include "resources/sky/Daylight_Box_Right_png.h"
#include "resources/sky/Daylight_Box_Top_png.h"

using namespace doriax;

static void parseLuaPropertiesTable(lua_State* L, ScriptEntry& entry);

namespace {

bool splitTrailingDuplicateNumber(const std::string& name, std::string& baseName, size_t& nextNumber){
    size_t end = name.find_last_not_of(' ');
    if (end == std::string::npos || !std::isdigit(static_cast<unsigned char>(name[end])))
        return false;

    size_t start = end;
    while (start > 0 && std::isdigit(static_cast<unsigned char>(name[start - 1]))) {
        start--;
    }

    if (start == 0 || name[start - 1] != ' ' || start - 1 == 0)
        return false;

    size_t value = 0;
    constexpr size_t maxValue = std::numeric_limits<size_t>::max();
    for (size_t i = start; i <= end; i++) {
        size_t digit = static_cast<size_t>(name[i] - '0');
        if (value > (maxValue - digit) / 10)
            return false;

        value = value * 10 + digit;
    }

    if (value == maxValue)
        return false;

    baseName = name.substr(0, start - 1);
    nextNumber = std::max<size_t>(2, value + 1);
    return true;
}

}

Texture editor::ProjectUtils::edgeClampedTexture(const std::string& path) {
    Texture texture(path);
    texture.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    texture.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    return texture;
}

void editor::ProjectUtils::addSheetFramesCmds(Project* project, uint32_t sceneId, Entity entity, const PackedSheet& packed,
                                              const std::vector<const SheetFrame*>& frames, MultiPropertyCmd* multiCmd) {
    if (frames.empty()) {
        return;
    }

    const auto toVector4 = [](const Rect& rect) {
        return Vector4(rect.getX(), rect.getY(), rect.getWidth(), rect.getHeight());
    };
    const ComponentType cpType = ComponentType::SpriteComponent;
    const SpriteComponent& sprite = project->getScene(sceneId)->scene->getComponent<SpriteComponent>(entity);

    unsigned int count = sprite.numFramesRect;
    for (const SheetFrame* frame : frames) {
        const std::string prefix = "framesRect[" + std::to_string(count++) + "]";
        multiCmd->addPropertyCmd<std::string>(project, sceneId, entity, cpType, prefix + ".name", frame->name);
        multiCmd->addPropertyCmd<Vector4>(project, sceneId, entity, cpType, prefix + ".rect", toVector4(frame->rect));
        multiCmd->addPropertyCmd<Vector4>(project, sceneId, entity, cpType, prefix + ".region", toVector4(frame->region));
    }
    multiCmd->addPropertyCmd<unsigned int>(project, sceneId, entity, cpType, "numFramesRect", count);

    if (sprite.numFramesRect > 0) {
        return;
    }
    const SheetFrame* first = frames[0];
    multiCmd->addPropertyCmd<Vector4>(project, sceneId, entity, ComponentType::MeshComponent, "submeshes[0].textureRect",
        Vector4(first->rect.getX() / packed.width, first->rect.getY() / packed.height,
                first->rect.getWidth() / packed.width, first->rect.getHeight() / packed.height));
    multiCmd->addPropertyCmd<Vector4>(project, sceneId, entity, cpType, "frameRegion", toVector4(first->region));
    multiCmd->addPropertyCmd<unsigned int>(project, sceneId, entity, cpType, "width", first->width);
    multiCmd->addPropertyCmd<unsigned int>(project, sceneId, entity, cpType, "height", first->height);
}

std::vector<editor::ProjectUtils::UIFrame> editor::ProjectUtils::getUIFrames(EntityRegistry* registry, Entity entity) {
    std::vector<UIFrame> frames;
    const std::string sheetPath = getShownSheet(registry, entity);
    const std::string shownTexture = getShownTexture(registry, entity).second;
    if (ImageComponent* image = registry->findComponent<ImageComponent>(entity)) {
        frames.push_back({ComponentType::ImageComponent, "frame", &image->frame, shownTexture, sheetPath});
    }
    if (ButtonComponent* button = registry->findComponent<ButtonComponent>(entity)) {
        const auto add = [&](const std::string& state, SpriteFrameData& frame, const Texture& texture) {
            // a state without its own texture keeps the normal one
            const bool own = !texture.getPath().empty();
            frames.push_back({ComponentType::ButtonComponent, "frame" + state, &frame, own ? "texture" + state : shownTexture,
                              own ? SpriteSheet::getSheetPath(texture.getPath()) : sheetPath});
        };
        add("Hovered", button->frameHovered, button->textureHovered);
        add("Pressed", button->framePressed, button->texturePressed);
        add("Disabled", button->frameDisabled, button->textureDisabled);
    }
    return frames;
}

void editor::ProjectUtils::addUIFrameCmds(Project* project, uint32_t sceneId, Entity entity, ComponentType component, const std::string& property,
                                          const SheetFrame* frame, MultiPropertyCmd* multiCmd) {
    SpriteFrameData shown = component == ComponentType::ImageComponent ? ImageComponent().frame : SpriteFrameData::none();
    if (frame) {
        shown = {frame->name, frame->rect, frame->region};
    }
    multiCmd->addPropertyCmd<std::string>(project, sceneId, entity, component, property + ".name", shown.name);
    multiCmd->addPropertyCmd<Vector4>(project, sceneId, entity, component, property + ".rect", shown.rect.getVector());
    multiCmd->addPropertyCmd<Vector4>(project, sceneId, entity, component, property + ".region", shown.region.getVector());
}

std::vector<SpriteFrameData> editor::ProjectUtils::getAnimationFrames(Project* project, EntityRegistry* registry, Entity target) {
    if (const ImageComponent* image = registry->findComponent<ImageComponent>(target)) {
        const std::string sheetPath = image->frames.empty() ? getShownSheet(registry, target) : "";
        const PackedSheet* packed = sheetPath.empty() ? nullptr : project->getPackedSheet(sheetPath);
        return packed ? packed->getSpriteFrames() : image->frames;
    }
    if (const SpriteComponent* sprite = registry->findComponent<SpriteComponent>(target)) {
        return std::vector<SpriteFrameData>(sprite->framesRect.data(), sprite->framesRect.data() + sprite->numFramesRect);
    }
    return {};
}

std::set<Entity> editor::ProjectUtils::getAnimatedEntities(EntityRegistry* registry) {
    std::set<Entity> targets;
    auto animations = registry->getComponentArray<SpriteAnimationComponent>();
    for (size_t i = 0; i < animations->size(); i++) {
        if (const ActionComponent* action = registry->findComponent<ActionComponent>(animations->getEntity(i))) {
            targets.insert(action->target);
        }
    }
    return targets;
}

void editor::ProjectUtils::addAnimationFramesCmd(Project* project, uint32_t sceneId, Entity target, MultiPropertyCmd* multiCmd) {
    Scene* scene = project->getScene(sceneId)->scene;
    const ImageComponent* image = scene->findComponent<ImageComponent>(target);
    if (image && image->frames.empty()) {
        multiCmd->addPropertyCmd<std::vector<SpriteFrameData>>(project, sceneId, target, ComponentType::ImageComponent, "frames",
            getAnimationFrames(project, scene, target));
    }
}

std::pair<editor::ComponentType, std::string> editor::ProjectUtils::getShownTexture(EntityRegistry* registry, Entity entity) {
    if (registry->findComponent<ButtonComponent>(entity)) {
        return {ComponentType::ButtonComponent, "textureNormal"};
    }
    return {ComponentType::UIComponent, "texture"};
}

std::string editor::ProjectUtils::getShownSheet(EntityRegistry* registry, Entity entity) {
    const UIComponent* ui = registry->findComponent<UIComponent>(entity);
    const ButtonComponent* button = registry->findComponent<ButtonComponent>(entity);
    // a button without its own takes the one of the image when it loads
    if (button && !button->textureNormal.empty()) {
        return SpriteSheet::getSheetPath(button->textureNormal.getPath());
    }
    return ui ? SpriteSheet::getSheetPath(ui->texture.getPath()) : "";
}

void editor::ProjectUtils::addTextureCmds(Project* project, uint32_t sceneId, Entity entity, ComponentType component, const std::string& property,
                                          const Texture& texture, MultiPropertyCmd* multiCmd, std::function<void()> onValueChanged) {
    multiCmd->addPropertyCmd<Texture>(project, sceneId, entity, component, property, texture, onValueChanged);

    Scene* scene = project->getScene(sceneId)->scene;
    const ImageComponent* image = scene->findComponent<ImageComponent>(entity);
    if (!image) {
        return;
    }

    const std::string sheetPath = SpriteSheet::getSheetPath(texture.getPath());
    const bool shownChanged = getShownTexture(scene, entity) == std::make_pair(component, property);
    for (const UIFrame& frame : getUIFrames(scene, entity)) {
        std::string newSheet = frame.sheetPath;
        if (component == frame.component && property == "texture" + frame.property.substr(std::string("frame").size())) {
            // a state that loses its texture is back to the normal one
            newSheet = texture.getPath().empty() ? getShownSheet(scene, entity) : sheetPath;
        } else if (shownChanged && property == frame.textureProperty) {
            newSheet = sheetPath;
        }
        if (newSheet == frame.sheetPath) {
            continue;
        }

        const PackedSheet* packed = newSheet.empty() ? nullptr : project->getPackedSheet(newSheet);
        addUIFrameCmds(project, sceneId, entity, frame.component, frame.property, packed ? packed->findFrame(frame.frame->name) : nullptr, multiCmd);
        if (frame.frame == &image->frame && !image->frames.empty()) {
            multiCmd->addPropertyCmd<std::vector<SpriteFrameData>>(project, sceneId, entity, ComponentType::ImageComponent, "frames",
                packed ? packed->getSpriteFrames() : std::vector<SpriteFrameData>());
        }
    }
}

bool editor::ProjectUtils::isEdgeClampedSlot(Scene* scene, Entity entity, ComponentType component, const std::string& property) {
    if (component == ComponentType::UIComponent)
        return property == "texture";
    if (component == ComponentType::ButtonComponent)
        return true;
    const std::string base = "baseColorTexture";
    if (component == ComponentType::MeshComponent && property.size() >= base.size() &&
            property.compare(property.size() - base.size(), base.size(), base) == 0) {
        return scene->findComponent<SpriteComponent>(entity) || scene->findComponent<TilemapComponent>(entity) ||
            scene->findComponent<MeshPolygonComponent>(entity);
    }
    return false;
}

Texture editor::ProjectUtils::slotTexture(Scene* scene, Entity entity, ComponentType component, const std::string& property, const std::string& path) {
    // no path clears the slot, keeping its clamp
    Texture texture = path.empty() ? Texture() : Texture(path);
    if (component == ComponentType::TerrainComponent && property == "heightMap") {
        texture.setHeightMapMode(true);
    }
    if (isEdgeClampedSlot(scene, entity, component, property)) {
        texture.setWrapU(TextureWrap::CLAMP_TO_EDGE);
        texture.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    }
    return texture;
}

void editor::ProjectUtils::setDefaultSkyTexture(Texture& outTexture) {
    // decoded once, the textures only point to the pixels
    static TextureData skyBack(Daylight_Box_Back_png, Daylight_Box_Back_png_len);
    static TextureData skyBottom(Daylight_Box_Bottom_png, Daylight_Box_Bottom_png_len);
    static TextureData skyFront(Daylight_Box_Front_png, Daylight_Box_Front_png_len);
    static TextureData skyLeft(Daylight_Box_Left_png, Daylight_Box_Left_png_len);
    static TextureData skyRight(Daylight_Box_Right_png, Daylight_Box_Right_png_len);
    static TextureData skyTop(Daylight_Box_Top_png, Daylight_Box_Top_png_len);

    outTexture.setId("editor:resources:default_sky");
    outTexture.setCubeDatas("editor:resources:default_sky", skyFront, skyBack, skyLeft, skyRight, skyTop, skyBottom);
}

namespace {

// a safe filename from an entity or scene label
std::string sanitizeShaderName(const std::string& desiredName) {
    std::string name;
    for (char c : desiredName) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
            name += c;
    }
    if (name.empty() || !(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_'))
        name = "shader" + name;
    return name;
}

// writes a shader file under a free name; empty on failure
std::string writeShaderFile(const std::filesystem::path& projectRoot, const std::string& desiredName, const std::string& content, const std::string& extension = ".glsl") {
    const std::filesystem::path dirRel = "shaders";
    const std::string baseName = sanitizeShaderName(desiredName);
    std::string name = baseName;
    int suffix = 2;
    // engine shader paths count as taken
    auto taken = [&](const std::string& candidate) {
        return std::filesystem::exists(projectRoot / dirRel / (candidate + extension)) ||
            editor::ProjectUtils::isEngineShader((dirRel / (candidate + extension)).generic_string());
    };
    while (taken(name))
        name = baseName + std::to_string(suffix++);

    std::error_code ec;
    std::filesystem::create_directories(projectRoot / dirRel, ec);
    std::ofstream file(projectRoot / dirRel / (name + extension), std::ios::binary);
    if (ec || !file)
        return "";

    file << content;
    return file ? (dirRel / (name + extension)).generic_string() : "";
}

}

std::string editor::ProjectUtils::getShaderTemplate(ShaderType shaderType) {
    switch (shaderType) {
        case ShaderType::UI:
            return R"(// Hooks of a UI shader. Declared values are read as params.name.
#pragma shader ui

#pragma stage vertex
#pragma param float sway = 0 [0, 20] "Sideways sway of the vertices, in world units"

// offset of each vertex, in world units
vec3 getVertexOffset(VertexContext context){
    return vec3(sin(Engine.time * 3.0 + context.worldPosition.y * 0.05) * params.sway, 0.0, 0.0);
}

#pragma stage fragment
#pragma param vec4 shine = 1, 1, 1, 0.6 color "Color of the band that sweeps across"
#pragma param float speed = 0.5 [0, 4] "Sweeps per second"

// final color, linear: the tint times the texture and the vertex color
vec4 getColor(FragmentContext context, vec4 color){
    float band = 1.0 - smoothstep(0.0, 0.1, abs(fract(context.uv1.x - Engine.time * params.speed) - 0.5));
    return vec4(mix(color.rgb, params.shine.rgb, band * params.shine.a), color.a);
}
)";
        case ShaderType::POINTS:
            return R"(// Hooks of a points shader. Declared values are read as params.name.
#pragma shader points

#pragma stage vertex
#pragma param float rise = 0 [0, 5] "Height the points drift up, in world units"

// offset of each point, in world units
vec3 getVertexOffset(VertexContext context){
    return vec3(0.0, fract(Engine.time * 0.2 + context.worldPosition.x) * params.rise, 0.0);
}

#pragma stage fragment
#pragma param float softness = 0.3 [0, 1] "Width of the faded rim"

// final color, linear: the texture times the vertex color
vec4 getColor(FragmentContext context, vec4 color){
    float rim = 1.0 - smoothstep(0.5 - params.softness * 0.5, 0.5, length(context.uv1 - 0.5));
    return vec4(color.rgb, color.a * rim);
}
)";
        case ShaderType::LINES:
            return R"(// Hooks of a lines shader. Declared values are read as params.name.
#pragma shader lines

#pragma stage fragment
#pragma param float pulse = 0.5 [0, 1] "Strength of the light running along the lines"
#pragma param float speed = 1 [0, 10] "Pulses per second"

// final color, linear: the vertex color
vec4 getColor(FragmentContext context, vec4 color){
    float wave = 0.5 + 0.5 * sin(6.2832 * (Engine.time * params.speed - length(context.worldPosition) * 0.2));
    return vec4(color.rgb * mix(1.0, wave * 2.0, params.pulse), color.a);
}
)";
        case ShaderType::SKYBOX:
            return R"(// Hooks of a sky shader. Declared values are read as params.name.
#pragma shader sky

#pragma stage fragment
#pragma param vec3 sunDirection = 0.3, 0.5, -0.8 "Direction to the sun, in the sky's space"
#pragma param vec4 sunColor = 1, 0.9, 0.7, 1 color "Color of the sun disk"
#pragma param float sunSize = 0.02 [0, 0.2] "Angular radius of the disk"

// final color, linear: the cube map times the sky color
vec4 getColor(FragmentContext context, vec4 color){
    float facing = dot(normalize(context.direction), normalize(params.sunDirection));
    float disk = smoothstep(cos(params.sunSize * 1.2), cos(params.sunSize), facing);
    return vec4(color.rgb + params.sunColor.rgb * params.sunColor.a * disk * 10.0, color.a);
}
)";
        case ShaderType::WATER:
            return R"(// Hooks of a water shader. Declared values are read as params.name.
#pragma shader water

#pragma stage fragment
#pragma param vec4 tint = 0.8, 1, 0.9, 1 color "Color the water is multiplied by"

// final color, linear, after lighting and fog
vec4 getColor(FragmentContext context, vec4 color){
    return vec4(color.rgb * params.tint.rgb, color.a);
}
)";
        case ShaderType::POSTPROCESS:
            return R"(// Hooks of a post-process pass. Declared values are read as params.name.
#pragma shader postprocess

#pragma stage fragment
#pragma param float vignette = 0.3 [0, 1] "Darkening toward the corners"
#pragma param float saturation = 1.1 [0, 2] "Color strength"

// the new color of the pixel, linear; color is the scene there
vec4 getColor(FragmentContext context, vec4 color){
    float luma = dot(color.rgb, vec3(0.2126, 0.7152, 0.0722));
    vec3 graded = mix(vec3(luma), color.rgb, params.saturation);
    vec2 fromCenter = context.uv - 0.5;
    graded *= 1.0 - params.vignette * smoothstep(0.1, 0.5, dot(fromCenter, fromCenter));
    return vec4(graded, color.a);
}
)";
        default:
            return R"(// Hooks of a mesh shader, run in every pass. Declared values are read as params.name.
#pragma shader mesh

#pragma stage vertex
#pragma param float waveHeight = 0.2 [0, 2] "Height of the waves in world units"
#pragma param float waveSpeed = 2 [0, 10] "Waves per second"

// offset of each vertex, in world units
vec3 getVertexOffset(VertexContext context){
    return vec3(0.0, sin(Engine.time * params.waveSpeed + context.worldPosition.x) * params.waveHeight, 0.0);
}

#pragma stage fragment
#pragma param float cutHeight = 1000 "World height above which the mesh is cut away"
#pragma param float cutSoftness = 0.2 [0, 5] "Width of the dithered band above the cut"
#pragma coverage_shadows apply

// share of each fragment that stays, 0 to 1
float getCoverage(FragmentContext context){
    return coverageBelowHeight(context.worldPosition, params.cutHeight, params.cutSoftness);
}
)";
    }
}

std::string editor::ProjectUtils::writeShaderTemplate(const std::filesystem::path& projectRoot, const std::string& desiredName, ShaderType shaderType) {
    return writeShaderFile(projectRoot, desiredName, getShaderTemplate(shaderType));
}

std::string editor::ProjectUtils::getShaderGraphTemplate(ShaderType shaderType) {
    const std::string type = ShaderParameterParser::getShaderFileType(shaderType);
    GraphDocument graph;
    graph.kind = "shader";
    graph.type = type;
    graph.addNode("output/" + type, Vector2(300.0f, 0.0f));
    return graph.write();
}

std::string editor::ProjectUtils::getShaderFunctionTemplate() {
    GraphDocument graph;
    graph.kind = "shader";
    graph.type = "function";
    const int input = graph.addNode("function/input", Vector2(0.0f, 0.0f));
    const int output = graph.addNode("function/output", Vector2(300.0f, 0.0f));
    graph.connect(input, "out", output, "value");
    return graph.write();
}

std::string editor::ProjectUtils::getLogicGraphTemplate() {
    GraphDocument graph;
    graph.kind = "logic";
    graph.type = "script";
    graph.addNode("event/start", Vector2(0.0f, 0.0f));
    graph.addNode("event/Engine.onUpdate", Vector2(0.0f, 160.0f));
    return graph.write();
}

namespace {

    // the graph text and compiler version, as a stamp; raise it when the written code changes
    std::string logicStamp(const std::string& graphText) {
        constexpr int compilerVersion = 14;
        uint64_t hash = 1469598103934665603ull;
        for (unsigned char c : graphText) {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        char buffer[40];
        snprintf(buffer, sizeof(buffer), "[%d:%016llx]", compilerVersion, (unsigned long long)hash);
        return buffer;
    }

    struct LogicBuild {
        std::filesystem::file_time_type graphTime;
        std::string language;        // the graph's own, empty for the project's
        editor::LogicLanguage built = editor::LogicLanguage::LUA;
        bool checked = false;        // whether its script was looked at
        std::string error;
    };

    std::mutex logicBuildMutex;
    // graphs by path, read again when their file changes
    std::map<std::string, LogicBuild> logicBuilds;

    editor::LogicLanguage logicLanguage(const editor::Project* project, const std::string& own) {
        editor::LogicLanguage language = project->getLogicLanguage();
        editor::LogicGraphCompiler::findLanguage(own, language);
        return language;
    }

    // written only when it differs, so builds stay incremental
    bool writeScriptFile(const std::filesystem::path& file, const std::string& text) {
        std::ifstream existing(file, std::ios::binary);
        std::stringstream held;
        held << existing.rdbuf();
        existing.close();
        if (existing && held.str() == text)
            return true;
        // replaced whole, never read half written
        return editor::FileUtils::writeFileReplacing(file, text);
    }

}

editor::LogicLanguage editor::ProjectUtils::getLogicLanguage(const Project* project, const GraphDocument& graph) {
    return logicLanguage(project, graph.language);
}

editor::LogicLanguage editor::ProjectUtils::getLogicLanguage(const Project* project, const std::filesystem::path& graph) {
    const std::filesystem::path fullPath = project->resolveLuaPath(project->normalizeToLuaRelative(graph));
    std::lock_guard<std::mutex> lock(logicBuildMutex);
    std::error_code ec;
    const auto graphTime = std::filesystem::last_write_time(fullPath, ec);
    LogicBuild& known = logicBuilds[fullPath.string()];
    if (ec || known.graphTime != graphTime) {
        std::ifstream file(fullPath, std::ios::binary);
        std::stringstream text;
        text << file.rdbuf();
        GraphDocument document;
        std::string problem;
        known = LogicBuild();
        known.graphTime = graphTime;
        if (document.read(text.str(), problem))
            known.language = document.language;
    }
    return logicLanguage(project, known.language);
}

editor::GraphResult editor::ProjectUtils::compileLogicGraph(const Project* project, const GraphDocument& graph, const std::filesystem::path& path) {
    // the errors of its script name it as Output finds it
    const std::string name = FileUtils::pathToGenericUtf8(project->normalizeToProjectRelative(path));
    return LogicGraphCompiler::compile(graph, name, LogicGraphCompiler::getModuleName(name), getLogicLanguage(project, graph));
}

std::filesystem::path editor::ProjectUtils::getLogicScriptPath(const Project* project, const std::filesystem::path& graph, LogicLanguage language) {
    // mirrors the graph's path under the Lua directory
    std::filesystem::path script = project->normalizeToLuaRelative(project->resolveLuaPath(project->normalizeToLuaRelative(graph)));
    if (script.empty() || script.is_absolute() || *script.begin() == "..")
        return {};
    // a C++ file has the name of its class
    if (language == LogicLanguage::CPP)
        script.replace_filename(LogicGraphCompiler::getClassName(script.stem().string()) + ".cpp");
    else
        script.replace_extension(".lua");
    return project->getProjectInternalPath() / "generated" / "logic" / script;
}

std::filesystem::path editor::ProjectUtils::findLogicGraph(const Project* project, const std::filesystem::path& script) {
    const std::filesystem::path relative = script.lexically_relative(project->getProjectInternalPath() / "generated" / "logic");
    if (relative.empty() || *relative.begin() == "..")
        return {};
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(project->getLuaPath() / relative.parent_path(), ec))
        if (Util::isLogicGraphFile(entry.path().string()) && getLogicScriptPath(project, entry.path(), LogicLanguage::CPP) == script)
            return entry.path();
    return {};
}

bool editor::ProjectUtils::writeLogicScript(const Project* project, const std::filesystem::path& graph, const std::string& graphText, const GraphResult& compiled,
                                            LogicLanguage language, std::string& error) {
    const std::filesystem::path script = getLogicScriptPath(project, graph, language);
    if (script.empty()) {
        error = graph.filename().string() + " is outside the project's Lua directory, where a logic graph has to be";
        return false;
    }
    // the first line says what it was written from
    const std::string stamp = " " + logicStamp(graphText);
    auto stamped = [&](std::string text) {
        text.insert(std::min(text.find('\n'), text.size()), stamp);
        return text;
    };

    std::error_code ec;
    std::filesystem::create_directories(script.parent_path(), ec);
    bool written = writeScriptFile(script, stamped(compiled.code));
    if (language == LogicLanguage::CPP)
        written = writeScriptFile(std::filesystem::path(script).replace_extension(".h"), stamped(compiled.header)) && written;
    if (!written) {
        error = "could not write the script of " + graph.filename().string();
        return false;
    }
    // the other language's script is no longer the graph's
    const std::filesystem::path other = getLogicScriptPath(project, graph, language == LogicLanguage::CPP ? LogicLanguage::LUA : LogicLanguage::CPP);
    std::filesystem::remove(other, ec);
    if (language == LogicLanguage::LUA)
        std::filesystem::remove(std::filesystem::path(other).replace_extension(".h"), ec);
    return true;
}

void editor::ProjectUtils::removeLogicScript(const Project* project, const std::filesystem::path& graph) {
    const std::filesystem::path script = getLogicScriptPath(project, graph);
    std::error_code ec;
    if (!script.empty() && graph.extension().empty()) {
        std::filesystem::remove_all(std::filesystem::path(script).replace_extension(), ec);
    } else if (!script.empty()) {
        const std::filesystem::path source = getLogicScriptPath(project, graph, LogicLanguage::CPP);
        std::filesystem::remove(script, ec);
        std::filesystem::remove(source, ec);
        std::filesystem::remove(std::filesystem::path(source).replace_extension(".h"), ec);
    }
    std::lock_guard<std::mutex> lock(logicBuildMutex);
    logicBuilds.clear();
}

std::filesystem::path editor::ProjectUtils::buildLogicScript(const Project* project, const std::filesystem::path& graph, std::string* error) {
    const std::filesystem::path fullPath = project->resolveLuaPath(project->normalizeToLuaRelative(graph));
    auto fail = [&](const std::string& problem, bool log) {
        if (error)
            *error = problem;
        else if (log)
            Out::error("%s: %s", fullPath.filename().string().c_str(), problem.c_str());
    };
    if (getLogicScriptPath(project, graph).empty()) {
        fail("outside the project's Lua directory, where a logic graph has to be", true);
        return {};
    }

    std::lock_guard<std::mutex> lock(logicBuildMutex);
    std::error_code ec;
    const auto graphTime = std::filesystem::last_write_time(fullPath, ec);
    if (ec) {
        // a graph that is gone leaves no script to run
        const std::filesystem::path source = getLogicScriptPath(project, graph, LogicLanguage::CPP);
        std::filesystem::remove(getLogicScriptPath(project, graph), ec);
        std::filesystem::remove(source, ec);
        std::filesystem::remove(std::filesystem::path(source).replace_extension(".h"), ec);
        logicBuilds.erase(fullPath.string());
        fail("the graph is missing", false);
        return {};
    }
    auto known = logicBuilds.find(fullPath.string());
    if (known != logicBuilds.end() && known->second.checked && known->second.graphTime == graphTime) {
        const LogicLanguage language = logicLanguage(project, known->second.language);
        const std::filesystem::path script = getLogicScriptPath(project, graph, language);
        if (known->second.built == language && std::filesystem::exists(script, ec) == known->second.error.empty()) {
            if (!known->second.error.empty())
                fail(known->second.error, false);
            return script;
        }
    }

    std::ifstream file(fullPath, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    std::string problem;
    GraphDocument document;
    const bool read = document.read(text.str(), problem);
    const LogicLanguage language = logicLanguage(project, document.language);
    const std::filesystem::path script = getLogicScriptPath(project, graph, language);

    // written from this text by this compiler already
    std::ifstream held(script, std::ios::binary);
    std::string firstLine;
    bool current = held && std::getline(held, firstLine) && firstLine.find(logicStamp(text.str())) != std::string::npos;
    held.close();
    if (language == LogicLanguage::CPP)
        current = current && std::filesystem::exists(std::filesystem::path(script).replace_extension(".h"), ec);
    if (read && !current) {
        const GraphResult compiled = compileLogicGraph(project, document, fullPath);
        if (compiled.success)
            writeLogicScript(project, fullPath, text.str(), compiled, language, problem);
        else
            problem = compiled.describeErrors();
    }
    LogicBuild& build = logicBuilds[fullPath.string()];
    build.graphTime = graphTime;
    build.language = document.language;
    build.built = language;
    build.checked = true;
    build.error = problem;
    // said once for each change of the graph
    if (!problem.empty())
        fail(problem, true);
    return script;
}

std::string editor::ProjectUtils::writeShaderGraphTemplate(const std::filesystem::path& projectRoot, const std::string& desiredName, ShaderType shaderType) {
    return writeShaderFile(projectRoot, desiredName, getShaderGraphTemplate(shaderType), ".shader");
}

std::string editor::ProjectUtils::copyEngineShaderToProject(const std::filesystem::path& projectRoot, const std::string& enginePath, const std::string& desiredName) {
    auto source = editor::shaderMap.find(enginePath);
    if (source == editor::shaderMap.end())
        return "";
    return writeShaderFile(projectRoot, desiredName, "// A copy of the engine's " + enginePath + "\n" + source->second);
}

std::vector<std::string> editor::ProjectUtils::getEngineShaders(ShaderType shaderType) {
    // the embedded files never change, so each type is parsed once
    static std::map<std::string, std::vector<std::string>> byType;
    const std::string type = ShaderParameterParser::getShaderFileType(shaderType);
    auto cached = byType.find(type);
    if (cached != byType.end())
        return cached->second;

    std::vector<std::string>& shaders = byType[type];
    for (const auto& entry : editor::shaderMap) {
        if (!isEngineShader(entry.first))
            continue;
        ShaderEffectAnnotations annotations;
        ShaderParameterParser::parse(entry.second, entry.first, annotations);
        if (annotations.shaderType == type)
            shaders.push_back(entry.first);
    }
    std::sort(shaders.begin(), shaders.end());
    return shaders;
}

bool editor::ProjectUtils::isEngineShader(const std::string& path) {
    return path.rfind("shaders/", 0) == 0 && editor::shaderMap.count(path) > 0;
}

bool editor::ProjectUtils::readShaderSource(const std::filesystem::path& projectRoot, const std::string& path, std::string& source) {
    std::error_code ec;
    if (!path.empty() && std::filesystem::is_regular_file(projectRoot / path, ec)) {
        std::ifstream file(projectRoot / path, std::ios::binary);
        std::ostringstream content;
        content << file.rdbuf();
        source = content.str();
        return true;
    }
    auto engine = editor::shaderMap.find(path);
    if (engine == editor::shaderMap.end())
        return false;
    source = engine->second;
    return true;
}

std::string editor::ProjectUtils::getComponentShader(Scene* scene, ComponentType cpType, ShaderType shaderType, Entity entity, int submesh) {
    std::string shader;
    // meshes directly, a scene can hold thousands
    if (cpType == ComponentType::MeshComponent) {
        const MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (!mesh || submesh < 0 || submesh >= (int)mesh->numSubmeshes)
            return "";
        shader = mesh->submeshes[submesh].material.shader;
        // a terrain takes no scene default
        if (scene->findComponent<TerrainComponent>(entity))
            return shader;
    } else if (const std::string* own = Catalog::getPropertyRef<std::string>(scene, entity, cpType, "shader")) {
        shader = *own;
    } else {
        return "";
    }

    return shader.empty() ? scene->getDefaultCustomShader(shaderType) : shader;
}

void editor::ProjectUtils::collectModelEntities(EntityRegistry* scene, const ModelComponent& model, std::vector<Entity>& out){
    if (!model.nodesIdMapping.empty()) {
        for (const auto& node : model.nodesIdMapping){
            out.push_back(node.second);
        }
    } else {
        for (const auto* mapping : {&model.bonesIdMapping, &model.meshNodesMapping, &model.emptyNodesMapping}) {
            for (const auto& node : *mapping){
                out.push_back(node.second);
            }
        }
    }
    for (const auto& anim : model.animations){
        out.push_back(anim);
        AnimationComponent* animComp = scene->findComponent<AnimationComponent>(anim);
        if (animComp){
            for (const auto& frame : animComp->actions){
                if (frame.action != NULL_ENTITY){
                    out.push_back(frame.action);
                }
            }
        }
    }
}

std::vector<Entity> editor::ProjectUtils::getUnlistedModelNodes(EntityRegistry* scene, const std::vector<Entity>& entities){
    std::vector<Entity> nodes;
    auto models = scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); ++i) {
        collectModelEntities(scene, models->getComponentFromIndex(i), nodes);
    }
    std::unordered_set<Entity> listed(entities.begin(), entities.end());
    nodes.erase(std::remove_if(nodes.begin(), nodes.end(), [&](Entity node) {
        return !scene->isEntityCreated(node) || !listed.insert(node).second;
    }), nodes.end());
    return nodes;
}

void editor::ProjectUtils::reloadLostModelMeshes(EntityRegistry* scene){
    auto isLost = [scene](Entity entity) {
        const MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        return mesh && mesh->numSubmeshes > 0 && !MeshSystem::hasGeometry(*mesh);
    };
    auto models = scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); ++i) {
        ModelComponent& model = models->getComponentFromIndex(i);
        const auto& nodes = model.meshNodesMapping;
        if (!model.loadedFilename.empty() && (isLost(models->getEntity(i)) ||
                std::any_of(nodes.begin(), nodes.end(), [&](const auto& node) { return isLost(node.second); }))) {
            model.loadedFilename.clear();
            model.needUpdateModel = true;
        }
    }
}

bool editor::ProjectUtils::destroyModelNodes(EntityRegistry* scene, ModelComponent& model){
    std::vector<Entity> entities;
    collectModelEntities(scene, model, entities);

    bool destroyed = false;
    for (Entity entity : entities){
        if (scene->isEntityCreated(entity)){
            scene->destroyEntity(entity);
            destroyed = true;
        }
    }
    clearModelNodes(model);
    return destroyed;
}

void editor::ProjectUtils::destroyUntrackedModelNodes(EntityRegistry* scene, const ModelComponent& model, const std::vector<Entity>& entities){
    std::vector<Entity> nodes;
    collectModelEntities(scene, model, nodes);
    for (Entity node : nodes){
        if (scene->isEntityCreated(node) && std::find(entities.begin(), entities.end(), node) == entities.end()){
            scene->destroyEntity(node);
        }
    }
}

bool editor::ProjectUtils::hasTrackedModelEntities(EntityRegistry* scene, const ModelComponent& model, const std::vector<Entity>& entities){
    std::vector<Entity> modelEntities;
    collectModelEntities(scene, model, modelEntities);
    return std::any_of(modelEntities.begin(), modelEntities.end(), [&](Entity entity){
        return std::find(entities.begin(), entities.end(), entity) != entities.end();
    });
}

bool editor::ProjectUtils::hasUntrackedModelEntities(EntityRegistry* scene, const ModelComponent& model, const std::vector<Entity>& entities){
    std::vector<Entity> modelEntities;
    collectModelEntities(scene, model, modelEntities);
    return !modelEntities.empty() && !hasTrackedModelEntities(scene, model, entities);
}

void editor::ProjectUtils::clearModelNodes(ModelComponent& model){
    model.skeleton = NULL_ENTITY;
    model.bonesIdMapping.clear();
    model.bonesNameMapping.clear();
    model.animations.clear();
    model.animationTracksMapping.clear();
    model.meshNodesMapping.clear();
    model.nodesIdMapping.clear();
    model.emptyNodesMapping.clear();
    model.skinBindings.clear();
}

void editor::ProjectUtils::copyModelNodes(const ModelComponent& source, ModelComponent& target, const std::unordered_map<Entity, Entity>& entityMap){
    auto map = [&](Entity node) {
        auto it = entityMap.find(node);
        return it != entityMap.end() ? it->second : NULL_ENTITY;
    };
    auto copy = [&](const auto& from, auto& to) {
        for (const auto& [key, node] : from) {
            if (map(node) != NULL_ENTITY) to[key] = map(node);
        }
    };

    clearModelNodes(target);
    target.skeleton = map(source.skeleton);
    copy(source.bonesIdMapping, target.bonesIdMapping);
    copy(source.bonesNameMapping, target.bonesNameMapping);
    copy(source.meshNodesMapping, target.meshNodesMapping);
    copy(source.nodesIdMapping, target.nodesIdMapping);
    copy(source.emptyNodesMapping, target.emptyNodesMapping);
    for (Entity clip : source.animations) {
        if (map(clip) != NULL_ENTITY) target.animations.push_back(map(clip));
    }
    for (const auto& [track, node] : source.animationTracksMapping) {
        if (map(node.entity) != NULL_ENTITY) target.animationTracksMapping[track] = {map(node.entity), node.pending};
    }
}

bool editor::ProjectUtils::removeUntrackedModelNodes(ModelComponent& model, const std::vector<Entity>& entities){
    bool removed = false;
    auto removeFrom = [&](auto& mapping) {
        for (auto node = mapping.begin(); node != mapping.end();) {
            const bool tracked = std::find(entities.begin(), entities.end(), node->second) != entities.end();
            node = tracked ? std::next(node) : mapping.erase(node);
            removed = removed || !tracked;
        }
    };
    removeFrom(model.nodesIdMapping);
    removeFrom(model.meshNodesMapping);
    removeFrom(model.emptyNodesMapping);
    removeFrom(model.bonesIdMapping);
    if (removed) {
        removeFrom(model.bonesNameMapping);
        if (std::find(entities.begin(), entities.end(), model.skeleton) == entities.end()) {
            model.skeleton = NULL_ENTITY;
        }
    }
    return removed;
}

bool editor::ProjectUtils::hasModelMeshChildrenWithoutRootGeometry(EntityRegistry* registry, Entity entity){
    if (!registry)
        return false;

    MeshComponent* rootMesh = registry->findComponent<MeshComponent>(entity);
    ModelComponent* model = registry->findComponent<ModelComponent>(entity);
    if (!model || (rootMesh && rootMesh->numSubmeshes != 0) || model->meshNodesMapping.empty())
        return false;

    for (const auto& node : model->meshNodesMapping){
        MeshComponent* childMesh = registry->findComponent<MeshComponent>(node.second);
        if (childMesh && childMesh->numSubmeshes > 0)
            return true;
    }

    return false;
}

Entity editor::ProjectUtils::getParentModel(Scene* scene, Entity entity) {
    Transform* transform = scene->findComponent<Transform>(entity);

    while (transform && transform->parent != NULL_ENTITY) {
        if (scene->findComponent<ModelComponent>(transform->parent)) {
            return transform->parent;
        }
        transform = scene->findComponent<Transform>(transform->parent);
    }

    return NULL_ENTITY;
}

Entity editor::ProjectUtils::getModelBranchOwner(Scene* scene, Entity entity) {
    Entity owner = scene->findComponent<ModelComponent>(entity) ? NULL_ENTITY : getParentModel(scene, entity);
    if (owner == NULL_ENTITY) {
        return NULL_ENTITY;
    }

    const ModelComponent& model = scene->getComponent<ModelComponent>(owner);
    for (const auto& node : model.meshNodesMapping) {
        if (node.second == entity) {
            return owner;
        }
    }

    // Bones and transform-only nodes are the model's own structure, not something to organize
    if (isModelNode(model, entity)) {
        return NULL_ENTITY;
    }

    // A local group answers to the model only while it holds imported parts
    for (const auto& node : model.meshNodesMapping) {
        if (scene->isEntityCreated(node.second) && scene->isParentOf(entity, node.second)) {
            return owner;
        }
    }

    return NULL_ENTITY;
}

bool editor::ProjectUtils::isModelNode(const ModelComponent& model, Entity entity) {
    if (entity == NULL_ENTITY) {
        return false;
    }
    if (entity == model.skeleton) {
        return true;
    }
    for (const auto* mapping : {&model.nodesIdMapping, &model.meshNodesMapping, &model.emptyNodesMapping, &model.bonesIdMapping}) {
        for (const auto& node : *mapping) {
            if (node.second == entity) {
                return true;
            }
        }
    }
    return false;
}

bool editor::ProjectUtils::canEditModelBranch(Scene* scene, Entity entity, std::string* reason) {
    if (reason) reason->clear();

    Entity owner = getModelBranchOwner(scene, entity);
    if (owner == NULL_ENTITY) {
        Entity model = getParentModel(scene, entity);
        if (reason && model != NULL_ENTITY && isModelNode(scene->getComponent<ModelComponent>(model), entity)) {
            *reason = scene->findComponent<BoneComponent>(entity) ? "Joints cannot be reparented" : "Model nodes cannot be reparented";
        }
        return false;
    }

    const ModelComponent& model = scene->getComponent<ModelComponent>(owner);
    std::shared_ptr<MeshSystem> meshSys = scene->getSystem<MeshSystem>();
    return meshSys->canEditModelHierarchy(model, reason) && meshSys->canEditModelPart(model, entity, reason);
}

bool editor::ProjectUtils::hasCustomMeshParenting(Scene* scene, Entity model) {
    return scene->getSystem<MeshSystem>()->hasCustomMeshParenting(model, scene->getComponent<ModelComponent>(model));
}

// Button, scrollbar, scroll view, progress bar, text edit and panel parts
static Entity getLockedUIParent(Scene* scene, Entity entity){
    Signature signature = scene->getSignature(entity);
    if (!signature.test(scene->getComponentId<Transform>())){
        return NULL_ENTITY;
    }

    Transform& transform = scene->getComponent<Transform>(entity);
    if (transform.parent == NULL_ENTITY){
        return NULL_ENTITY;
    }

    Entity parent = transform.parent;
    Signature parentSignature = scene->getSignature(parent);

    if (parentSignature.test(scene->getComponentId<ButtonComponent>())){
        ButtonComponent& button = scene->getComponent<ButtonComponent>(parent);
        if (button.label == entity){
            return parent;
        }
    }

    if (parentSignature.test(scene->getComponentId<ScrollbarComponent>())){
        ScrollbarComponent& scrollbar = scene->getComponent<ScrollbarComponent>(parent);
        if (scrollbar.bar == entity){
            return parent;
        }
    }

    if (parentSignature.test(scene->getComponentId<ScrollViewComponent>())){
        ScrollViewComponent& view = scene->getComponent<ScrollViewComponent>(parent);
        if (view.verticalBar == entity || view.horizontalBar == entity){
            return parent;
        }
    }

    if (parentSignature.test(scene->getComponentId<ProgressbarComponent>())){
        ProgressbarComponent& progressbar = scene->getComponent<ProgressbarComponent>(parent);
        if (progressbar.fill == entity){
            return parent;
        }
    }

    if (parentSignature.test(scene->getComponentId<TextEditComponent>())){
        TextEditComponent& textedit = scene->getComponent<TextEditComponent>(parent);
        if (textedit.text == entity || textedit.selection == entity || textedit.cursor == entity){
            return parent;
        }
    }

    auto panels = scene->getComponentArray<PanelComponent>();
    for (size_t i = 0; i < panels->size(); ++i) {
        Entity panelEntity = panels->getEntity(i);
        PanelComponent& panel = panels->getComponentFromIndex(i);
        if (panel.headerimage == entity || panel.headercontainer == entity || panel.headertext == entity) {
            return panelEntity;
        }
    }

    return NULL_ENTITY;
}

Entity editor::ProjectUtils::getLockedEntityParent(Scene* scene, Entity entity){
    if (entity == NULL_ENTITY)
        return NULL_ENTITY;

    // Foliage instances are resolved, not authored: they belong to their terrain the same way
    // model nodes belong to their model.
    Entity foliageOwner = scene->getSystem<MeshSystem>()->getFoliageOwner(entity);
    if (foliageOwner != NULL_ENTITY) {
        return foliageOwner;
    }

    auto models = scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); ++i) {
        Entity modelEntity = models->getEntity(i);
        ModelComponent& model = models->getComponentFromIndex(i);

        if (model.skeleton == entity) {
            return modelEntity;
        }

        for (const auto& anim : model.animations){
            if (anim == entity) {
                return modelEntity;
            }

            AnimationComponent* animComp = scene->findComponent<AnimationComponent>(anim);
            if (animComp){
                for (const auto& frame : animComp->actions){
                    if (frame.action == entity){
                        return anim;
                    }
                }
            }
        }

        if (isModelNode(model, entity)) {
            Transform* transform = scene->findComponent<Transform>(entity);
            if (transform && transform->parent != NULL_ENTITY) {
                return transform->parent;
            }
            return modelEntity;
        }
    }

    return getLockedUIParent(scene, entity);
}

bool editor::ProjectUtils::isEntityLocked(Scene* scene, Entity entity){
    return getLockedEntityParent(scene, entity) != NULL_ENTITY;
}

std::unordered_set<Entity> editor::ProjectUtils::getOwnedEntities(Scene* scene){
    std::unordered_set<Entity> owned;

    auto meshSystem = scene->getSystem<MeshSystem>();
    auto terrains = scene->getComponentArray<TerrainComponent>();
    for (size_t i = 0; i < terrains->size(); ++i) {
        const std::vector<Entity> foliage = meshSystem->getFoliageEntities(terrains->getEntity(i));
        owned.insert(foliage.begin(), foliage.end());
    }

    auto models = scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); ++i) {
        ModelComponent& model = models->getComponentFromIndex(i);

        owned.insert(model.skeleton);
        for (const auto& anim : model.animations){
            owned.insert(anim);

            AnimationComponent* animComp = scene->findComponent<AnimationComponent>(anim);
            if (animComp){
                for (const auto& frame : animComp->actions){
                    owned.insert(frame.action);
                }
            }
        }
        for (const auto* mapping : {&model.bonesIdMapping, &model.meshNodesMapping, &model.nodesIdMapping, &model.emptyNodesMapping}) {
            for (const auto& node : *mapping) {
                owned.insert(node.second);
            }
        }
    }
    owned.erase(NULL_ENTITY);

    return owned;
}

bool editor::ProjectUtils::isEntityLocked(Scene* scene, Entity entity, const std::unordered_set<Entity>& ownedEntities){
    if (entity == NULL_ENTITY)
        return false;

    return ownedEntities.count(entity) || getLockedUIParent(scene, entity) != NULL_ENTITY;
}

Entity editor::ProjectUtils::getEffectiveParent(Scene* scene, Entity entity) {
    Entity virtualParent = getVirtualParent(scene, entity);
    if (virtualParent != NULL_ENTITY) {
        return virtualParent;
    }

    Transform* transform = scene->findComponent<Transform>(entity);
    if (transform) {
        return transform->parent;
    }

    return getLockedEntityParent(scene, entity);
}

bool editor::ProjectUtils::canMoveLockedEntityOrder(Scene* scene, Entity source, Entity target, InsertionType type, std::string* reason) {
    auto reject = [reason](const char* message) {
        if (reason) *reason = message;
        return false;
    };

    if (reason) reason->clear();

    Entity parent = (type == InsertionType::INTO) ? target : getEffectiveParent(scene, target);

    Entity owner = getModelBranchOwner(scene, source);
    if (owner != NULL_ENTITY) {
        // The nearest model at or above the destination, so parts cannot escape through a
        // local group nor land inside a nested model
        Entity destination = scene->findComponent<ModelComponent>(parent) ? parent : getParentModel(scene, parent);
        if (destination != owner) {
            return reject("Imported parts must stay inside their own model");
        }
        if (parent != getEffectiveParent(scene, source) && !canEditModelBranch(scene, source, reason)) {
            // A locked part can still go back under the node the file gave it
            const ModelComponent& model = scene->getComponent<ModelComponent>(owner);
            std::shared_ptr<MeshSystem> meshSys = scene->getSystem<MeshSystem>();
            if (!meshSys->canEditModelHierarchy(model)) {
                return false;
            }
            std::map<int, Entity> defaults = meshSys->getModelNodeDefaultParents(owner, model);
            for (const auto& node : model.meshNodesMapping) {
                auto defaultParent = defaults.find(node.first);
                if (node.second == source && defaultParent != defaults.end() && defaultParent->second == parent) {
                    if (reason) reason->clear();
                    return true;
                }
            }
            return false;
        }

        return true;
    }

    if (!isEntityLocked(scene, source)) {
        return true;
    }

    if (type != InsertionType::INTO && getEffectiveParent(scene, source) == getEffectiveParent(scene, target)) {
        return true;
    }

    return reject("Generated entities can only be reordered within the same parent");
}

std::string editor::ProjectUtils::getBundlePathKey(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    return std::filesystem::path(path).lexically_normal().generic_string();
}

std::unordered_set<std::string> editor::ProjectUtils::getBranchBundles(Scene* scene, Entity entity) {
    std::unordered_set<std::string> bundlePaths;
    auto addBundle = [&](Entity candidate) {
        BundleComponent* bundle = scene->findComponent<BundleComponent>(candidate);
        if (bundle && !bundle->path.empty()) {
            bundlePaths.insert(getBundlePathKey(bundle->path));
        }
    };

    addBundle(entity);
    if (!scene->findComponent<Transform>(entity)) {
        return bundlePaths;
    }

    // the children follow their parent in the Transform array
    auto transforms = scene->getComponentArray<Transform>();
    std::unordered_set<Entity> branch = {entity};
    for (size_t i = transforms->getIndex(entity) + 1; i < transforms->size(); i++) {
        if (branch.count(transforms->getComponentFromIndex(i).parent) == 0) {
            break;
        }
        branch.insert(transforms->getEntity(i));
        addBundle(transforms->getEntity(i));
    }

    return bundlePaths;
}

std::string editor::ProjectUtils::makeUniqueEntityName(const std::string& baseName, const std::unordered_set<std::string>& existingNames) {
    if (baseName.empty() || existingNames.find(baseName) == existingNames.end()) {
        return baseName;
    }

    std::string cleanBase = baseName;
    size_t nameCount = 2;
    splitTrailingDuplicateNumber(baseName, cleanBase, nameCount);

    std::string uniqueName = cleanBase + " " + std::to_string(nameCount++);
    while (existingNames.find(uniqueName) != existingNames.end()) {
        uniqueName = cleanBase + " " + std::to_string(nameCount++);
    }

    return uniqueName;
}

std::string editor::ProjectUtils::makeUniqueEntityName(Scene* scene, const std::vector<Entity>& entities, Entity parent, const std::string& baseName, const std::unordered_set<Entity>& ignoredEntities, bool bone) {
    if (!scene || baseName.empty()) {
        return baseName;
    }

    auto parentOf = [scene](Entity entity) {
        Transform* transform = scene->findComponent<Transform>(entity);
        return transform ? transform->parent : NULL_ENTITY;
    };

    // the rig: what holds the topmost bone above, or that bone
    Entity rig = NULL_ENTITY;
    if (bone) {
        std::unordered_set<Entity> skinned;
        auto skins = scene->getComponentArray<Skin2DComponent>();
        for (int i = 0; i < skins->size(); i++) {
            skinned.insert(skins->getComponentFromIndex(i).skeleton);
        }

        rig = parent;
        for (Entity current = parent; current != NULL_ENTITY; current = parentOf(current)) {
            // a rig hung on another one keeps its own bone names
            if (skinned.count(current) > 0 || scene->findComponent<Ragdoll2DComponent>(current) ||
                scene->findComponent<BundleComponent>(current)) {
                rig = current;
                break;
            }
            if (scene->findComponent<Bone2DComponent>(current)) {
                Entity holder = parentOf(current);
                rig = holder != NULL_ENTITY ? holder : current;
            }
        }
    }

    // only names that start as this one can take it or its numbers
    std::string cleanBase = baseName;
    size_t nameCount = 2;
    splitTrailingDuplicateNumber(baseName, cleanBase, nameCount);

    std::unordered_set<std::string> existingNames;
    for (Entity sceneEntity : entities) {
        // a script can destroy listed entities while playing
        if (ignoredEntities.find(sceneEntity) != ignoredEntities.end() || !scene->isEntityCreated(sceneEntity)) {
            continue;
        }
        const std::string name = scene->getEntityName(sceneEntity);
        if (name.compare(0, cleanBase.size(), cleanBase) != 0) {
            continue;
        }

        // entities out of the hierarchy count as its top level
        bool taken = parentOf(sceneEntity) == parent;
        if (!taken && rig != NULL_ENTITY && scene->findComponent<Bone2DComponent>(sceneEntity)) {
            for (Entity current = sceneEntity; current != NULL_ENTITY && !taken; current = parentOf(current)) {
                taken = current == rig;
            }
        }
        if (taken) {
            existingNames.insert(name);
        }
    }

    return makeUniqueEntityName(baseName, existingNames);
}

size_t editor::ProjectUtils::getTransformIndex(EntityRegistry* registry, Entity entity){
    Signature signature = registry->getSignature(entity);
    if (signature.test(registry->getComponentId<Transform>())) {
        Transform& transform = registry->getComponent<Transform>(entity);
        auto transforms = registry->getComponentArray<Transform>();
        return transforms->getIndex(entity);
    }

    return 0;
}

// The index moveEntityOrderByIndex takes. Entities without a Transform count only among
// themselves, an order the sort by Transform keeps.
size_t editor::ProjectUtils::getEntityOrderIndex(EntityRegistry* registry, const std::vector<Entity>& entities, Entity entity){
    if (registry->findComponent<Transform>(entity)) {
        return getTransformIndex(registry, entity);
    }

    size_t index = 0;
    for (Entity other : entities) {
        if (other == entity) break;
        if (!registry->findComponent<Transform>(other)) index++;
    }
    return index;
}

void editor::ProjectUtils::sortEntitiesByTransformOrder(EntityRegistry* registry, std::vector<Entity>& entities) {
    auto transforms = registry->getComponentArray<Transform>();
    std::vector<Entity> sorted;
    for (Entity entity : entities) {
        if (registry->findComponent<Transform>(entity)) sorted.push_back(entity);
    }
    std::sort(sorted.begin(), sorted.end(), [&transforms](Entity a, Entity b) {
        return transforms->getIndex(a) < transforms->getIndex(b);
    });

    // those without a Transform keep their place, Structure lists them apart
    auto next = sorted.begin();
    for (Entity& entity : entities) {
        if (registry->findComponent<Transform>(entity)) entity = *next++;
    }
}

std::vector<Entity> editor::ProjectUtils::getTransformOrder(EntityRegistry* registry) {
    auto transforms = registry->getComponentArray<Transform>();
    std::vector<Entity> order;
    order.reserve(transforms->size());
    for (size_t i = 0; i < transforms->size(); ++i) {
        order.push_back(transforms->getEntity(i));
    }
    return order;
}

void editor::ProjectUtils::sortTransformsByEntityOrder(EntityRegistry* registry, const std::vector<Entity>& entities) {
    auto transforms = registry->getComponentArray<Transform>();
    std::unordered_map<Entity, Entity> nextSibling;

    registry->deferSort(true);
    // backwards: each one only has to precede its next sibling
    for (auto it = entities.rbegin(); it != entities.rend(); ++it) {
        Transform* transform = registry->findComponent<Transform>(*it);
        if (!transform) {
            continue;
        }
        const Entity parent = transform->parent;
        auto next = nextSibling.find(parent);
        if (next != nextSibling.end() && transforms->getIndex(*it) > transforms->getIndex(next->second)) {
            registry->moveChildToIndex(*it, transforms->getIndex(next->second));
        }
        nextSibling[parent] = *it;
    }
    registry->deferSort(false);
}

bool editor::ProjectUtils::moveEntityOrderByTarget(EntityRegistry* registry, std::vector<Entity>& entities, Entity source, Entity target, InsertionType type, Entity& oldParent, size_t& oldIndex, bool& hasTransform) {
    Transform* transformSource = registry->findComponent<Transform>(source);
    Transform* transformTarget = registry->findComponent<Transform>(target);

    if (transformSource && transformTarget){
        hasTransform = true;

        if (source == target || registry->isParentOf(source, target)){
            Out::error("Cannot move an entity to itself or its own child");
            return false;
        }

        auto transforms = registry->getComponentArray<Transform>();

        const Entity newParent = (type == InsertionType::INTO) ? target : transformTarget->parent;

        oldParent = transformSource->parent;
        oldIndex = transforms->getIndex(source);

        // joining the new parent moves the source, so the target is located after it
        registry->addEntityChild(newParent, source, true);

        size_t targetIndex = transforms->getIndex(target);
        if (type == InsertionType::INTO){
            targetIndex++;
        }else if (type == InsertionType::AFTER){
            targetIndex = registry->findBranchLastIndex(target) + 1;
        }

        registry->moveChildToIndex(source, targetIndex);
        sortEntitiesByTransformOrder(registry, entities);

    }else{

        hasTransform = false;

        auto itSource = std::find(entities.begin(), entities.end(), source);
        auto itTarget = std::find(entities.begin(), entities.end(), target);

        if (itSource == entities.end() || itTarget == entities.end()) {
            Out::error("Source or Target entity not found in entities vector");
            return false;
        }

        oldIndex = getEntityOrderIndex(registry, entities, source);

        Entity tempSource = *itSource;
        size_t sourceIndex = std::distance(entities.begin(), itSource);
        size_t targetIndex = std::distance(entities.begin(), itTarget);

        entities.erase(itSource);

        if (type == InsertionType::BEFORE) {
            if (sourceIndex < targetIndex) targetIndex--;
            entities.insert(entities.begin() + targetIndex, tempSource);
        } else if (type == InsertionType::AFTER) {
            if (sourceIndex < targetIndex) targetIndex--;
            entities.insert(entities.begin() + targetIndex + 1, tempSource);
        } else if (type == InsertionType::INTO) {
            // "IN" is ambiguous without hierarchy, treat as AFTER
            if (sourceIndex < targetIndex) targetIndex--;
            entities.insert(entities.begin() + targetIndex + 1, tempSource);
        }

    }

    return true;
}

void editor::ProjectUtils::moveEntityOrderByIndex(EntityRegistry* registry, std::vector<Entity>& entities, Entity source, Entity parent, size_t index, bool hasTransform){
    if (hasTransform){

        // joining the old parent moves the source, so it is located after it
        registry->addEntityChild(parent, source, true);

        auto transforms = registry->getComponentArray<Transform>();
        parent = transforms->getComponent(source).parent; // one without a Transform has no children
        size_t sourceIndex = transforms->getIndex(source);
        if (sourceIndex < index){
            index += registry->findBranchLastIndex(source) - sourceIndex + 1;
        }

        // the order may have changed: stay in the parent, between its children
        size_t end = transforms->size();
        if (transforms->findIndex(parent) != SparseArray::NONE){
            index = std::max(index, transforms->getIndex(parent) + 1);
            end = registry->findBranchLastIndex(parent) + 1;
        }
        while (index < end && transforms->getComponentFromIndex(index).parent != parent){
            index++;
        }

        registry->moveChildToIndex(source, std::min(index, end));
        sortEntitiesByTransformOrder(registry, entities);

    }else{

        auto itSource = std::find(entities.begin(), entities.end(), source);
        if (itSource == entities.end()) {
            Out::error("Source entity not found in entities vector for undo");
            return;
        }

        Entity tempSource = *itSource;
        entities.erase(itSource);

        // Counted among the entities without a Transform, as getEntityOrderIndex gives it
        auto insertAt = entities.begin();
        size_t count = 0;
        for (auto it = entities.begin(); it != entities.end() && count < index; ++it) {
            if (!registry->findComponent<Transform>(*it)) {
                insertAt = it + 1;
                count++;
            }
        }
        entities.insert(insertAt, tempSource);

    }
}

void editor::ProjectUtils::moveEntityOrderByTransform(EntityRegistry* registry, std::vector<Entity>& entities, Entity source, Entity parent){
    registry->addEntityChild(parent, source, true);
    ProjectUtils::sortEntitiesByTransformOrder(registry, entities);
}

void editor::ProjectUtils::addEntityComponent(EntityRegistry* registry, Entity entity, ComponentType componentType, std::vector<Entity>& entities, YAML::Node componentNode){
    switch (componentType) {
        case ComponentType::Transform:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Transform>(entity, {});
            }else{
                registry->addComponent<Transform>(entity, Stream::decodeTransform(componentNode));
            }
            ProjectUtils::sortEntitiesByTransformOrder(registry, entities);
            break;
        case ComponentType::MeshComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<MeshComponent>(entity, {});
            }else{
                registry->addComponent<MeshComponent>(entity, Stream::decodeMeshComponent(componentNode));
            }
            break;
        case ComponentType::UIComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<UIComponent>(entity, {});
            }else{
                registry->addComponent<UIComponent>(entity, Stream::decodeUIComponent(componentNode));
            }
            break;
        case ComponentType::UILayoutComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<UILayoutComponent>(entity, {});
            }else{
                registry->addComponent<UILayoutComponent>(entity, Stream::decodeUILayoutComponent(componentNode));
            }
            break;
        case ComponentType::ActionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ActionComponent>(entity, {});
            }else{
                registry->addComponent<ActionComponent>(entity, Stream::decodeActionComponent(componentNode));
            }
            break;
        case ComponentType::AlphaActionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<AlphaActionComponent>(entity, {});
            }else{
                registry->addComponent<AlphaActionComponent>(entity, Stream::decodeAlphaActionComponent(componentNode));
            }
            break;
        case ComponentType::AnimationComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<AnimationComponent>(entity, {});
            }else{
                registry->addComponent<AnimationComponent>(entity, Stream::decodeAnimationComponent(componentNode));
            }
            break;
        case ComponentType::SoundComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<SoundComponent>(entity, {});
            }else{
                registry->addComponent<SoundComponent>(entity, Stream::decodeSoundComponent(componentNode));
            }
            break;
        case ComponentType::Body2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Body2DComponent>(entity, {});
            }else{
                registry->addComponent<Body2DComponent>(entity, Stream::decodeBody2DComponent(componentNode));
            }
            break;
        case ComponentType::Body3DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Body3DComponent>(entity, {});
            }else{
                Transform* bodyTransform = registry->findComponent<Transform>(entity);
                const Vector3 bodyScale = bodyTransform ? bodyTransform->scale : Vector3::UNIT_SCALE;
                registry->addComponent<Body3DComponent>(entity, Stream::decodeBody3DComponent(componentNode, nullptr, bodyScale));
            }
            break;
        case ComponentType::BoneComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<BoneComponent>(entity, {});
            }else{
                registry->addComponent<BoneComponent>(entity, Stream::decodeBoneComponent(componentNode));
            }
            break;
        case ComponentType::SkinComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<SkinComponent>(entity, {});
            }else{
                registry->addComponent<SkinComponent>(entity, Stream::decodeSkinComponent(componentNode));
            }
            break;
        case ComponentType::ButtonComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ButtonComponent>(entity, {});
            }else{
                registry->addComponent<ButtonComponent>(entity, Stream::decodeButtonComponent(componentNode));
            }
            break;
        case ComponentType::BundleComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<BundleComponent>(entity, {});
            }else{
                registry->addComponent<BundleComponent>(entity, Stream::decodeBundleComponent(componentNode));
            }
            break;
        case ComponentType::CameraComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<CameraComponent>(entity, {});
            }else{
                registry->addComponent<CameraComponent>(entity, Stream::decodeCameraComponent(componentNode));
            }
            break;
        case ComponentType::ColorActionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ColorActionComponent>(entity, {});
            }else{
                registry->addComponent<ColorActionComponent>(entity, Stream::decodeColorActionComponent(componentNode));
            }
            break;
        case ComponentType::FogComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<FogComponent>(entity, {});
            }else{
                registry->addComponent<FogComponent>(entity, Stream::decodeFogComponent(componentNode));
            }
            break;
        case ComponentType::MirrorComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<MirrorComponent>(entity, {});
            }else{
                registry->addComponent<MirrorComponent>(entity, Stream::decodeMirrorComponent(componentNode));
            }
            break;
        case ComponentType::NetworkComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<NetworkComponent>(entity, {});
            }else{
                registry->addComponent<NetworkComponent>(entity, Stream::decodeNetworkComponent(componentNode));
            }
            break;
        case ComponentType::ReflectionProbeComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ReflectionProbeComponent>(entity, {});
            }else{
                registry->addComponent<ReflectionProbeComponent>(entity, Stream::decodeReflectionProbeComponent(componentNode));
            }
            break;
        case ComponentType::WaterComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<WaterComponent>(entity, {});
            }else{
                registry->addComponent<WaterComponent>(entity, Stream::decodeWaterComponent(componentNode));
            }
            break;
        case ComponentType::WaterExclusionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<WaterExclusionComponent>(entity, {});
            }else{
                registry->addComponent<WaterExclusionComponent>(entity, Stream::decodeWaterExclusionComponent(componentNode));
            }
            break;
        case ComponentType::Light2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Light2DComponent>(entity, {});
            }else{
                registry->addComponent<Light2DComponent>(entity, Stream::decodeLight2DComponent(componentNode));
            }
            break;
        case ComponentType::Occluder2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Occluder2DComponent>(entity, {});
            }else{
                registry->addComponent<Occluder2DComponent>(entity, Stream::decodeOccluder2DComponent(componentNode));
            }
            break;
        case ComponentType::ImageComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ImageComponent>(entity, {});
            }else{
                registry->addComponent<ImageComponent>(entity, Stream::decodeImageComponent(componentNode));
            }
            break;
        case ComponentType::InstancedMeshComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<InstancedMeshComponent>(entity, {});
            }else{
                registry->addComponent<InstancedMeshComponent>(entity, Stream::decodeInstancedMeshComponent(componentNode));
            }
            break;
        case ComponentType::Joint2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Joint2DComponent>(entity, {});
            }else{
                registry->addComponent<Joint2DComponent>(entity, Stream::decodeJoint2DComponent(componentNode));
            }
            break;
        case ComponentType::Joint3DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Joint3DComponent>(entity, {});
            }else{
                registry->addComponent<Joint3DComponent>(entity, Stream::decodeJoint3DComponent(componentNode));
            }
            break;
        case ComponentType::Character3DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Character3DComponent>(entity, {});
            }else{
                registry->addComponent<Character3DComponent>(entity, Stream::decodeCharacter3DComponent(componentNode));
            }
            break;
        case ComponentType::Character2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Character2DComponent>(entity, {});
            }else{
                registry->addComponent<Character2DComponent>(entity, Stream::decodeCharacter2DComponent(componentNode));
            }
            break;
        case ComponentType::SoftBody3DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<SoftBody3DComponent>(entity, {});
            }else{
                registry->addComponent<SoftBody3DComponent>(entity, Stream::decodeSoftBody3DComponent(componentNode));
            }
            break;
        case ComponentType::Bone2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Bone2DComponent>(entity, {});
            }else{
                registry->addComponent<Bone2DComponent>(entity, Stream::decodeBone2DComponent(componentNode));
            }
            break;
        case ComponentType::IK2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<IK2DComponent>(entity, {});
            }else{
                registry->addComponent<IK2DComponent>(entity, Stream::decodeIK2DComponent(componentNode));
            }
            break;
        case ComponentType::Ragdoll2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Ragdoll2DComponent>(entity, {});
            }else{
                registry->addComponent<Ragdoll2DComponent>(entity, Stream::decodeRagdoll2DComponent(componentNode));
            }
            break;
        case ComponentType::Skin2DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Skin2DComponent>(entity, {});
            }else{
                registry->addComponent<Skin2DComponent>(entity, Stream::decodeSkin2DComponent(componentNode));
            }
            break;
        case ComponentType::IK3DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<IK3DComponent>(entity, {});
            }else{
                registry->addComponent<IK3DComponent>(entity, Stream::decodeIK3DComponent(componentNode));
            }
            break;
        case ComponentType::Ragdoll3DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Ragdoll3DComponent>(entity, {});
            }else{
                registry->addComponent<Ragdoll3DComponent>(entity, Stream::decodeRagdoll3DComponent(componentNode));
            }
            break;
        case ComponentType::Vehicle3DComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<Vehicle3DComponent>(entity, {});
            }else{
                registry->addComponent<Vehicle3DComponent>(entity, Stream::decodeVehicle3DComponent(componentNode));
            }
            break;
        case ComponentType::KeyframeTracksComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<KeyframeTracksComponent>(entity, {});
            }else{
                registry->addComponent<KeyframeTracksComponent>(entity, Stream::decodeKeyframeTracksComponent(componentNode));
            }
            break;
        case ComponentType::LightComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<LightComponent>(entity, {});
            }else{
                registry->addComponent<LightComponent>(entity, Stream::decodeLightComponent(componentNode));
            }
            break;
        case ComponentType::LinesComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<LinesComponent>(entity, {});
            }else{
                registry->addComponent<LinesComponent>(entity, Stream::decodeLinesComponent(componentNode));
            }
            break;
        case ComponentType::MeshPolygonComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<MeshPolygonComponent>(entity, {});
            }else{
                registry->addComponent<MeshPolygonComponent>(entity, Stream::decodeMeshPolygonComponent(componentNode));
            }
            break;
        case ComponentType::ModelComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ModelComponent>(entity, {});
            }else{
                registry->addComponent<ModelComponent>(entity, Stream::decodeModelComponent(componentNode));
            }
            break;
        case ComponentType::MorphTracksComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<MorphTracksComponent>(entity, {});
            }else{
                registry->addComponent<MorphTracksComponent>(entity, Stream::decodeMorphTracksComponent(componentNode));
            }
            break;
        case ComponentType::PanelComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<PanelComponent>(entity, {});
            }else{
                registry->addComponent<PanelComponent>(entity, Stream::decodePanelComponent(componentNode));
            }
            break;
        case ComponentType::ParticlesComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ParticlesComponent>(entity, {});
            }else{
                registry->addComponent<ParticlesComponent>(entity, Stream::decodeParticlesComponent(componentNode));
            }
            break;
        case ComponentType::PointsComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<PointsComponent>(entity, {});
            }else{
                registry->addComponent<PointsComponent>(entity, Stream::decodePointsComponent(componentNode));
            }
            break;
        case ComponentType::PolygonComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<PolygonComponent>(entity, {});
            }else{
                registry->addComponent<PolygonComponent>(entity, Stream::decodePolygonComponent(componentNode));
            }
            break;
        case ComponentType::PositionActionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<PositionActionComponent>(entity, {});
            }else{
                registry->addComponent<PositionActionComponent>(entity, Stream::decodePositionActionComponent(componentNode));
            }
            break;
        case ComponentType::ProgressbarComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ProgressbarComponent>(entity, {});
            }else{
                registry->addComponent<ProgressbarComponent>(entity, Stream::decodeProgressbarComponent(componentNode));
            }
            break;
        case ComponentType::RotateTracksComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<RotateTracksComponent>(entity, {});
            }else{
                registry->addComponent<RotateTracksComponent>(entity, Stream::decodeRotateTracksComponent(componentNode));
            }
            break;
        case ComponentType::RotationActionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<RotationActionComponent>(entity, {});
            }else{
                registry->addComponent<RotationActionComponent>(entity, Stream::decodeRotationActionComponent(componentNode));
            }
            break;
        case ComponentType::ScaleActionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ScaleActionComponent>(entity, {});
            }else{
                registry->addComponent<ScaleActionComponent>(entity, Stream::decodeScaleActionComponent(componentNode));
            }
            break;
        case ComponentType::ScaleTracksComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ScaleTracksComponent>(entity, {});
            }else{
                registry->addComponent<ScaleTracksComponent>(entity, Stream::decodeScaleTracksComponent(componentNode));
            }
            break;
        case ComponentType::ScriptComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ScriptComponent>(entity, {});
            }else{
                registry->addComponent<ScriptComponent>(entity, Stream::decodeScriptComponent(componentNode));
            }
            break;
        case ComponentType::ScrollbarComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ScrollbarComponent>(entity, {});
            }else{
                registry->addComponent<ScrollbarComponent>(entity, Stream::decodeScrollbarComponent(componentNode));
            }
            break;
        case ComponentType::ScrollViewComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<ScrollViewComponent>(entity, {});
            }else{
                registry->addComponent<ScrollViewComponent>(entity, Stream::decodeScrollViewComponent(componentNode));
            }
            break;
        case ComponentType::SkyComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<SkyComponent>(entity, {});
            }else{
                registry->addComponent<SkyComponent>(entity, Stream::decodeSkyComponent(componentNode));
            }
            break;
        case ComponentType::SpriteAnimationComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<SpriteAnimationComponent>(entity, {});
            }else{
                registry->addComponent<SpriteAnimationComponent>(entity, Stream::decodeSpriteAnimationComponent(componentNode));
            }
            break;
        case ComponentType::SpriteComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<SpriteComponent>(entity, {});
            }else{
                registry->addComponent<SpriteComponent>(entity, Stream::decodeSpriteComponent(componentNode));
            }
            break;
        case ComponentType::TerrainComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<TerrainComponent>(entity, {});
            }else{
                registry->addComponent<TerrainComponent>(entity, Stream::decodeTerrainComponent(componentNode));
            }
            break;
        case ComponentType::TextComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<TextComponent>(entity, {});
            }else{
                registry->addComponent<TextComponent>(entity, Stream::decodeTextComponent(componentNode));
            }
            break;
        case ComponentType::TextEditComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<TextEditComponent>(entity, {});
            }else{
                registry->addComponent<TextEditComponent>(entity, Stream::decodeTextEditComponent(componentNode));
            }
            break;
        case ComponentType::TilemapComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<TilemapComponent>(entity, {});
            }else{
                registry->addComponent<TilemapComponent>(entity, Stream::decodeTilemapComponent(componentNode));
            }
            break;
        case ComponentType::TimedActionComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<TimedActionComponent>(entity, {});
            }else{
                registry->addComponent<TimedActionComponent>(entity, Stream::decodeTimedActionComponent(componentNode));
            }
            break;
        case ComponentType::TranslateTracksComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<TranslateTracksComponent>(entity, {});
            }else{
                registry->addComponent<TranslateTracksComponent>(entity, Stream::decodeTranslateTracksComponent(componentNode));
            }
            break;
        case ComponentType::UIContainerComponent:
            if (!componentNode.IsDefined() || componentNode.IsNull()){
                registry->addComponent<UIContainerComponent>(entity, {});
            }else{
                registry->addComponent<UIContainerComponent>(entity, Stream::decodeUIContainerComponent(componentNode));
            }
            break;
        default:
            break;
    }

    Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(componentType));
}

Entity editor::ProjectUtils::getVirtualParent(Scene* scene, Entity entity) {
    Signature signature = scene->getSignature(entity);
    if (!signature.test(scene->getComponentId<ActionComponent>())) return NULL_ENTITY;
    if (signature.test(scene->getComponentId<Transform>())) return NULL_ENTITY;

    ActionComponent& action = scene->getComponent<ActionComponent>(entity);
    if (action.target != NULL_ENTITY && action.target != entity) {
        return action.target;
    }

    return NULL_ENTITY;
}

std::vector<Entity> editor::ProjectUtils::getVirtualChildren(Scene* scene, const std::vector<Entity>& parentEntities, const std::unordered_set<Entity>& excludedEntities) {
    std::vector<Entity> result;
    auto actionArr = scene->getComponentArray<ActionComponent>();
    if (!actionArr) {
        return result;
    }

    // Expand parent entities to include all Transform descendants
    std::vector<Entity> allEntities = parentEntities;
    auto transforms = scene->getComponentArray<Transform>();
    if (transforms) {
        for (const Entity& parent : parentEntities) {
            if (!scene->findComponent<Transform>(parent)) {
                continue;
            }
            size_t parentIdx = transforms->getIndex(parent);
            size_t branchEnd = scene->findBranchLastIndex(parent);
            for (size_t i = parentIdx + 1; i <= branchEnd; ++i) {
                Entity descendant = transforms->getEntity(i);
                if (std::find(allEntities.begin(), allEntities.end(), descendant) == allEntities.end()) {
                    allEntities.push_back(descendant);
                }
            }
        }
    }

    bool foundNew;
    do {
        foundNew = false;
        for (size_t i = 0; i < actionArr->size(); ++i) {
            Entity entity = actionArr->getEntity(i);
            if (excludedEntities.count(entity)) {
                continue;
            }
            Entity vParent = getVirtualParent(scene, entity);
            if (vParent != NULL_ENTITY
                && std::find(allEntities.begin(), allEntities.end(), vParent) != allEntities.end()
                && std::find(allEntities.begin(), allEntities.end(), entity) == allEntities.end()) {
                allEntities.push_back(entity);
                result.push_back(entity);
                foundNew = true;
            }
        }
    } while (foundNew);

    return result;
}

std::vector<Entity> editor::ProjectUtils::getBones2DUnder(Scene* scene, const std::vector<Entity>& roots) {
    std::vector<Entity> bones;
    auto transforms = scene->getComponentArray<Transform>();
    for (int i = 0; i < transforms->size(); i++) {
        Entity entity = transforms->getEntity(i);
        if (!scene->findComponent<Bone2DComponent>(entity)) {
            continue;
        }
        for (Entity current = entity; current != NULL_ENTITY; ) {
            if (std::find(roots.begin(), roots.end(), current) != roots.end()) {
                bones.push_back(entity);
                break;
            }
            Transform* transform = scene->findComponent<Transform>(current);
            current = transform ? transform->parent : NULL_ENTITY;
        }
    }
    return bones;
}

bool editor::ProjectUtils::addVehicle3DCmds(Project* project, uint32_t sceneId, Entity entity, MultiPropertyCmd* multiCmd) {
    Scene* scene = project->getScene(sceneId)->scene;
    const std::vector<Vehicle3DAxle> axles = PhysicsSystem::findVehicle3DAxles(scene, entity);

    if (!scene->findComponent<Vehicle3DComponent>(entity)) {
        multiCmd->addCommand(std::make_unique<AddComponentCmd>(project, sceneId, entity, ComponentType::Vehicle3DComponent));
    }
    if (!axles.empty()) {
        multiCmd->addPropertyCmd<std::vector<Vehicle3DAxle>>(project, sceneId, entity, ComponentType::Vehicle3DComponent, "axles", axles);
    }
    if (!scene->findComponent<Body3DComponent>(entity)) {
        multiCmd->addCommand(std::make_unique<AddComponentCmd>(project, sceneId, entity, ComponentType::Body3DComponent));
        multiCmd->addPropertyCmd<BodyType>(project, sceneId, entity, ComponentType::Body3DComponent, "type", BodyType::DYNAMIC);
        multiCmd->addPropertyCmd<Shape3D>(project, sceneId, entity, ComponentType::Body3DComponent, "shapes[0]", PhysicsSystem::fitVehicle3DBody(scene, entity, axles));
        multiCmd->addPropertyCmd<size_t>(project, sceneId, entity, ComponentType::Body3DComponent, "numShapes", 1);
    }

    return !axles.empty();
}

void editor::ProjectUtils::addMissingBone2DRests(Project* project, uint32_t sceneId, Entity skeleton, MultiPropertyCmd* multiCmd) {
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject || !sceneProject->scene || skeleton == NULL_ENTITY) {
        return;
    }
    Scene* scene = sceneProject->scene;
    // the skin bends from the bind pose, in the editor too
    for (Entity bone : getBones2DUnder(scene, {skeleton})) {
        const Bone2DComponent& bone2d = scene->getComponent<Bone2DComponent>(bone);
        const Transform* transform = scene->findComponent<Transform>(bone);
        if (bone2d.hasRest || !transform) {
            continue;
        }
        multiCmd->addPropertyCmd<Vector3>(project, sceneId, bone, ComponentType::Bone2DComponent, "restPosition", transform->position);
        multiCmd->addPropertyCmd<Quaternion>(project, sceneId, bone, ComponentType::Bone2DComponent, "restRotation", transform->rotation);
        multiCmd->addPropertyCmd<Vector3>(project, sceneId, bone, ComponentType::Bone2DComponent, "restScale", transform->scale);
        multiCmd->addPropertyCmd<bool>(project, sceneId, bone, ComponentType::Bone2DComponent, "hasRest", true);
    }
}

std::vector<PolygonPoint> editor::ProjectUtils::getPolygonGrid(const std::vector<PolygonPoint>& points, unsigned int columns, unsigned int rows) {
    if (points.empty()) {
        return {};
    }
    Vector3 low = points[0].position;
    Vector3 high = low;
    for (const PolygonPoint& point : points) {
        low = Vector3(std::min(low.x, point.position.x), std::min(low.y, point.position.y), 0.0f);
        high = Vector3(std::max(high.x, point.position.x), std::max(high.y, point.position.y), 0.0f);
    }
    std::vector<PolygonPoint> grid = MeshSystem::generatePolygonGrid(high.x - low.x, high.y - low.y, columns, rows);
    for (PolygonPoint& point : grid) {
        point.position += low;
    }
    return grid;
}

// as UISystem finds the parent of a layout
Entity editor::ProjectUtils::findLayoutParent(EntityRegistry* registry, Entity entity){
    Transform* transform = registry->findComponent<Transform>(entity);
    Entity parent = transform ? transform->parent : NULL_ENTITY;
    while (parent != NULL_ENTITY && !registry->findComponent<UILayoutComponent>(parent)){
        transform = registry->findComponent<Transform>(parent);
        parent = transform ? transform->parent : NULL_ENTITY;
    }

    return parent;
}

std::vector<Entity> editor::ProjectUtils::getOwnedCascadeEntities(EntityRegistry* registry,
        Entity owner, ComponentType componentType) {
    std::vector<Entity> result;
    auto append = [&](Entity entity) {
        if (entity != NULL_ENTITY && entity != owner &&
            std::find(result.begin(), result.end(), entity) == result.end()) {
            result.push_back(entity);
        }
    };

    if (componentType == ComponentType::ActionComponent) {
        const ActionComponent* action = registry->findComponent<ActionComponent>(owner);
        if (action && action->ownedTarget) {
            append(action->target);
        }
    } else if (componentType == ComponentType::AnimationComponent) {
        const AnimationComponent* animation = registry->findComponent<AnimationComponent>(owner);
        if (animation && animation->ownedActions) {
            for (const ActionFrame& frame : animation->actions) {
                append(frame.action);
            }
        }
    }

    // the parts a widget takes with it, as UISystem does
    auto appendPart = [&](Entity part) {
        if (part != NULL_ENTITY && registry->isEntityCreated(part) && registry->isParentOf(owner, part)) {
            append(part);
        }
    };
    if (componentType == ComponentType::ButtonComponent) {
        if (const ButtonComponent* button = registry->findComponent<ButtonComponent>(owner)) {
            appendPart(button->label);
        }
    } else if (componentType == ComponentType::PanelComponent) {
        if (const PanelComponent* panel = registry->findComponent<PanelComponent>(owner)) {
            for (Entity part : {panel->headerimage, panel->headercontainer, panel->headertext}) appendPart(part);
        }
    } else if (componentType == ComponentType::ProgressbarComponent) {
        if (const ProgressbarComponent* progressbar = registry->findComponent<ProgressbarComponent>(owner)) {
            appendPart(progressbar->fill);
        }
    } else if (componentType == ComponentType::ScrollbarComponent) {
        if (const ScrollbarComponent* scrollbar = registry->findComponent<ScrollbarComponent>(owner)) {
            appendPart(scrollbar->bar);
        }
    } else if (componentType == ComponentType::ScrollViewComponent) {
        if (const ScrollViewComponent* view = registry->findComponent<ScrollViewComponent>(owner)) {
            for (Entity part : {view->verticalBar, view->horizontalBar}) appendPart(part);
        }
    } else if (componentType == ComponentType::TextEditComponent) {
        if (const TextEditComponent* textedit = registry->findComponent<TextEditComponent>(owner)) {
            for (Entity part : {textedit->text, textedit->selection, textedit->cursor}) appendPart(part);
        }
    }

    return result;
}

YAML::Node editor::ProjectUtils::removeEntityComponent(EntityRegistry* registry, Entity entity, ComponentType componentType, std::vector<Entity>& entities, bool encodeComponent){
    YAML::Node oldComponent;

    // Editor commands own the undo policy for owned targets/actions. Suppress those two
    // callbacks here so component removal never destroys entities outside its recovery data.
    switch (componentType) {
        case ComponentType::Transform:
            if (encodeComponent){
                oldComponent = Stream::encodeTransform(registry->getComponent<Transform>(entity));
            }
            registry->removeComponent<Transform>(entity);
            ProjectUtils::sortEntitiesByTransformOrder(registry, entities);
            break;
        case ComponentType::MeshComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeMeshComponent(registry->getComponent<MeshComponent>(entity));
            }
            registry->removeComponent<MeshComponent>(entity);
            break;
        case ComponentType::UIComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeUIComponent(registry->getComponent<UIComponent>(entity));
            }
            registry->removeComponent<UIComponent>(entity);
            break;
        case ComponentType::UILayoutComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeUILayoutComponent(registry->getComponent<UILayoutComponent>(entity));
            }
            registry->removeComponent<UILayoutComponent>(entity);
            break;
        case ComponentType::ActionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeActionComponent(registry->getComponent<ActionComponent>(entity));
            }
            registry->getComponent<ActionComponent>(entity).ownedTarget = false;
            registry->removeComponent<ActionComponent>(entity);
            break;
        case ComponentType::AlphaActionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeAlphaActionComponent(registry->getComponent<AlphaActionComponent>(entity));
            }
            registry->removeComponent<AlphaActionComponent>(entity);
            break;
        case ComponentType::AnimationComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeAnimationComponent(registry->getComponent<AnimationComponent>(entity));
            }
            registry->getComponent<AnimationComponent>(entity).ownedActions = false;
            registry->removeComponent<AnimationComponent>(entity);
            break;
        case ComponentType::SoundComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeSoundComponent(registry->getComponent<SoundComponent>(entity));
            }
            registry->removeComponent<SoundComponent>(entity);
            break;
        case ComponentType::Body2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeBody2DComponent(registry->getComponent<Body2DComponent>(entity));
            }
            registry->removeComponent<Body2DComponent>(entity);
            break;
        case ComponentType::Body3DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeBody3DComponent(registry->getComponent<Body3DComponent>(entity));
            }
            registry->removeComponent<Body3DComponent>(entity);
            break;
        case ComponentType::BoneComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeBoneComponent(registry->getComponent<BoneComponent>(entity));
            }
            registry->removeComponent<BoneComponent>(entity);
            break;
        case ComponentType::SkinComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeSkinComponent(registry->getComponent<SkinComponent>(entity));
            }
            registry->removeComponent<SkinComponent>(entity);
            break;
        case ComponentType::ButtonComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeButtonComponent(registry->getComponent<ButtonComponent>(entity));
            }
            registry->removeComponent<ButtonComponent>(entity);
            break;
        case ComponentType::BundleComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeBundleComponent(registry->getComponent<BundleComponent>(entity));
            }
            registry->removeComponent<BundleComponent>(entity);
            break;
        case ComponentType::CameraComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeCameraComponent(registry->getComponent<CameraComponent>(entity));
            }
            registry->removeComponent<CameraComponent>(entity);
            break;
        case ComponentType::ColorActionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeColorActionComponent(registry->getComponent<ColorActionComponent>(entity));
            }
            registry->removeComponent<ColorActionComponent>(entity);
            break;
        case ComponentType::FogComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeFogComponent(registry->getComponent<FogComponent>(entity));
            }
            registry->removeComponent<FogComponent>(entity);
            break;
        case ComponentType::MirrorComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeMirrorComponent(registry->getComponent<MirrorComponent>(entity));
            }
            registry->removeComponent<MirrorComponent>(entity);
            break;
        case ComponentType::NetworkComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeNetworkComponent(registry->getComponent<NetworkComponent>(entity));
            }
            registry->removeComponent<NetworkComponent>(entity);
            break;
        case ComponentType::ReflectionProbeComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeReflectionProbeComponent(registry->getComponent<ReflectionProbeComponent>(entity));
            }
            registry->removeComponent<ReflectionProbeComponent>(entity);
            break;
        case ComponentType::WaterComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeWaterComponent(registry->getComponent<WaterComponent>(entity));
            }
            registry->removeComponent<WaterComponent>(entity);
            break;
        case ComponentType::WaterExclusionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeWaterExclusionComponent(registry->getComponent<WaterExclusionComponent>(entity));
            }
            registry->removeComponent<WaterExclusionComponent>(entity);
            break;
        case ComponentType::Light2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeLight2DComponent(registry->getComponent<Light2DComponent>(entity));
            }
            registry->removeComponent<Light2DComponent>(entity);
            break;
        case ComponentType::Occluder2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeOccluder2DComponent(registry->getComponent<Occluder2DComponent>(entity));
            }
            registry->removeComponent<Occluder2DComponent>(entity);
            break;
        case ComponentType::ImageComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeImageComponent(registry->getComponent<ImageComponent>(entity));
            }
            registry->removeComponent<ImageComponent>(entity);
            break;
        case ComponentType::InstancedMeshComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeInstancedMeshComponent(registry->getComponent<InstancedMeshComponent>(entity));
            }
            registry->removeComponent<InstancedMeshComponent>(entity);
            break;
        case ComponentType::Joint2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeJoint2DComponent(registry->getComponent<Joint2DComponent>(entity));
            }
            registry->removeComponent<Joint2DComponent>(entity);
            break;
        case ComponentType::Joint3DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeJoint3DComponent(registry->getComponent<Joint3DComponent>(entity));
            }
            registry->removeComponent<Joint3DComponent>(entity);
            break;
        case ComponentType::Character3DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeCharacter3DComponent(registry->getComponent<Character3DComponent>(entity));
            }
            registry->removeComponent<Character3DComponent>(entity);
            break;
        case ComponentType::Character2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeCharacter2DComponent(registry->getComponent<Character2DComponent>(entity));
            }
            registry->removeComponent<Character2DComponent>(entity);
            break;
        case ComponentType::SoftBody3DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeSoftBody3DComponent(registry->getComponent<SoftBody3DComponent>(entity));
            }
            registry->removeComponent<SoftBody3DComponent>(entity);
            break;
        case ComponentType::Bone2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeBone2DComponent(registry->getComponent<Bone2DComponent>(entity));
            }
            registry->removeComponent<Bone2DComponent>(entity);
            break;
        case ComponentType::IK2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeIK2DComponent(registry->getComponent<IK2DComponent>(entity));
            }
            registry->removeComponent<IK2DComponent>(entity);
            break;
        case ComponentType::Ragdoll2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeRagdoll2DComponent(registry->getComponent<Ragdoll2DComponent>(entity));
            }
            registry->removeComponent<Ragdoll2DComponent>(entity);
            break;
        case ComponentType::Skin2DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeSkin2DComponent(registry->getComponent<Skin2DComponent>(entity));
            }
            registry->removeComponent<Skin2DComponent>(entity);
            break;
        case ComponentType::IK3DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeIK3DComponent(registry->getComponent<IK3DComponent>(entity));
            }
            registry->removeComponent<IK3DComponent>(entity);
            break;
        case ComponentType::Ragdoll3DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeRagdoll3DComponent(registry->getComponent<Ragdoll3DComponent>(entity));
            }
            registry->removeComponent<Ragdoll3DComponent>(entity);
            break;
        case ComponentType::Vehicle3DComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeVehicle3DComponent(registry->getComponent<Vehicle3DComponent>(entity));
            }
            registry->removeComponent<Vehicle3DComponent>(entity);
            break;
        case ComponentType::KeyframeTracksComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeKeyframeTracksComponent(registry->getComponent<KeyframeTracksComponent>(entity));
            }
            registry->removeComponent<KeyframeTracksComponent>(entity);
            break;
        case ComponentType::LightComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeLightComponent(registry->getComponent<LightComponent>(entity));
            }
            registry->removeComponent<LightComponent>(entity);
            break;
        case ComponentType::LinesComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeLinesComponent(registry->getComponent<LinesComponent>(entity));
            }
            registry->removeComponent<LinesComponent>(entity);
            break;
        case ComponentType::MeshPolygonComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeMeshPolygonComponent(registry->getComponent<MeshPolygonComponent>(entity));
            }
            registry->removeComponent<MeshPolygonComponent>(entity);
            break;
        case ComponentType::ModelComponent: {
            ModelComponent& model = registry->getComponent<ModelComponent>(entity);
            const bool onlyFile = hasUntrackedModelEntities(registry, model, entities);
            if (encodeComponent){
                oldComponent = Stream::encodeModelComponent(model, onlyFile);
            }
            destroyUntrackedModelNodes(registry, model, entities);
            registry->removeComponent<ModelComponent>(entity);
            break;
        }
        case ComponentType::MorphTracksComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeMorphTracksComponent(registry->getComponent<MorphTracksComponent>(entity));
            }
            registry->removeComponent<MorphTracksComponent>(entity);
            break;
        case ComponentType::PanelComponent:
            if (encodeComponent){
                oldComponent = Stream::encodePanelComponent(registry->getComponent<PanelComponent>(entity));
            }
            registry->removeComponent<PanelComponent>(entity);
            break;
        case ComponentType::ParticlesComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeParticlesComponent(registry->getComponent<ParticlesComponent>(entity));
            }
            registry->removeComponent<ParticlesComponent>(entity);
            break;
        case ComponentType::PointsComponent:
            if (encodeComponent){
                oldComponent = Stream::encodePointsComponent(registry->getComponent<PointsComponent>(entity));
            }
            registry->removeComponent<PointsComponent>(entity);
            break;
        case ComponentType::PolygonComponent:
            if (encodeComponent){
                oldComponent = Stream::encodePolygonComponent(registry->getComponent<PolygonComponent>(entity));
            }
            registry->removeComponent<PolygonComponent>(entity);
            break;
        case ComponentType::PositionActionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodePositionActionComponent(registry->getComponent<PositionActionComponent>(entity));
            }
            registry->removeComponent<PositionActionComponent>(entity);
            break;
        case ComponentType::ProgressbarComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeProgressbarComponent(registry->getComponent<ProgressbarComponent>(entity));
            }
            registry->removeComponent<ProgressbarComponent>(entity);
            break;
        case ComponentType::RotateTracksComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeRotateTracksComponent(registry->getComponent<RotateTracksComponent>(entity));
            }
            registry->removeComponent<RotateTracksComponent>(entity);
            break;
        case ComponentType::RotationActionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeRotationActionComponent(registry->getComponent<RotationActionComponent>(entity));
            }
            registry->removeComponent<RotationActionComponent>(entity);
            break;
        case ComponentType::ScaleActionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeScaleActionComponent(registry->getComponent<ScaleActionComponent>(entity));
            }
            registry->removeComponent<ScaleActionComponent>(entity);
            break;
        case ComponentType::ScaleTracksComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeScaleTracksComponent(registry->getComponent<ScaleTracksComponent>(entity));
            }
            registry->removeComponent<ScaleTracksComponent>(entity);
            break;
        case ComponentType::ScriptComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeScriptComponent(registry->getComponent<ScriptComponent>(entity));
            }
            registry->removeComponent<ScriptComponent>(entity);
            break;
        case ComponentType::ScrollbarComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeScrollbarComponent(registry->getComponent<ScrollbarComponent>(entity));
            }
            registry->removeComponent<ScrollbarComponent>(entity);
            break;
        case ComponentType::ScrollViewComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeScrollViewComponent(registry->getComponent<ScrollViewComponent>(entity));
            }
            registry->removeComponent<ScrollViewComponent>(entity);
            break;
        case ComponentType::SkyComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeSkyComponent(registry->getComponent<SkyComponent>(entity));
            }
            registry->removeComponent<SkyComponent>(entity);
            break;
        case ComponentType::SpriteAnimationComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeSpriteAnimationComponent(registry->getComponent<SpriteAnimationComponent>(entity));
            }
            registry->removeComponent<SpriteAnimationComponent>(entity);
            break;
        case ComponentType::SpriteComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeSpriteComponent(registry->getComponent<SpriteComponent>(entity));
            }
            registry->removeComponent<SpriteComponent>(entity);
            break;
        case ComponentType::TerrainComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeTerrainComponent(registry->getComponent<TerrainComponent>(entity));
            }
            registry->removeComponent<TerrainComponent>(entity);
            break;
        case ComponentType::TextComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeTextComponent(registry->getComponent<TextComponent>(entity));
            }
            registry->removeComponent<TextComponent>(entity);
            break;
        case ComponentType::TextEditComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeTextEditComponent(registry->getComponent<TextEditComponent>(entity));
            }
            registry->removeComponent<TextEditComponent>(entity);
            break;
        case ComponentType::TilemapComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeTilemapComponent(registry->getComponent<TilemapComponent>(entity));
            }
            registry->removeComponent<TilemapComponent>(entity);
            break;
        case ComponentType::TimedActionComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeTimedActionComponent(registry->getComponent<TimedActionComponent>(entity));
            }
            registry->removeComponent<TimedActionComponent>(entity);
            break;
        case ComponentType::TranslateTracksComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeTranslateTracksComponent(registry->getComponent<TranslateTracksComponent>(entity));
            }
            registry->removeComponent<TranslateTracksComponent>(entity);
            break;
        case ComponentType::UIContainerComponent:
            if (encodeComponent){
                oldComponent = Stream::encodeUIContainerComponent(registry->getComponent<UIContainerComponent>(entity));
            }
            registry->removeComponent<UIContainerComponent>(entity);
            break;
        default:
            break;
    }

    Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(componentType));

    return oldComponent;
}

void editor::ProjectUtils::reconcileTrackedEntities(EntityRegistry* registry, std::vector<Entity>& entities, Project* project, uint32_t sceneId){
    bool clearSelection = false;
    SceneProject* sceneProject = project ? project->getScene(sceneId) : nullptr;

    auto firstRemoved = std::remove_if(entities.begin(), entities.end(), [&](Entity entity) {
        if (registry->isEntityCreated(entity)) {
            return false;
        }
        if (project && project->isSelectedEntity(sceneId, entity)) {
            clearSelection = true;
        }
        if (sceneProject && sceneProject->mainCamera == entity) {
            sceneProject->mainCamera = NULL_ENTITY;
        }
        return true;
    });
    entities.erase(firstRemoved, entities.end());

    if (clearSelection) {
        project->clearSelectedEntities(sceneId);
    }
}

// Vector3(1, 2, 3), as a script would write it
template<typename T>
static bool getLuaVector(lua_State* L, int idx, T& vector) {
    if (!luabridge::Stack<T>::isInstance(L, idx)) {
        return false;
    }
    if (auto value = luabridge::Stack<T>::get(L, idx)) {
        vector = value.value();
    }
    return true;
}

ScriptPropertyValue editor::ProjectUtils::luaValueToScriptPropertyValue(lua_State* L, int idx, ScriptPropertyType type) {
    // The vector cases push onto the stack, moving a relative index off the table
    idx = lua_absindex(L, idx);

    // a raised error here has no pcall and aborts the editor
    auto number = [L](int index, lua_Number fallback) {
        return lua_isnumber(L, index) ? lua_tonumber(L, index) : fallback;
    };

    switch (type) {
    case ScriptPropertyType::Bool:
        return ScriptPropertyValue(lua_toboolean(L, idx) != 0);

    case ScriptPropertyType::Int: {
        // NaN fails both tests
        const lua_Number value = number(idx, 0);
        const bool fits = value >= std::numeric_limits<int>::min() && value <= std::numeric_limits<int>::max();
        return ScriptPropertyValue(fits ? (int)value : 0);
    }

    case ScriptPropertyType::Float:
        return ScriptPropertyValue((float)number(idx, 0.0));

    case ScriptPropertyType::String:
        if (lua_isstring(L, idx))
            return ScriptPropertyValue(std::string(lua_tostring(L, idx)));
        return ScriptPropertyValue(std::string());

    case ScriptPropertyType::Vector2: {
        Vector2 v(0, 0);
        if (!getLuaVector(L, idx, v) && lua_istable(L, idx)) {
            lua_rawgeti(L, idx, 1);
            lua_rawgeti(L, idx, 2);
            v.x = (float)number(-2, 0.0);
            v.y = (float)number(-1, 0.0);
            lua_pop(L, 2);
        }
        return ScriptPropertyValue(v);
    }

    case ScriptPropertyType::Vector3:
    case ScriptPropertyType::Color3: {
        Vector3 v(0, 0, 0);
        if (!getLuaVector(L, idx, v) && lua_istable(L, idx)) {
            lua_rawgeti(L, idx, 1);
            lua_rawgeti(L, idx, 2);
            lua_rawgeti(L, idx, 3);
            v.x = (float)number(-3, 0.0);
            v.y = (float)number(-2, 0.0);
            v.z = (float)number(-1, 0.0);
            lua_pop(L, 3);
        }
        return ScriptPropertyValue(v);
    }

    case ScriptPropertyType::Vector4:
    case ScriptPropertyType::Color4: {
        Vector4 v(0, 0, 0, 1);
        if (!getLuaVector(L, idx, v) && lua_istable(L, idx)) {
            lua_rawgeti(L, idx, 1);
            lua_rawgeti(L, idx, 2);
            lua_rawgeti(L, idx, 3);
            lua_rawgeti(L, idx, 4);
            v.x = (float)number(-4, 0.0);
            v.y = (float)number(-3, 0.0);
            v.z = (float)number(-2, 0.0);
            v.w = (float)number(-1, 1.0);
            lua_pop(L, 4);
        }
        return ScriptPropertyValue(v);
    }

    case ScriptPropertyType::EntityReference: {
        // For now, leave as null entity. The editor will fill it later.
        return ScriptPropertyValue(EntityReference{NULL_ENTITY, 0});
    }

    case ScriptPropertyType::Button:
        break;
    }

    return ScriptPropertyValue{};
}

void editor::ProjectUtils::loadLuaScriptProperties(ScriptEntry& entry, const std::string& luaPath) {
    lua_State* L = LuaBinding::getLuaState();
    if (!L) return;

    // One result, even from a script that returns nothing
    if (luaL_loadfile(L, luaPath.c_str()) != LUA_OK || lua_pcall(L, 0, 1, 0) != LUA_OK) {
        Out::error("Failed to load Lua script \"%s\": %s", luaPath.c_str(), lua_tostring(L, -1));
        lua_pop(L, 1);
        return;
    }

    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }

    parseLuaPropertiesTable(L, entry);
}

void editor::ProjectUtils::loadLuaScriptPropertiesFromString(ScriptEntry& entry, const std::string& scriptContent, const std::string& chunkName) {
    lua_State* L = LuaBinding::getLuaState();
    if (!L) return;

    if (luaL_loadstring(L, scriptContent.c_str()) != LUA_OK || lua_pcall(L, 0, 1, 0) != LUA_OK) {
        // Silently ignore parse errors for in-memory content (code may be mid-edit)
        lua_pop(L, 1);
        return;
    }

    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }

    parseLuaPropertiesTable(L, entry);
}

// t[field] with __index, nil if that raises
static void getField(lua_State* L, const char* field) {
    lua_pushcfunction(L, [](lua_State* L) {
        lua_gettable(L, 1);
        return 1;
    });
    lua_pushvalue(L, -2);
    lua_pushstring(L, field);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK) {
        lua_pop(L, 1);
        lua_pushnil(L);
    }
}

static void parseLuaPropertiesTable(lua_State* L, ScriptEntry& entry) {
    entry.properties.clear();

    getField(L, "properties");  // Stack: script_table, properties_table

    if (lua_istable(L, -1)) {
        lua_pushnil(L);  // Stack: script_table, properties_table, nil
        while (lua_next(L, -2) != 0) {  // Stack: script_table, properties_table, key, property_table
            if (lua_istable(L, -1)) {
                ScriptProperty prop;

                getField(L, "name");
                if (lua_isstring(L, -1)) prop.name = lua_tostring(L, -1);
                lua_pop(L, 1);

                getField(L, "displayName");
                prop.displayName = lua_isstring(L, -1) ? lua_tostring(L, -1) : prop.name;
                lua_pop(L, 1);

                getField(L, "type");
                if (lua_isstring(L, -1)) {
                    std::string typeStr = lua_tostring(L, -1);
                    std::string typeLower = typeStr;
                    std::transform(typeLower.begin(), typeLower.end(), typeLower.begin(), 
                                [](unsigned char c){ return (char)std::tolower(c); });

                    if (typeLower == "bool" || typeLower == "boolean"){
                        prop.type = ScriptPropertyType::Bool;
                    }else if (typeLower == "int"  || typeLower == "integer"){
                        prop.type = ScriptPropertyType::Int;
                    }else if (typeLower == "float" || typeLower == "number"){
                        prop.type = ScriptPropertyType::Float;
                    }else if (typeLower == "string"){
                        prop.type = ScriptPropertyType::String;
                    }else if (typeLower == "vector2" || typeLower == "vec2"){
                        prop.type = ScriptPropertyType::Vector2;
                    }else if (typeLower == "vector3" || typeLower == "vec3"){
                        prop.type = ScriptPropertyType::Vector3;
                    }else if (typeLower == "vector4" || typeLower == "vec4"){
                        prop.type = ScriptPropertyType::Vector4;
                    }else if (typeLower == "color3"){
                        prop.type = ScriptPropertyType::Color3;
                    }else if (typeLower == "color4"){
                        prop.type = ScriptPropertyType::Color4;
                    }else if (typeLower == "entity" || typeLower == "entitypointer" || typeLower == "pointer"){
                        prop.type = ScriptPropertyType::EntityReference;
                    }else{
                        prop.type = ScriptPropertyType::EntityReference;
                        prop.ptrTypeName = typeStr;
                    }
                } else {
                    prop.type = ScriptPropertyType::Float;
                }
                lua_pop(L, 1);

                // calls the function of its name; "Button" is a UI button
                getField(L, "button");
                if (lua_toboolean(L, -1)) prop.type = ScriptPropertyType::Button;
                lua_pop(L, 1);

                // a list of names; an int keeps the position, from 1
                getField(L, "options");
                if (lua_istable(L, -1) && (prop.type == ScriptPropertyType::Int || prop.type == ScriptPropertyType::String)) {
                    const lua_Integer count = static_cast<lua_Integer>(lua_rawlen(L, -1));
                    for (lua_Integer i = 1; i <= count; i++) {
                        lua_rawgeti(L, -1, i);
                        if (lua_isstring(L, -1)) {
                            prop.options.push_back({lua_tostring(L, -1), prop.type == ScriptPropertyType::Int ? static_cast<int>(i) : 0});
                        }
                        lua_pop(L, 1);
                    }
                }
                lua_pop(L, 1);

                getField(L, "default");
                prop.defaultValue = editor::ProjectUtils::luaValueToScriptPropertyValue(L, -1, prop.type);
                if (!prop.options.empty() && !prop.isOption(prop.defaultValue)) {
                    const ScriptPropertyOption& first = prop.options.front();
                    prop.defaultValue = (prop.type == ScriptPropertyType::String) ? ScriptPropertyValue(first.name) : ScriptPropertyValue(first.value);
                }
                prop.value = prop.defaultValue;
                lua_pop(L, 1);

                entry.properties.push_back(std::move(prop));
            }
            lua_pop(L, 1);  // pop value, keep key
        }
    }

    lua_pop(L, 2);  // pop properties_table and script_table
}

void editor::ProjectUtils::collectEntities(const YAML::Node& entityNode, std::vector<Entity>& allEntities) {
    if (!entityNode || !entityNode.IsMap())
        return;

    if (entityNode["members"] && entityNode["members"].IsSequence()) {
        for (const auto& member : entityNode["members"]) {
            collectEntities(member, allEntities);
        }
        return;
    }

    if (entityNode["entity"]) {
        allEntities.push_back(entityNode["entity"].as<Entity>());
    }

    // Recursively process children
    if (entityNode["children"] && entityNode["children"].IsSequence()) {
        for (const auto& child : entityNode["children"]) {
            collectEntities(child, allEntities);
        }
    }
}

editor::Command* editor::ProjectUtils::buildDuplicateTileCmd(Project* project, uint32_t sceneId, Entity entity, unsigned int tileIndex) {
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject || !sceneProject->scene) {
        return nullptr;
    }

    TilemapComponent* tilemap = sceneProject->scene->findComponent<TilemapComponent>(entity);
    if (!tilemap || tileIndex >= tilemap->numTiles) {
        return nullptr;
    }

    unsigned int newSlot = tilemap->numTiles;
    if (!tilemap->tiles.validIndex(static_cast<int>(newSlot))) {
        return nullptr;
    }

    ComponentType cpType = ComponentType::TilemapComponent;
    MultiPropertyCmd* multiCmd = new MultiPropertyCmd();

    const TileData& src = tilemap->tiles[tileIndex];
    std::string dstPrefix = "tiles[" + std::to_string(newSlot) + "]";

    // Copy tile data with a small position offset
    multiCmd->addPropertyCmd<std::string>(project, sceneId, entity, cpType, dstPrefix + ".name", src.name);
    multiCmd->addPropertyCmd<int>(project, sceneId, entity, cpType, dstPrefix + ".rectId", src.rectId);
    multiCmd->addPropertyCmd<Vector2>(project, sceneId, entity, cpType, dstPrefix + ".position", src.position + Vector2(10.0f, 10.0f));
    multiCmd->addPropertyCmd<float>(project, sceneId, entity, cpType, dstPrefix + ".width", src.width);
    multiCmd->addPropertyCmd<float>(project, sceneId, entity, cpType, dstPrefix + ".height", src.height);
    multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, dstPrefix + ".flipH", src.flipH);
    multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, dstPrefix + ".flipV", src.flipV);
    multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, dstPrefix + ".flipD", src.flipD);

    multiCmd->addPropertyCmd<unsigned int>(project, sceneId, entity, cpType, "numTiles", (unsigned int)(newSlot + 1));

    editor::Command::seal(multiCmd);
    return multiCmd;
}

editor::Command* editor::ProjectUtils::buildDeleteTileCmd(Project* project, uint32_t sceneId, Entity entity, unsigned int tileIndex) {
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject || !sceneProject->scene) {
        return nullptr;
    }

    TilemapComponent* tilemap = sceneProject->scene->findComponent<TilemapComponent>(entity);
    if (!tilemap || tileIndex >= tilemap->numTiles) {
        return nullptr;
    }

    ComponentType cpType = ComponentType::TilemapComponent;
    MultiPropertyCmd* multiCmd = new MultiPropertyCmd();

    // Shift tiles down
    for (unsigned int j = tileIndex; j < tilemap->numTiles - 1; j++) {
        std::string dstPrefix = "tiles[" + std::to_string(j) + "]";
        multiCmd->addPropertyCmd<std::string>(project, sceneId, entity, cpType, dstPrefix + ".name", tilemap->tiles[j + 1].name);
        multiCmd->addPropertyCmd<int>(project, sceneId, entity, cpType, dstPrefix + ".rectId", tilemap->tiles[j + 1].rectId);
        multiCmd->addPropertyCmd<Vector2>(project, sceneId, entity, cpType, dstPrefix + ".position", tilemap->tiles[j + 1].position);
        multiCmd->addPropertyCmd<float>(project, sceneId, entity, cpType, dstPrefix + ".width", tilemap->tiles[j + 1].width);
        multiCmd->addPropertyCmd<float>(project, sceneId, entity, cpType, dstPrefix + ".height", tilemap->tiles[j + 1].height);
        multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, dstPrefix + ".flipH", tilemap->tiles[j + 1].flipH);
        multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, dstPrefix + ".flipV", tilemap->tiles[j + 1].flipV);
        multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, dstPrefix + ".flipD", tilemap->tiles[j + 1].flipD);
    }

    // Clear last slot
    unsigned int lastIdx = tilemap->numTiles - 1;
    std::string lastPrefix = "tiles[" + std::to_string(lastIdx) + "]";
    multiCmd->addPropertyCmd<std::string>(project, sceneId, entity, cpType, lastPrefix + ".name", std::string(""));
    multiCmd->addPropertyCmd<int>(project, sceneId, entity, cpType, lastPrefix + ".rectId", 0);
    multiCmd->addPropertyCmd<Vector2>(project, sceneId, entity, cpType, lastPrefix + ".position", Vector2(0, 0));
    multiCmd->addPropertyCmd<float>(project, sceneId, entity, cpType, lastPrefix + ".width", 0.0f);
    multiCmd->addPropertyCmd<float>(project, sceneId, entity, cpType, lastPrefix + ".height", 0.0f);
    multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, lastPrefix + ".flipH", false);
    multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, lastPrefix + ".flipV", false);
    multiCmd->addPropertyCmd<bool>(project, sceneId, entity, cpType, lastPrefix + ".flipD", false);

    // Decrement count
    multiCmd->addPropertyCmd<unsigned int>(project, sceneId, entity, cpType, "numTiles", (unsigned int)(tilemap->numTiles - 1));

    editor::Command::seal(multiCmd);
    return multiCmd;
}

void editor::ProjectUtils::setTileFrames(MultiPropertyCmd* multiCmd, Project* project, uint32_t sceneId, Entity entity, const TilemapComponent& tilemap, std::vector<TileFrameData> frames) {
    ComponentType cpType = ComponentType::TilemapComponent;
    const unsigned int numFrames = (unsigned int)frames.size();
    // the slots left over are cleared
    frames.resize(std::max(numFrames, tilemap.numFrames));
    for (size_t i = 0; i < frames.size(); i++) {
        std::string prefix = "frames[" + std::to_string(i) + "]";
        multiCmd->addPropertyCmd<int>(project, sceneId, entity, cpType, prefix + ".rectId", frames[i].rectId);
        multiCmd->addPropertyCmd<int>(project, sceneId, entity, cpType, prefix + ".frameId", frames[i].frameId);
        multiCmd->addPropertyCmd<int>(project, sceneId, entity, cpType, prefix + ".time", frames[i].time);
    }
    multiCmd->addPropertyCmd<unsigned int>(project, sceneId, entity, cpType, "numFrames", numFrames);
}

void editor::ProjectUtils::remapTileFrames(MultiPropertyCmd* multiCmd, Project* project, uint32_t sceneId, Entity entity, const TilemapComponent& tilemap, const std::vector<int>& rectRemap) {
    if (tilemap.numFrames == 0) {
        return;
    }

    auto remap = [&](int rectId) {
        return (rectId >= 0 && rectId < (int)rectRemap.size()) ? rectRemap[rectId] : -1;
    };

    std::vector<TileFrameData> frames;
    for (unsigned int i = 0; i < tilemap.numFrames; i++) {
        TileFrameData frame = tilemap.frames[i];
        frame.rectId = remap(frame.rectId);
        frame.frameId = remap(frame.frameId);
        if (frame.rectId >= 0 && frame.frameId >= 0) {
            frames.push_back(frame);
        }
    }
    setTileFrames(multiCmd, project, sceneId, entity, tilemap, frames);
}

editor::Command* editor::ProjectUtils::buildDeleteInstancesCmd(Project* project, uint32_t sceneId, Entity entity, std::vector<int> indices) {
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject || !sceneProject->scene) {
        return nullptr;
    }

    InstancedMeshComponent* instmesh = sceneProject->scene->findComponent<InstancedMeshComponent>(entity);
    std::sort(indices.rbegin(), indices.rend());
    if (!instmesh || indices.empty() || indices.front() >= (int)instmesh->instances.size()) {
        return nullptr;
    }

    std::vector<InstanceData> newInstances = instmesh->instances;
    for (int index : indices) newInstances.erase(newInstances.begin() + index);

    // back by undo, they are selected again and not the whole mesh
    const size_t count = instmesh->instances.size();
    auto reselect = [=](){
        SceneProject* sceneProject = project->getScene(sceneId);
        const InstancedMeshComponent* instmesh = sceneProject->scene->findComponent<InstancedMeshComponent>(entity);
        if (!sceneProject->sceneRender || !instmesh || instmesh->instances.size() != count) return;
        for (int index : indices) sceneProject->sceneRender->selectInstance(entity, index, true);
    };

    auto* cmd = new PropertyCmd<std::vector<InstanceData>>(project, sceneId, entity, ComponentType::InstancedMeshComponent, "instances", newInstances, reselect);
    editor::Command::seal(cmd);
    return cmd;
}

editor::Command* editor::ProjectUtils::buildDuplicateInstanceCmd(Project* project, uint32_t sceneId, Entity entity, unsigned int instanceIndex) {
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject || !sceneProject->scene) {
        return nullptr;
    }

    InstancedMeshComponent* instmesh = sceneProject->scene->findComponent<InstancedMeshComponent>(entity);
    if (!instmesh || instanceIndex >= instmesh->instances.size()) {
        return nullptr;
    }

    std::vector<InstanceData> newInstances = instmesh->instances;
    newInstances.push_back(instmesh->instances[instanceIndex]);

    auto* cmd = new PropertyCmd<std::vector<InstanceData>>(project, sceneId, entity, ComponentType::InstancedMeshComponent, "instances", newInstances);
    editor::Command::seal(cmd);
    return cmd;
}

void editor::ProjectUtils::removeDynamicInstmesh(Entity entity, const YAML::Node& savedComponents, EntityRegistry* registry) {
    if (!savedComponents || savedComponents.IsNull()) return;
    if (savedComponents[Catalog::getComponentName(ComponentType::InstancedMeshComponent, true)]) return;
    if (entity == NULL_ENTITY || !registry->isEntityCreated(entity)) return;
    if (registry->getSignature(entity).test(registry->getComponentId<InstancedMeshComponent>())) {
        registry->removeComponent<InstancedMeshComponent>(entity);
    }
}

void editor::ProjectUtils::updateActionPreviewSnapshot(Entity entity, YAML::Node& components, EntityRegistry* registry) {
    if (!components || components.IsNull()) return;
    if (entity == NULL_ENTITY || !registry->isEntityCreated(entity)) return;

    // the current settings replace the snapshot, but the keys the preview itself changes keep their old values
    auto update = [&](ComponentType type, auto encode, const auto& comp, std::initializer_list<const char*> runtimeKeys) {
        const std::string componentName = Catalog::getComponentName(type, true);
        const YAML::Node originalNode = components[componentName];
        if (!originalNode || originalNode.IsNull()) return;
        YAML::Node encoded = encode(comp);
        for (const char* key : runtimeKeys) {
            if (originalNode[key]) {
                encoded[key] = originalNode[key];
            }
        }
        components[componentName] = encoded;
    };

    if (auto* comp = registry->findComponent<ActionComponent>(entity)) {
        update(ComponentType::ActionComponent, Stream::encodeActionComponent, *comp, {"state"});
    }
    if (auto* comp = registry->findComponent<KeyframeTracksComponent>(entity)) {
        update(ComponentType::KeyframeTracksComponent, Stream::encodeKeyframeTracksComponent, *comp, {"index", "interpolation"});
    }
    if (auto* comp = registry->findComponent<TimedActionComponent>(entity)) {
        update(ComponentType::TimedActionComponent, Stream::encodeTimedActionComponent, *comp, {});
    }
    if (auto* comp = registry->findComponent<PositionActionComponent>(entity)) {
        update(ComponentType::PositionActionComponent, Stream::encodePositionActionComponent, *comp, {});
    }
    if (auto* comp = registry->findComponent<RotationActionComponent>(entity)) {
        update(ComponentType::RotationActionComponent, Stream::encodeRotationActionComponent, *comp, {});
    }
    if (auto* comp = registry->findComponent<ScaleActionComponent>(entity)) {
        update(ComponentType::ScaleActionComponent, Stream::encodeScaleActionComponent, *comp, {});
    }
    if (auto* comp = registry->findComponent<ColorActionComponent>(entity)) {
        update(ComponentType::ColorActionComponent, Stream::encodeColorActionComponent, *comp, {});
    }
    if (auto* comp = registry->findComponent<AlphaActionComponent>(entity)) {
        update(ComponentType::AlphaActionComponent, Stream::encodeAlphaActionComponent, *comp, {});
    }
    if (auto* comp = registry->findComponent<ParticlesComponent>(entity)) {
        // the runtime forces "emitter" on at start and off when a non-looping system runs out
        update(ComponentType::ParticlesComponent, Stream::encodeParticlesComponent, *comp, {"emitter"});
    }
}

namespace {

using EntityClassInfo = editor::ProjectUtils::EntityClassInfo;

// Base each class inherits, stated next to the component that selects it
EntityClassInfo meshClass(const char* name)   { return {name, true,  true }; }
EntityClassInfo objectClass(const char* name) { return {name, true,  false}; }
EntityClassInfo handleClass(const char* name) { return {name, false, false}; }

} // namespace

editor::ProjectUtils::EntityClassInfo editor::ProjectUtils::getEntityClassInfo(Scene* scene, Entity entity) {
    if (!scene || entity == NULL_ENTITY || !scene->isEntityCreated(entity)) return handleClass("EntityHandle");

    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<ModelComponent>()))       return meshClass("Model");
    if (signature.test(scene->getComponentId<BoneComponent>()))        return objectClass("Bone");
    if (signature.test(scene->getComponentId<TilemapComponent>()))     return meshClass("Tilemap");
    if (signature.test(scene->getComponentId<TerrainComponent>()))     return meshClass("Terrain");
    if (signature.test(scene->getComponentId<SpriteComponent>()))      return meshClass("Sprite");
    if (signature.test(scene->getComponentId<PointsComponent>()))      return objectClass("Points");
    if (signature.test(scene->getComponentId<LinesComponent>()))       return objectClass("Lines");
    if (signature.test(scene->getComponentId<PolygonComponent>()))     return objectClass("Polygon");
    if (signature.test(scene->getComponentId<MeshPolygonComponent>())) return meshClass("MeshPolygon");
    if (signature.test(scene->getComponentId<MirrorComponent>()))      return meshClass("Mirror");
    if (signature.test(scene->getComponentId<WaterComponent>()))       return objectClass("Water");
    if (signature.test(scene->getComponentId<MeshComponent>()))        return meshClass("Mesh");
    if (signature.test(scene->getComponentId<SkyComponent>()))         return handleClass("SkyBox");
    if (signature.test(scene->getComponentId<FogComponent>()))         return handleClass("Fog");
    if (signature.test(scene->getComponentId<SoundComponent>()))       return handleClass("Sound");
    if (signature.test(scene->getComponentId<ButtonComponent>()))      return objectClass("Button");
    if (signature.test(scene->getComponentId<ScrollbarComponent>()))   return objectClass("Scrollbar");
    if (signature.test(scene->getComponentId<ScrollViewComponent>()))  return objectClass("ScrollView");
    if (signature.test(scene->getComponentId<ProgressbarComponent>())) return objectClass("Progressbar");
    if (signature.test(scene->getComponentId<TextEditComponent>()))    return objectClass("TextEdit");
    if (signature.test(scene->getComponentId<TextComponent>()))        return objectClass("Text");
    if (signature.test(scene->getComponentId<PanelComponent>()))       return objectClass("Panel");
    if (signature.test(scene->getComponentId<ImageComponent>()))       return objectClass("Image");
    if (signature.test(scene->getComponentId<UIContainerComponent>())) return objectClass("Container");
    if (signature.test(scene->getComponentId<UILayoutComponent>()))    return objectClass("UILayout");
    if (signature.test(scene->getComponentId<Light2DComponent>()))     return objectClass("Light2D");
    if (signature.test(scene->getComponentId<Occluder2DComponent>()))  return objectClass("Occluder2D");
    if (signature.test(scene->getComponentId<Bone2DComponent>()))      return objectClass("Bone2D");
    if (signature.test(scene->getComponentId<LightComponent>()))       return objectClass("Light");
    if (signature.test(scene->getComponentId<CameraComponent>()))      return objectClass("Camera");
    if (signature.test(scene->getComponentId<ReflectionProbeComponent>())) return objectClass("ReflectionProbe");
    if (signature.test(scene->getComponentId<WaterExclusionComponent>())) return objectClass("WaterExclusion");
    if (signature.test(scene->getComponentId<Body2DComponent>()))      return handleClass("Body2D");
    if (signature.test(scene->getComponentId<Character2DComponent>())) return handleClass("Character2D");
    if (signature.test(scene->getComponentId<Vehicle3DComponent>())) return handleClass("Vehicle3D");
    if (signature.test(scene->getComponentId<Body3DComponent>()))      return handleClass("Body3D");
    if (signature.test(scene->getComponentId<Character3DComponent>())) return handleClass("Character3D");
    if (signature.test(scene->getComponentId<SoftBody3DComponent>())) return handleClass("SoftBody3D");
    if (signature.test(scene->getComponentId<Ragdoll3DComponent>())) return handleClass("Ragdoll3D");
    if (signature.test(scene->getComponentId<Ragdoll2DComponent>())) return handleClass("Ragdoll2D");
    if (signature.test(scene->getComponentId<Joint2DComponent>()))     return handleClass("Joint2D");
    if (signature.test(scene->getComponentId<Joint3DComponent>()))     return handleClass("Joint3D");
    if (signature.test(scene->getComponentId<AlphaActionComponent>())) return handleClass("AlphaAction");
    if (signature.test(scene->getComponentId<ColorActionComponent>())) return handleClass("ColorAction");
    if (signature.test(scene->getComponentId<PositionActionComponent>())) return handleClass("PositionAction");
    if (signature.test(scene->getComponentId<RotationActionComponent>())) return handleClass("RotationAction");
    if (signature.test(scene->getComponentId<ScaleActionComponent>())) return handleClass("ScaleAction");
    if (signature.test(scene->getComponentId<TimedActionComponent>())) return handleClass("TimedAction");
    if (signature.test(scene->getComponentId<AnimationComponent>()))   return handleClass("Animation");
    if (signature.test(scene->getComponentId<SpriteAnimationComponent>())) return handleClass("SpriteAnimation");
    if (signature.test(scene->getComponentId<MorphTracksComponent>())) return handleClass("MorphTracks");
    if (signature.test(scene->getComponentId<RotateTracksComponent>())) return handleClass("RotateTracks");
    if (signature.test(scene->getComponentId<ScaleTracksComponent>())) return handleClass("ScaleTracks");
    if (signature.test(scene->getComponentId<TranslateTracksComponent>())) return handleClass("TranslateTracks");
    if (signature.test(scene->getComponentId<KeyframeTracksComponent>())) return handleClass("KeyframeTracks");
    if (signature.test(scene->getComponentId<ParticlesComponent>()))   return handleClass("Particles");
    if (signature.test(scene->getComponentId<ActionComponent>()))      return handleClass("Action");
    if (signature.test(scene->getComponentId<Transform>()))            return objectClass("Object");

    // generic engine type for entities with no recognized component: valid as a
    // C++ pointer type (doriax::EntityHandle*) and known to the Lua dispatcher
    return handleClass("EntityHandle");
}

std::string editor::ProjectUtils::getEntityTypeName(Scene* scene, Entity entity) {
    return getEntityClassInfo(scene, entity).name;
}

// "%20" and the like of a glTF uri
static std::string decodeUri(const std::string& uri) {
    std::string decoded;
    for (size_t i = 0; i < uri.size(); i++) {
        if (uri[i] == '%' && i + 2 < uri.size() && std::isxdigit(static_cast<unsigned char>(uri[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(uri[i + 2]))) {
            decoded += static_cast<char>(std::stoi(uri.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            decoded += uri[i];
        }
    }
    return decoded;
}

std::vector<std::filesystem::path> editor::ProjectUtils::getModelImages(const std::filesystem::path& modelFile, const std::filesystem::path& folder, bool dataOnly) {
    namespace fs = std::filesystem;
    std::vector<fs::path> images;
    const fs::path base = folder.empty() ? modelFile.parent_path() : folder;

    std::string extension = modelFile.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), ::tolower);
    std::ifstream stream(modelFile, std::ios::binary);
    if (!stream) {
        return images;
    }

    if (extension == ".gltf" || extension == ".glb") {
        std::string text;
        if (extension == ".glb") {
            // the header, then the JSON chunk
            uint32_t header[5] = {};
            std::error_code ec;
            const std::uintmax_t fileSize = fs::file_size(modelFile, ec);
            // a chunk longer than the file is no chunk
            if (ec || !stream.read(reinterpret_cast<char*>(header), sizeof(header)) || header[0] != 0x46546C67 ||
                    header[4] != 0x4E4F534A || header[3] > fileSize - sizeof(header)) {
                return images;
            }
            text.resize(header[3]);
            stream.read(text.data(), header[3]);
        } else {
            text.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        }

        const nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
        if (json.is_discarded() || !json.contains("images") || !json["images"].is_array()) {
            return images;
        }
        std::set<int> data; // images
        const auto getIndex = [](const nlohmann::json& node, const std::string& path) {
            const nlohmann::json::json_pointer pointer(path);
            return node.contains(pointer) && node[pointer].is_number_integer() ? node[pointer].get<int>() : -1;
        };
        for (const nlohmann::json& material : json.contains("materials") ? json["materials"] : nlohmann::json::array()) {
            for (const char* slot : {"/normalTexture/index", "/occlusionTexture/index", "/pbrMetallicRoughness/metallicRoughnessTexture/index"}) {
                data.insert(getIndex(json, "/textures/" + std::to_string(getIndex(material, slot)) + "/source"));
            }
        }
        for (size_t i = 0; i < json["images"].size(); i++) {
            const nlohmann::json& image = json["images"][i];
            if (!image.is_object() || !image.contains("uri") || !image["uri"].is_string() || (dataOnly && !data.count((int)i))) {
                continue;
            }
            const std::string uri = image["uri"].get<std::string>();
            // not one the file carries
            if (uri.rfind("data:", 0) != 0) {
                images.push_back((base / FileUtils::pathFromUtf8(decodeUri(uri))).lexically_normal());
            }
        }
    } else if (extension == ".obj") {
        // its material libraries name the textures
        std::string line;
        while (std::getline(stream, line)) {
            std::istringstream words(line);
            std::string keyword;
            std::string library;
            if (!(words >> keyword) || keyword != "mtllib" || !(words >> library)) {
                continue;
            }
            const fs::path libraryFile = base / FileUtils::pathFromUtf8(library);
            std::ifstream materials(libraryFile);
            std::string materialLine;
            while (std::getline(materials, materialLine)) {
                std::istringstream materialWords(materialLine);
                std::string word;
                std::string last;
                if (!(materialWords >> keyword)) {
                    continue;
                }
                // the normal and the occlusion maps, see MeshSystem::loadOBJ
                const bool data = keyword == "norm" || keyword == "map_Ka";
                const bool map = data || (!dataOnly && (keyword.rfind("map_", 0) == 0 || keyword == "bump" || keyword == "disp" ||
                    keyword == "decal" || keyword == "refl"));
                // the file comes after the options
                while (map && materialWords >> word) {
                    last = word;
                }
                if (!last.empty()) {
                    images.push_back((libraryFile.parent_path() / FileUtils::pathFromUtf8(last)).lexically_normal());
                }
            }
        }
    }
    return images;
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "TerrainEditWindow.h"

#include "Backend.h"
#include "Catalog.h"
#include "Out.h"
#include "Stream.h"
#include "Theme.h"
#include "command/CommandHandle.h"
#include "command/type/CreateEntityCmd.h"
#include "command/type/DeleteEntityCmd.h"
#include "command/type/GroupCmd.h"
#include "command/type/ImportEntityBundleCmd.h"
#include "command/type/ModelLoadCmd.h"
#include "command/type/PropertyCmd.h"
#include "command/type/TerrainMapPatchCmd.h"
#include "external/IconsFontAwesome6.h"
#include "subsystem/MeshSystem.h"
#include "util/Angle.h"
#include "util/Color.h"
#include "util/FileDialogs.h"
#include "util/TextEncoding.h"
#include "util/FileUtils.h"
#include "util/TerrainMapFileWriter.h"
#include "util/TerrainMapUtils.h"
#include "util/TerrainErosion.h"
#include "util/TerrainNoise.h"
#include "util/UIUtils.h"
#include "util/Util.h"
#include "window/Properties.h"
#include "window/ResourcesWindow.h"
#include "window/Widgets.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace doriax;
using namespace doriax::editor;


bool editor::TerrainEditWindow::loadTerrainTextureDataFromPath(Project* project, const std::string& path, TextureData& data){
    if (path.empty()){
        return false;
    }

    fs::path texturePath = project ? project->resolveAssetPath(path) : fs::path(path);

    // A background write for this map may still be in flight; the disk read below
    // must observe it.
    TerrainMapFileWriter::get().flushPath(texturePath.string());

    if (!data.loadTextureFromFile(texturePath.string().c_str())){
        return false;
    }

    data.setDataOwned(true);
    return data.getData() && data.getWidth() > 0 && data.getHeight() > 0 && data.getChannels() > 0;
}

void editor::TerrainEditWindow::showTooltip(const char* text, ImGuiHoveredFlags flags){
    if (ImGui::IsItemHovered(flags)){
        ImGui::SetTooltip("%s", text);
    }
}

// Brush and command buttons carry only an icon, so they get a step above the frame height to stay readable.
static ImVec2 commandButtonSize(){
    const float size = ImGui::GetFrameHeight() * 1.5f;
    return ImVec2(size, size);
}

bool editor::TerrainEditWindow::iconButton(const char* icon, const char* id, const char* tooltip, bool selected, const ImVec2& size){
    std::string label = "##" + std::string(id);

    if (selected){
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive));
    }

    bool clicked = Widgets::iconButton(label.c_str(), icon, size);

    if (selected){
        ImGui::PopStyleColor(3);
    }

    showTooltip(tooltip, ImGuiHoveredFlags_AllowWhenDisabled);
    return clicked;
}

// Map file stem. The layer index is left out on purpose: removing a layer shifts the ones above
// it, and a stem keyed on the index would un-own their files.
static std::string makeMapSuffix(const TerrainMapRef& ref){
    if (ref.target == TerrainMapTarget::HeightMap){
        return "height";
    }
    if (ref.target == TerrainMapTarget::MaterialMap){
        return "material";
    }
    return ref.target == TerrainMapTarget::BlendMap ? "blend" : "density";
}

std::string editor::TerrainEditWindow::makeEditableTextureId(uint32_t sceneId, Entity entity, const TerrainMapRef& ref){
    return "__terrain_edit_" + std::to_string(sceneId) + "_" + std::to_string(entity) + "_" + makeMapSuffix(ref) + "_" + std::to_string(editTextureCounter++);
}

std::string editor::TerrainEditWindow::makeEditableTexturePath(Project* project, uint32_t sceneId, Entity entity, const TerrainMapRef& ref){
    fs::path baseDir = project ? project->getTerrainMapsPath() : fs::path(Project::defaultTerrainMapsDir);

    const std::string suffix = makeMapSuffix(ref);
    for (int attempt = 0; attempt < 10000; attempt++){
        const uint64_t serial = editTextureCounter++;
        fs::path candidatePath = baseDir / ("terrain_edit_" + std::to_string(sceneId) + "_" + std::to_string(entity) + "_" + suffix + "_" + std::to_string(serial) + ".png");
        if (!project || project->getProjectPath().empty()){
            return candidatePath.generic_string();
        }

        std::error_code ec;
        if (!fs::exists(candidatePath, ec)){
            std::error_code ec2;
            fs::path relPath = fs::relative(candidatePath, project->getAssetsPath(), ec2);
            return (!ec2 && !relPath.empty()) ? relPath.generic_string() : candidatePath.generic_string();
        }
    }

    fs::path fallbackPath = baseDir / ("terrain_edit_" + std::to_string(sceneId) + "_" + std::to_string(entity) + "_" + suffix + ".png");
    if (project && !project->getProjectPath().empty()){
        std::error_code ec;
        fs::path relPath = fs::relative(fallbackPath, project->getAssetsPath(), ec);
        if (!ec && !relPath.empty()) return relPath.generic_string();
    }
    return fallbackPath.generic_string();
}

// a map the editor made, in any folder
static bool isEditableTexturePath(const std::string& path){
    if (path.empty()){
        return false;
    }

    return fs::path(path).filename().string().rfind("terrain_edit_", 0) == 0;
}

bool editor::TerrainEditWindow::isOwnedEditableTexturePath(const std::string& path, uint32_t sceneId, Entity entity, const TerrainMapRef& ref){
    if (!isEditableTexturePath(path)){
        return false;
    }

    fs::path texturePath(path);
    const std::string suffix = makeMapSuffix(ref);
    const std::string expectedStem = "terrain_edit_" + std::to_string(sceneId) + "_" + std::to_string(entity) + "_" + suffix;
    const std::string stem = texturePath.stem().string();
    return stem == expectedStem || stem.rfind(expectedStem + "_", 0) == 0;
}

int editor::TerrainEditWindow::expectedChannels(TerrainMapTarget target){
    // The material map is RGBA too: the three ids ride in RGB, alpha keeps the PNG opaque
    return isScalarTarget(target) ? 1 : 4;
}

ColorFormat editor::TerrainEditWindow::expectedFormat(TerrainMapTarget target){
    // Heightmaps use 16-bit single channel (RED16) so large maxHeight values don't quantize into
    // visible terraces; blend maps stay 8-bit RGBA and density maps 8-bit single channel.
    if (target == TerrainMapTarget::HeightMap){
        return ColorFormat::RED16;
    }
    return target == TerrainMapTarget::DensityMap ? ColorFormat::RED : ColorFormat::RGBA;
}

// bytes occupied by one texel for a terrain map target
int editor::TerrainEditWindow::expectedBytesPerTexel(TerrainMapTarget target){
    return expectedChannels(target) * TextureData::getBytesPerChannel(expectedFormat(target));
}

// Decode a normalized [0,1] height from a raw pixel buffer, honoring 8- or 16-bit storage.
// 16-bit samples are stored little-endian in memory (native unsigned short).
float editor::TerrainEditWindow::decodeHeightTexel(const unsigned char* pixels, size_t texelIndex, int channels, int bytesPerChannel){
    const size_t byteIndex = texelIndex * static_cast<size_t>(channels) * static_cast<size_t>(bytesPerChannel);
    if (bytesPerChannel >= 2){
        const unsigned int value = static_cast<unsigned int>(pixels[byteIndex]) |
                                   (static_cast<unsigned int>(pixels[byteIndex + 1]) << 8);
        return static_cast<float>(value) / 65535.0f;
    }
    return pixels[byteIndex] / 255.0f;
}

// Encode a normalized [0,1] height into a raw pixel buffer (single channel), 8- or 16-bit.
void editor::TerrainEditWindow::encodeHeightTexel(unsigned char* pixels, size_t texelIndex, int bytesPerChannel, float value){
    const float clamped = std::max(0.0f, std::min(1.0f, value));
    if (bytesPerChannel >= 2){
        const unsigned int quantized = static_cast<unsigned int>(std::lround(clamped * 65535.0f));
        const size_t byteIndex = texelIndex * 2;
        pixels[byteIndex] = static_cast<unsigned char>(quantized & 0xFF);
        pixels[byteIndex + 1] = static_cast<unsigned char>((quantized >> 8) & 0xFF);
    }else{
        pixels[texelIndex] = static_cast<unsigned char>(std::lround(clamped * 255.0f));
    }
}

unsigned char editor::TerrainEditWindow::clampByte(float value){
    return static_cast<unsigned char>(std::max(0.0f, std::min(255.0f, value)));
}

bool editor::TerrainEditWindow::setFileBackedTextureData(Project* project, Texture& texture, const std::string& relativePath, int width, int height, ColorFormat format, int channels, const std::vector<unsigned char>& pixels){
    const int bytesPerChannel = TextureData::getBytesPerChannel(format);
    const size_t expectedSize = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels) * static_cast<size_t>(bytesPerChannel);
    if (width <= 0 || height <= 0 || channels <= 0 || pixels.size() < expectedSize){
        return false;
    }

    if (!TerrainMapUtils::writeFile(project, relativePath, width, height, channels, bytesPerChannel, pixels)){
        return false;
    }

    // Set the path first so destroy() clears any prior pool entry for this texture, and paths[0]
    // is updated so the scene serializer references the file on save.
    texture.setPath(relativePath);
    texture.setReleaseDataAfterLoad(false);

    // Pre-populate TextureDataPool with an in-memory copy of the pixels we just wrote. This bypasses
    // async file loading (which would otherwise return Loading and force the caller to fall back to
    // an in-memory-only texture, dropping the file path and breaking persistence on the first edit).
    unsigned char* raw = static_cast<unsigned char*>(std::malloc(expectedSize));
    if (!raw){
        return false;
    }
    std::memcpy(raw, pixels.data(), expectedSize);

    TextureData seed(width, height, static_cast<unsigned int>(expectedSize), format, channels, raw);
    seed.setDataOwned(false);

    std::array<TextureData, 6> arr;
    arr[0] = seed;
    auto poolEntry = TextureDataPool::get(relativePath, arr);

    bool seedAccepted = poolEntry && poolEntry->at(0).getData() == raw;
    if (!seedAccepted){
        // An existing pool entry was reused (use_count > 1 prevented eviction). Free our buffer
        // to avoid a leak; the existing entry will own its own pixels.
        std::free(raw);
    }

    TextureLoadResult result = texture.load();
    if (result.state != ResourceLoadState::Finished || !result.data || !texture.getData().getData()){
        return false;
    }

    TextureData& data = texture.getData();
    if (data.getChannels() != channels || data.getColorFormat() != format){
        return false;
    }

    if (seedAccepted){
        data.setDataOwned(true);
    }
    return true;
}

editor::TerrainMapInfo editor::TerrainEditWindow::getTerrainMapInfo(Texture& texture){
    TerrainMapInfo info;
    info.present = !texture.empty();
    if (!info.present){
        return info;
    }

    if (TerrainMapUtils::hasLoadedData(texture)){
        TextureData& data = texture.getData();
        info.width = data.getWidth();
        info.height = data.getHeight();
    }else{
        info.width = static_cast<int>(texture.getWidth());
        info.height = static_cast<int>(texture.getHeight());
    }
    info.sizeKnown = info.width > 0 && info.height > 0;

    return info;
}

std::vector<unsigned char> editor::TerrainEditWindow::copyTexturePixels(TextureData& data){
    std::vector<unsigned char> pixels;
    if (!data.getData() || data.getSize() == 0){
        return pixels;
    }

    pixels.resize(data.getSize());
    std::memcpy(pixels.data(), data.getData(), data.getSize());
    return pixels;
}

std::vector<unsigned char> editor::TerrainEditWindow::convertTexturePixels(TextureData& data, TerrainMapTarget target){
    const int width = data.getWidth();
    const int height = data.getHeight();
    const int srcChannels = data.getChannels();
    const int srcBytesPerChannel = TextureData::getBytesPerChannel(data.getColorFormat());
    const int dstChannels = expectedChannels(target);
    const int dstBytesPerChannel = expectedBytesPerTexel(target) / dstChannels;
    std::vector<unsigned char> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(dstChannels) * static_cast<size_t>(dstBytesPerChannel), 0);

    if (!data.getData() || width <= 0 || height <= 0 || srcChannels <= 0){
        return pixels;
    }

    unsigned char* src = static_cast<unsigned char*>(data.getData());
    for (int y = 0; y < height; y++){
        for (int x = 0; x < width; x++){
            const size_t texelIndex = static_cast<size_t>(y) * width + x;
            if (isScalarTarget(target)){
                // Decode the source value (8- or 16-bit, R channel) and re-encode at the
                // destination precision. This upcasts legacy 8-bit heightmaps to 16-bit.
                const float normalized = decodeHeightTexel(src, texelIndex, srcChannels, srcBytesPerChannel);
                encodeHeightTexel(pixels.data(), texelIndex, dstBytesPerChannel, normalized);
            }else{
                const size_t srcIndex = texelIndex * srcChannels * srcBytesPerChannel;
                const size_t dstIndex = texelIndex * dstChannels;
                auto srcComponent = [&](int channel){
                    return src[srcIndex + std::min(channel, srcChannels - 1) * srcBytesPerChannel];
                };
                pixels[dstIndex + 0] = srcComponent(0);
                pixels[dstIndex + 1] = srcComponent(1);
                pixels[dstIndex + 2] = srcComponent(2);
                pixels[dstIndex + 3] = srcChannels >= 4 ? src[srcIndex + 3 * srcBytesPerChannel] : 255;
            }
        }
    }
    return pixels;
}

void editor::TerrainEditWindow::setOwnedTextureData(Texture& texture, const std::string& id, int width, int height, ColorFormat format, int channels, const std::vector<unsigned char>& pixels){
    const size_t size = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels) * static_cast<size_t>(TextureData::getBytesPerChannel(format));
    unsigned char* raw = static_cast<unsigned char*>(std::malloc(size));
    if (!raw){
        return;
    }
    if (!pixels.empty()){
        std::memcpy(raw, pixels.data(), size);
    }else{
        std::memset(raw, 0, size);
    }

    TextureData data(width, height, static_cast<unsigned int>(size), format, channels, raw);
    data.setDataOwned(false);
    texture.setData(id, data);
    texture.getData().setDataOwned(true);
}

TerrainMapSnapshot editor::TerrainEditWindow::captureSnapshot(Project* project, Texture& texture, bool forcePixels){
    TerrainMapSnapshot snapshot;
    snapshot.minFilter = texture.getMinFilter();
    snapshot.magFilter = texture.getMagFilter();
    snapshot.wrapU = texture.getWrapU();
    snapshot.wrapV = texture.getWrapV();

    if (texture.empty() || texture.isFramebuffer()){
        return snapshot;
    }

    snapshot.empty = false;
    snapshot.path = texture.getPath(0);
    snapshot.id = texture.getId();

    if (!forcePixels && !snapshot.path.empty()){
        return snapshot;
    }

    if (TerrainMapUtils::hasLoadedData(texture)){
        TextureData& data = texture.getData();
        snapshot.width = data.getWidth();
        snapshot.height = data.getHeight();
        snapshot.channels = data.getChannels();
        snapshot.colorFormat = data.getColorFormat();
        snapshot.pixels = copyTexturePixels(data);
    }else if (!snapshot.path.empty()){
        TextureData fileData;
        if (loadTerrainTextureDataFromPath(project, snapshot.path, fileData)){
            snapshot.width = fileData.getWidth();
            snapshot.height = fileData.getHeight();
            snapshot.channels = fileData.getChannels();
            snapshot.colorFormat = fileData.getColorFormat();
            snapshot.pixels = copyTexturePixels(fileData);
        }
    }

    return snapshot;
}

bool editor::TerrainEditWindow::snapshotsEqual(const TerrainMapSnapshot& a, const TerrainMapSnapshot& b){
    return a.empty == b.empty &&
           a.path == b.path &&
           a.id == b.id &&
           a.minFilter == b.minFilter &&
           a.magFilter == b.magFilter &&
           a.wrapU == b.wrapU &&
           a.wrapV == b.wrapV &&
           a.colorFormat == b.colorFormat &&
           a.width == b.width &&
           a.height == b.height &&
           a.channels == b.channels &&
           a.pixels == b.pixels;
}

void editor::TerrainEditWindow::applySnapshotToTexture(Project* project, Texture& texture, const TerrainMapSnapshot& snapshot){
    if (snapshot.empty){
        texture.destroy();
        texture = Texture();
        return;
    }

    if (!snapshot.pixels.empty() && snapshot.width > 0 && snapshot.height > 0 && snapshot.channels > 0){
        bool restoredFromFile = false;
        if (!snapshot.path.empty()){
            restoredFromFile = setFileBackedTextureData(project, texture, snapshot.path, snapshot.width, snapshot.height, snapshot.colorFormat, snapshot.channels, snapshot.pixels);
        }
        if (!restoredFromFile){
            std::string id = snapshot.id.empty() ? ("__terrain_edit_snapshot_" + std::to_string(editTextureCounter++)) : snapshot.id;
            setOwnedTextureData(texture, id, snapshot.width, snapshot.height, snapshot.colorFormat, snapshot.channels, snapshot.pixels);
        }
    }else if (!snapshot.path.empty()){
        texture.setPath(snapshot.path);
    }else if (!snapshot.id.empty()){
        texture.destroy();
        texture.setId(snapshot.id);
    }else{
        texture.destroy();
        texture = Texture();
    }

    texture.setMinFilter(snapshot.minFilter);
    texture.setMagFilter(snapshot.magFilter);
    texture.setWrapU(snapshot.wrapU);
    texture.setWrapV(snapshot.wrapV);
    texture.setReleaseDataAfterLoad(false);
}

// Extracts terrain-editor map filenames ("terrain_edit_<stem>.png") from a text blob.
// A plain token scan is component-agnostic: it finds the reference no matter which
// component or property holds the path, and never breaks when the YAML schema evolves.
static void collectTerrainMapTokens(const std::string& content, std::unordered_set<std::string>& out){
    static const std::string prefix = "terrain_edit_";
    size_t pos = content.find(prefix);
    while (pos != std::string::npos){
        size_t end = pos + prefix.size();
        while (end < content.size() && (std::isalnum(static_cast<unsigned char>(content[end])) || content[end] == '_')){
            end++;
        }
        if (content.compare(end, 4, ".png") == 0){
            out.insert(content.substr(pos, end + 4 - pos));
        }
        pos = content.find(prefix, end);
    }
}

// Scans every project file that can reference textures — scenes, entity bundles
// (.bundle via Util::isBundleFile) and materials — and collects the terrain map
// filenames they mention. Returns false when any file could not be read; the caller
// must then not delete anything, since an unreadable file may hold the only
// reference to a map.
static bool collectTerrainMapDiskReferences(const fs::path& projectPath, std::unordered_set<std::string>& out){
    if (projectPath.empty()){
        return false;
    }

    std::error_code ec;
    fs::recursive_directory_iterator it(projectPath, fs::directory_options::skip_permission_denied, ec);
    if (ec){
        return false;
    }

    const fs::recursive_directory_iterator endIt;
    while (it != endIt){
        const fs::directory_entry& entry = *it;

        // Names as UTF-8, which never fails: a file left out could lose a map it uses
        if (entry.is_directory(ec)){
            // Dot-directories hold caches and VCS data (.doriax export copies, .git);
            // nothing in them defines a live reference.
            if (FileUtils::pathToUtf8(entry.path().filename()).rfind(".", 0) == 0){
                it.disable_recursion_pending();
            }
        }else if (entry.is_regular_file(ec)){
            const std::string extension = FileUtils::pathToUtf8(entry.path().extension());
            if (Util::isSceneFile(extension) || Util::isMaterialFile(extension) || Util::isBundleFile(extension)){
                std::ifstream file(entry.path(), std::ios::binary);
                if (!file){
                    return false;
                }
                std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                if (file.bad()){
                    return false;
                }
                collectTerrainMapTokens(content, out);
            }
        }

        it.increment(ec);
        if (ec){
            return false;
        }
    }

    return true;
}

bool editor::TerrainEditWindow::cleanUnusedTerrainMaps(Project* project){
    if (!project || project->getProjectPath().empty()){
        return true;
    }

    // Settle pending background writes first, so a late write can't resurrect a
    // file this scan is about to delete. This runs on every scene save, so a
    // failure here means the save is incomplete — say so, loudly.
    const bool flushOk = TerrainMapFileWriter::get().flushAll();
    if (!flushOk){
        Out::error("Scene saved, but %zu terrain map(s) could not be written to disk; the scene stays marked as unsaved — save again after checking free disk space and permissions.",
                   TerrainMapFileWriter::get().failedCount());
    }

    // Pass 1 — live references: loaded scenes are inspected through their in-memory
    // components, so maps repointed by still-unsaved edits stay protected. Closed
    // scenes keep a null Scene* (deleteSceneProject) and are covered by pass 2.
    std::unordered_set<std::string> activeFiles;
    for (SceneProject& sceneProject : project->getScenes()){
        if (!sceneProject.scene){
            continue;
        }

        for (int i = 0; i < sceneProject.entities.size(); i++){
            Entity entity = sceneProject.entities[i];
            TerrainComponent* terrain = sceneProject.scene->findComponent<TerrainComponent>(entity);
            if (terrain){
                if (!terrain->heightMap.getPath(0).empty() && isEditableTexturePath(terrain->heightMap.getPath(0))){
                    activeFiles.insert(fs::path(terrain->heightMap.getPath(0)).filename().string());
                }
                for (const Texture& blendMap : terrain->blendMaps){
                    if (!blendMap.getPath(0).empty() && isEditableTexturePath(blendMap.getPath(0))){
                        activeFiles.insert(fs::path(blendMap.getPath(0)).filename().string());
                    }
                }
                const std::string& materialPath = terrain->materialMap.getPath(0);
                if (!materialPath.empty() && isEditableTexturePath(materialPath)){
                    activeFiles.insert(fs::path(materialPath).filename().string());
                }
                for (const TerrainFoliageLayer& layer : terrain->foliageLayers){
                    const std::string& densityPath = layer.densityMap.getPath(0);
                    if (!densityPath.empty() && isEditableTexturePath(densityPath)){
                        activeFiles.insert(fs::path(densityPath).filename().string());
                    }
                }
            }
        }
    }

    fs::path absoluteBaseDir = project->getTerrainMapsPath();

    std::error_code ec;
    if (!fs::exists(absoluteBaseDir, ec) || !fs::is_directory(absoluteBaseDir, ec)){
        return flushOk;
    }

    // Candidate orphans: editable maps on disk that no loaded scene references.
    std::vector<fs::path> candidates;
    for (const auto& entry : fs::directory_iterator(absoluteBaseDir, ec)){
        if (entry.is_regular_file(ec) && FileUtils::isNarrowPath(entry.path())){
            const std::string filename = entry.path().filename().string();
            if (filename.rfind("terrain_edit_", 0) == 0 && activeFiles.find(filename) == activeFiles.end()){
                candidates.push_back(entry.path());
            }
        }
    }
    if (candidates.empty()){
        return flushOk;
    }

    // Pass 2 — on-disk references: closed scenes (and bundles/materials) can still
    // reference candidate maps, so scan the project files before deleting. When the
    // scan cannot complete, delete nothing: a false "unused" verdict permanently
    // loses painted terrain, while a kept orphan only wastes a little disk.
    if (!collectTerrainMapDiskReferences(project->getProjectPath(), activeFiles)){
        return flushOk;
    }

    for (const fs::path& candidate : candidates){
        if (activeFiles.find(candidate.filename().string()) == activeFiles.end()){
            fs::remove(candidate, ec);
            Out::info("Garbage collected old terrain map: %s", candidate.filename().string().c_str());
        }
    }

    return flushOk;
}

// Builds the initial pixel buffer for a freshly created terrain map, honoring the target's
// bit depth. Heightmaps optionally start at the middle (0.5) so they can be raised or lowered.
std::vector<unsigned char> editor::TerrainEditWindow::makeInitialMapPixels(TerrainMapTarget target, int width, int height){
    const int channels = expectedChannels(target);
    const int bytesPerTexel = expectedBytesPerTexel(target);
    const size_t texelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<unsigned char> pixels(texelCount * static_cast<size_t>(bytesPerTexel), 0);

    if (target == TerrainMapTarget::HeightMap && heightMapStartAtMiddle){
        const int bytesPerChannel = bytesPerTexel / channels;
        for (size_t i = 0; i < texelCount; i++){
            encodeHeightTexel(pixels.data(), i, bytesPerChannel, 0.5f);
        }
    }else if (target == TerrainMapTarget::BlendMap || target == TerrainMapTarget::MaterialMap){
        // Opaque alpha, no painted channels yet: material ids start at 0 for every slot.
        // A density map starts empty and keeps the zeros.
        for (size_t i = 3; i < pixels.size(); i += 4){
            pixels[i] = 255;
        }
    }
    return pixels;
}

// Blend maps past the first only exist once a layer on them is painted
static void ensureMapSlot(TerrainComponent& terrain, const TerrainMapRef& ref){
    if (ref.target == TerrainMapTarget::BlendMap && ref.layer >= static_cast<int>(terrain.blendMaps.size()) &&
        ref.layer < MAX_TERRAIN_BLENDMAPS){
        terrain.blendMaps.resize(ref.layer + 1);
    }
}

bool editor::TerrainEditWindow::ensureEditableMap(Project* project, SceneProject* sceneProject, Entity entity, const TerrainMapRef& ref, int resolution){
    TerrainComponent& terrain = sceneProject->scene->getComponent<TerrainComponent>(entity);
    ensureMapSlot(terrain, ref);
    Texture* texturePtr = TerrainMapUtils::findTexture(terrain, ref);
    if (!texturePtr){
        return false;
    }

    Texture& texture = *texturePtr;
    const TerrainMapTarget target = ref.target;
    const int channels = expectedChannels(target);
    const ColorFormat format = expectedFormat(target);

    if (texture.empty()){
        const int safeResolution = std::max(2, resolution);
        std::vector<unsigned char> pixels = makeInitialMapPixels(target, safeResolution, safeResolution);
        const std::string path = makeEditableTexturePath(project, sceneProject->id, entity, ref);
        if (!setFileBackedTextureData(project, texture, path, safeResolution, safeResolution, format, channels, pixels)){
            setOwnedTextureData(texture, makeEditableTextureId(sceneProject->id, entity, ref), safeResolution, safeResolution, format, channels, pixels);
        }
        return true;
    }

    const std::string path = texture.getPath(0);
    TextureData fileData;
    TextureData* data = nullptr;
    bool loadedFromFile = false;

    if (TerrainMapUtils::hasLoadedData(texture)){
        data = &texture.getData();
    }else if (!path.empty() && loadTerrainTextureDataFromPath(project, path, fileData)){
        data = &fileData;
        loadedFromFile = true;
    }else{
        return false;
    }

    // A map the scene already points at is edited where it lives. Copying it to a new
    // terrain_edit_* file only to paint made every stroke fork the scene's texture.
    const bool needsEditableFile = path.empty();
    const bool shouldConvert = loadedFromFile || needsEditableFile || data->getChannels() != channels || data->getColorFormat() != format;
    if (shouldConvert){
        std::vector<unsigned char> pixels = convertTexturePixels(*data, target);
        const std::string editablePath = needsEditableFile ? makeEditableTexturePath(project, sceneProject->id, entity, ref) : path;
        if (!setFileBackedTextureData(project, texture, editablePath, data->getWidth(), data->getHeight(), format, channels, pixels)){
            setOwnedTextureData(texture, makeEditableTextureId(sceneProject->id, entity, ref), data->getWidth(), data->getHeight(), format, channels, pixels);
        }
    }else{
        texture.getData().setDataOwned(true);
    }

    return true;
}

// Texel coordinate of a terrain-local position, centres at (i + 0.5) / size like the terrain shader and MeshSystem
static float terrainTexel(float local, float terrainSize, int size){
    return ((local + terrainSize * 0.5f) / terrainSize) * static_cast<float>(size) - 0.5f;
}

// Bilinearly sample a normalized [0,1] height at a float texel coordinate.
float editor::TerrainEditWindow::bilinearHeightSample(const unsigned char* pixels, int width, int height, int channels, int bytesPerChannel, float texelX, float texelY){
    if (!pixels || width <= 0 || height <= 0 || channels <= 0){
        return 0.0f;
    }
    texelX = std::clamp(texelX, 0.0f, static_cast<float>(width - 1));
    texelY = std::clamp(texelY, 0.0f, static_cast<float>(height - 1));
    const int lowerX = std::clamp(static_cast<int>(std::floor(texelX)), 0, width - 1);
    const int lowerY = std::clamp(static_cast<int>(std::floor(texelY)), 0, height - 1);
    const int upperX = std::min(lowerX + 1, width - 1);
    const int upperY = std::min(lowerY + 1, height - 1);
    const float blendX = texelX - static_cast<float>(lowerX);
    const float blendY = texelY - static_cast<float>(lowerY);

    auto sample = [&](int x, int y){
        return decodeHeightTexel(pixels, static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x), channels, bytesPerChannel);
    };

    const float lower = sample(lowerX, lowerY) + (sample(upperX, lowerY) - sample(lowerX, lowerY)) * blendX;
    const float upper = sample(lowerX, upperY) + (sample(upperX, upperY) - sample(lowerX, upperY)) * blendX;
    return lower + (upper - lower) * blendY;
}


void editor::TerrainEditWindow::writeHeight(TextureData& data, int x, int y, float value){
    unsigned char* pixels = static_cast<unsigned char*>(data.getData());
    if (!pixels){
        return;
    }
    const int channels = data.getChannels();
    const int bytesPerChannel = TextureData::getBytesPerChannel(data.getColorFormat());
    const size_t texelIndex = static_cast<size_t>(y) * data.getWidth() + x;

    if (bytesPerChannel >= 2){
        // 16-bit single-channel heightmap.
        encodeHeightTexel(pixels, texelIndex, bytesPerChannel, value);
        return;
    }

    // Legacy 8-bit path (also covers replicated grayscale into RGB if a height map
    // ever ends up multi-channel).
    const size_t index = texelIndex * channels;
    unsigned char byteValue = clampByte(value * 255.0f);
    pixels[index] = byteValue;
    if (channels >= 3){
        pixels[index + 1] = byteValue;
        pixels[index + 2] = byteValue;
    }
    if (channels >= 4){
        pixels[index + 3] = 255;
    }
}

bool editor::TerrainEditWindow::raycastTerrainStrokeSurface(const Ray& localRay, TerrainComponent& terrain, const ActiveStroke* activeStroke, Vector3& localPoint, float& localHeight) const{
    const bool useHeightReference = activeStroke &&
                                    activeStroke->active &&
                                    activeStroke->ref.target == TerrainMapTarget::HeightMap &&
                                    activeStroke->heightReferenceValid &&
                                    !activeStroke->heightReferencePixels.empty();
    if (!useHeightReference){
        return false;
    }

    const unsigned char* currentPixels = nullptr;
    int currentWidth = 0;
    int currentHeight = 0;
    int currentChannels = 0;
    int currentBytesPerChannel = 1;

    if (!terrain.heightMap.empty() && TerrainMapUtils::hasLoadedData(terrain.heightMap)){
        TextureData& heightData = terrain.heightMap.getData();
        currentPixels = static_cast<const unsigned char*>(heightData.getData());
        currentWidth = heightData.getWidth();
        currentHeight = heightData.getHeight();
        currentChannels = heightData.getChannels();
        currentBytesPerChannel = TextureData::getBytesPerChannel(heightData.getColorFormat());
    }

    auto sampleHeightPixels = [](const unsigned char* pixels, int width, int height, int channels, int bytesPerChannel, float terrainSize, float maxHeight, float localX, float localZ, float& sampledHeight){
        if (terrainSize <= std::numeric_limits<float>::epsilon()){
            return false;
        }

        const float halfSize = terrainSize * 0.5f;
        if (localX < -halfSize || localX > halfSize || localZ < -halfSize || localZ > halfSize){
            return false;
        }

        sampledHeight = bilinearHeightSample(pixels, width, height, channels, bytesPerChannel,
                                             terrainTexel(localX, terrainSize, width), terrainTexel(localZ, terrainSize, height)) * maxHeight;
        return true;
    };

    auto sampleCurrentHeight = [&](float localX, float localZ, float& sampledHeight){
        return sampleHeightPixels(currentPixels, currentWidth, currentHeight, currentChannels, currentBytesPerChannel, terrain.terrainSize, terrain.maxHeight, localX, localZ, sampledHeight);
    };

    auto sampleRaycastHeight = [&](float localX, float localZ, float& sampledHeight){
        return sampleHeightPixels(activeStroke->heightReferencePixels.data(),
                                  activeStroke->heightReferenceWidth,
                                  activeStroke->heightReferenceHeight,
                                  activeStroke->heightReferenceChannels,
                                  activeStroke->heightReferenceBytesPerChannel,
                                  activeStroke->heightReferenceTerrainSize,
                                  activeStroke->heightReferenceMaxHeight,
                                  localX,
                                  localZ,
                                  sampledHeight);
    };

    const float halfSize = terrain.terrainSize * 0.5f;
    const float surfaceMinHeight = std::min(0.0f, activeStroke->heightReferenceMaxHeight);
    const float surfaceMaxHeight = std::max(0.0f, activeStroke->heightReferenceMaxHeight);
    const Vector3 rayOrigin = localRay.getOrigin();
    const Vector3 rayDirection = localRay.getDirection();

    float rayEntry = 0.0f;
    float rayExit = 1.0f;
    auto clipAxis = [&](float axisOrigin, float axisDirection, float minValue, float maxValue){
        if (std::abs(axisDirection) <= std::numeric_limits<float>::epsilon()){
            return axisOrigin >= minValue && axisOrigin <= maxValue;
        }

        float nearParameter = (minValue - axisOrigin) / axisDirection;
        float farParameter = (maxValue - axisOrigin) / axisDirection;
        if (nearParameter > farParameter){
            std::swap(nearParameter, farParameter);
        }
        rayEntry = std::max(rayEntry, nearParameter);
        rayExit = std::min(rayExit, farParameter);
        return rayEntry <= rayExit;
    };

    if (!clipAxis(rayOrigin.x, rayDirection.x, -halfSize, halfSize) ||
        !clipAxis(rayOrigin.y, rayDirection.y, surfaceMinHeight, surfaceMaxHeight) ||
        !clipAxis(rayOrigin.z, rayDirection.z, -halfSize, halfSize)){
        return false;
    }

    auto signedDistanceToSurface = [&](float rayParameter, float& signedDistance, Vector3& point){
        point = localRay.getPoint(rayParameter);
        float sampledHeight = 0.0f;
        if (!sampleRaycastHeight(point.x, point.z, sampledHeight)){
            return false;
        }
        signedDistance = point.y - sampledHeight;
        return true;
    };

    const int raycastSteps = 160;
    const float surfaceEpsilon = std::max(0.001f, std::abs(surfaceMaxHeight - surfaceMinHeight) * 0.0005f);
    float previousParameter = rayEntry;
    float previousDistance = 0.0f;
    Vector3 previousPoint;
    if (!signedDistanceToSurface(previousParameter, previousDistance, previousPoint)){
        return false;
    }

    float closestDistance = previousDistance;
    Vector3 closestPoint = previousPoint;
    if (std::abs(previousDistance) <= surfaceEpsilon){
        closestDistance = 0.0f;
    }

    for (int sampleIndex = 1; sampleIndex <= raycastSteps; sampleIndex++){
        const float rayParameter = rayEntry + (rayExit - rayEntry) * (static_cast<float>(sampleIndex) / static_cast<float>(raycastSteps));
        float currentDistance = 0.0f;
        Vector3 currentPoint;
        if (!signedDistanceToSurface(rayParameter, currentDistance, currentPoint)){
            continue;
        }

        if (std::abs(currentDistance) < std::abs(closestDistance)){
            closestDistance = currentDistance;
            closestPoint = currentPoint;
        }

        const bool crossedSurface = (previousDistance <= 0.0f && currentDistance >= 0.0f) ||
                                    (previousDistance >= 0.0f && currentDistance <= 0.0f);
        if (crossedSurface){
            float lowerParameter = previousParameter;
            float upperParameter = rayParameter;
            float lowerDistance = previousDistance;
            for (int refineIndex = 0; refineIndex < 12; refineIndex++){
                const float midParameter = (lowerParameter + upperParameter) * 0.5f;
                float midDistance = 0.0f;
                Vector3 midPoint;
                if (!signedDistanceToSurface(midParameter, midDistance, midPoint)){
                    break;
                }
                const bool sameSide = (lowerDistance <= 0.0f && midDistance <= 0.0f) ||
                                      (lowerDistance >= 0.0f && midDistance >= 0.0f);
                if (sameSide){
                    lowerParameter = midParameter;
                    lowerDistance = midDistance;
                }else{
                    upperParameter = midParameter;
                }
            }
            closestPoint = localRay.getPoint((lowerParameter + upperParameter) * 0.5f);
            closestDistance = 0.0f;
            break;
        }

        previousParameter = rayParameter;
        previousDistance = currentDistance;
    }

    if (std::abs(closestDistance) > surfaceEpsilon * 4.0f){
        return false;
    }

    if (!sampleCurrentHeight(closestPoint.x, closestPoint.z, localHeight)){
        return false;
    }

    localPoint = Vector3(closestPoint.x, localHeight, closestPoint.z);
    return true;
}

void editor::TerrainEditWindow::captureStrokeHeightReference(TerrainComponent& terrain){
    stroke.heightReferenceValid = false;
    stroke.heightReferencePixels.clear();
    stroke.heightReferenceTerrainSize = terrain.terrainSize;
    stroke.heightReferenceMaxHeight = terrain.maxHeight;
    stroke.heightReferenceWidth = 0;
    stroke.heightReferenceHeight = 0;
    stroke.heightReferenceChannels = 0;
    stroke.heightReferenceBytesPerChannel = 1;

    if (terrain.heightMap.empty() || !TerrainMapUtils::hasLoadedData(terrain.heightMap)){
        return;
    }

    TextureData& heightData = terrain.heightMap.getData();
    if (!heightData.getData() || heightData.getWidth() <= 0 || heightData.getHeight() <= 0 || heightData.getChannels() <= 0){
        return;
    }

    stroke.heightReferencePixels = copyTexturePixels(heightData);
    if (stroke.heightReferencePixels.empty()){
        return;
    }

    stroke.heightReferenceWidth = heightData.getWidth();
    stroke.heightReferenceHeight = heightData.getHeight();
    stroke.heightReferenceChannels = heightData.getChannels();
    stroke.heightReferenceBytesPerChannel = TextureData::getBytesPerChannel(heightData.getColorFormat());
    stroke.heightReferenceValid = true;
}

class editor::TerrainEditWindow::TerrainTextureEditCmd: public editor::Command{
private:
    TerrainEditWindow* window;
    Project* project;
    uint32_t sceneId;
    Entity entity;
    TerrainMapRef ref;
    TerrainMapSnapshot beforeSnapshot;
    TerrainMapSnapshot afterSnapshot;
    bool wasModified = false;

    void apply(const TerrainMapSnapshot& snapshot, bool restoreModifiedState){
        SceneProject* sceneProject = project->getScene(sceneId);
        if (!sceneProject || !sceneProject->scene->isEntityCreated(entity)){
            return;
        }
        TerrainComponent* terrain = sceneProject->scene->findComponent<TerrainComponent>(entity);
        if (!terrain){
            return;
        }

        Texture* texture = TerrainMapUtils::findTexture(*terrain, ref);
        if (!texture){
            return;
        }
        window->applySnapshotToTexture(project, *texture, snapshot);
        TerrainMapUtils::refresh(sceneProject, entity, ref);

        if (project->isEntityInBundle(sceneId, entity)){
            std::vector<std::string> properties = {TerrainMapUtils::getPropertyName(ref)};
            // The list carries its own length, which is what a newly created map needs
            const std::string container = TerrainMapUtils::getContainerPropertyName(ref);
            if (!container.empty()){
                properties.push_back(container);
            }
            project->bundlePropertyChanged(sceneId, entity, ComponentType::TerrainComponent, properties);
        }

        if (restoreModifiedState){
            sceneProject->isModified = wasModified;
        }else{
            sceneProject->isModified = true;
        }
    }

public:
    TerrainTextureEditCmd(TerrainEditWindow* window, Project* project, uint32_t sceneId, Entity entity, const TerrainMapRef& ref,
                          const TerrainMapSnapshot& beforeSnapshot, const TerrainMapSnapshot& afterSnapshot):
        window(window), project(project), sceneId(sceneId), entity(entity), ref(ref), beforeSnapshot(beforeSnapshot), afterSnapshot(afterSnapshot){}

    bool execute() override{
        SceneProject* sceneProject = project->getScene(sceneId);
        if (!sceneProject){
            return false;
        }
        wasModified = sceneProject->isModified;
        apply(afterSnapshot, false);
        return true;
    }

    void undo() override{
        apply(beforeSnapshot, true);
    }

    bool mergeWith(editor::Command* otherCommand) override{
        return false;
    }
};

editor::TerrainEditWindow::TerrainEditWindow(Project* project){
    this->project = project;
    windowOpen = false;
    focusRequested = false;
    brushActive = false;
    settingsLoaded = false;
    selectedSceneId = NULL_PROJECT_SCENE;
    selectedEntity = NULL_ENTITY;
    brushMode     = TerrainBrushMode::Raise;
    brushShape    = TerrainBrushShape::Circle;
    brushFalloff  = TerrainBrushFalloff::Smooth;
    brushSize     = 4.0f;
    brushStrength = 0.3f;
    brushRotation = 0.0f;
    flattenHeight = 0.5f;
    terraceSteps  = 8;
    noiseSize     = 4.0f;
    brushMaskWidth = 0;
    brushMaskHeight = 0;
    heightMapResolution = 512;
    blendMapResolution  = 512;
    densityMapResolution = 512;
    selectedFoliageLayer = 0;
    selectedTextureLayer = 0;
    normalizeBlendPaint = true;
    heightMapStartAtMiddle = true;
    flattenPickOnStroke = true;
    placeInstanced = true;
    placeSpacing = 2.0f;
    placeMinScale = 1.0f;
    placeMaxScale = 1.0f;
    placeRotationJitter = 1.0f;
    placeAlignToNormal = 0.0f;
    paintUseMask = false;
    paintMinSlope = 0.0f;
    paintMaxSlope = 90.0f;
    paintMinHeight = 0.0f;
    paintMaxHeight = 1.0f;
    placementRandom.seed(std::random_device{}());
}

editor::TerrainEditWindow::~TerrainEditWindow(){
    setOpen(false);
    // Drain pending map writes while the app is still fully alive (the writer's
    // own static destructor runs during late shutdown, where it makes one final
    // synchronous attempt at anything still failing).
    if (!TerrainMapFileWriter::get().flushAll()){
        Out::error("%zu terrain map(s) could not be written to disk; one final attempt will be made at exit, but the sculpt may be lost. Check free disk space and permissions.",
                   TerrainMapFileWriter::get().failedCount());
    }
}

// Instancing draws the host entity's own mesh, so an asset only qualifies when the load
// puts all of its geometry on the root.
static bool isInstanceableHost(Scene* scene, Entity host){
    ModelComponent* model = scene->findComponent<ModelComponent>(host);
    MeshComponent* mesh = scene->findComponent<MeshComponent>(host);
    if (!model || !mesh || mesh->numSubmeshes == 0){
        return false;
    }
    return model->nodesIdMapping.empty() && model->meshNodesMapping.empty() &&
           model->bonesIdMapping.empty() && model->animations.empty() &&
           model->skeleton == NULL_ENTITY;
}

// The brush has to know whether an asset can be instanced before it places the stamp.
static bool executeSync(editor::Command* command){
    const bool wasAsync = Engine::isAsyncLoading();
    Engine::setAsyncLoading(false);
    const bool done = command->execute();
    Engine::setAsyncLoading(wasAsync);
    return done;
}

class editor::TerrainEditWindow::TerrainInstancePlaceCmd: public editor::Command{
private:
    Project* project;
    uint32_t sceneId;
    Entity terrainEntity;
    std::string assetPath;
    InstanceData instance;

    CreateEntityCmd* createHostCmd = nullptr;
    ModelLoadCmd* loadHostCmd = nullptr;
    ModelLoadCmd* mergeHostCmd = nullptr;
    Entity host = NULL_ENTITY;
    size_t insertedIndex = 0;
    bool wasModified = false;

    bool createHost(SceneProject* sceneProject){
        Scene* scene = sceneProject->scene;

        if (!createHostCmd){
            std::string name = fs::path(assetPath).stem().string();
            createHostCmd = new CreateEntityCmd(project, sceneId, name.empty() ? "Objects" : name, EntityCreationType::MODEL, terrainEntity);
            createHostCmd->setQuiet(true);
        }
        if (!createHostCmd->execute()){
            return false;
        }

        host = createHostCmd->getEntity();
        scene->addComponent<InstancedMeshComponent>(host, {});

        if (!loadHostCmd){
            loadHostCmd = new ModelLoadCmd(project, sceneId, host, assetPath);
        }
        bool usable = executeSync(loadHostCmd);

        // A multi-node asset spreads over child entities until it is merged as one static mesh.
        if (usable && !isInstanceableHost(scene, host)){
            if (!mergeHostCmd){
                mergeHostCmd = new ModelLoadCmd(project, sceneId, host, assetPath, true);
            }
            usable = executeSync(mergeHostCmd) && isInstanceableHost(scene, host);
        }

        if (!usable){
            loadHostCmd->undo();
            createHostCmd->undo();
            host = NULL_ENTITY;
            return false;
        }

        return true;
    }

public:
    TerrainInstancePlaceCmd(Project* project, uint32_t sceneId, Entity terrainEntity, const std::string& assetPath, const InstanceData& instance):
        project(project), sceneId(sceneId), terrainEntity(terrainEntity), assetPath(assetPath), instance(instance){}

    ~TerrainInstancePlaceCmd() override{
        delete mergeHostCmd;
        delete loadHostCmd;
        delete createHostCmd;
    }

    bool execute() override{
        SceneProject* sceneProject = project->getScene(sceneId);
        if (!sceneProject){
            return false;
        }
        wasModified = sceneProject->isModified;

        host = findInstanceHost(sceneProject, terrainEntity, assetPath);
        if (host == NULL_ENTITY && !createHost(sceneProject)){
            return false;
        }

        Scene* scene = sceneProject->scene;
        InstancedMeshComponent& instmesh = scene->getComponent<InstancedMeshComponent>(host);
        insertedIndex = instmesh.instances.size();
        instmesh.instances.push_back(instance);
        instmesh.needUpdateInstances = true;

        // Grows with headroom, and the mesh reloads to get the larger buffer
        const size_t needed = instmesh.instances.size();
        if (instmesh.maxInstances < needed){
            instmesh.maxInstances = static_cast<unsigned int>(needed + needed / 4 + 8);
            scene->getComponent<MeshComponent>(host).needReload = true;
        }

        sceneProject->isModified = true;
        return true;
    }

    void undo() override{
        SceneProject* sceneProject = project->getScene(sceneId);
        if (!sceneProject){
            return;
        }
        Scene* scene = sceneProject->scene;

        if (host != NULL_ENTITY && scene->isEntityCreated(host)){
            if (InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(host)){
                if (insertedIndex < instmesh->instances.size()){
                    instmesh->instances.erase(instmesh->instances.begin() + insertedIndex);
                    instmesh->needUpdateInstances = true;
                }
            }
        }

        // Only the stamp that created the host takes it away again.
        if (createHostCmd){
            createHostCmd->undo();
            host = NULL_ENTITY;
        }

        sceneProject->isModified = wasModified;
    }

    bool mergeWith(editor::Command* otherCommand) override{
        return false;
    }

    bool affectsStructure() const override{
        return createHostCmd != nullptr;
    }
};

class editor::TerrainEditWindow::TerrainInstanceEraseCmd: public editor::Command{
private:
    Project* project;
    uint32_t sceneId;
    Entity host;
    std::vector<size_t> indices; //ascending
    std::vector<InstanceData> removed;
    bool wasModified = false;

public:
    TerrainInstanceEraseCmd(Project* project, uint32_t sceneId, Entity host, const std::vector<size_t>& indices):
        project(project), sceneId(sceneId), host(host), indices(indices){}

    bool execute() override{
        SceneProject* sceneProject = project->getScene(sceneId);
        if (!sceneProject || indices.empty()){
            return false;
        }
        InstancedMeshComponent* instmesh = sceneProject->scene->findComponent<InstancedMeshComponent>(host);
        if (!instmesh){
            return false;
        }
        wasModified = sceneProject->isModified;

        // Back to front, so the indices still address what they did at collection.
        removed.clear();
        for (size_t i = indices.size(); i > 0; i--){
            const size_t index = indices[i - 1];
            if (index >= instmesh->instances.size()){
                continue;
            }
            removed.push_back(instmesh->instances[index]);
            instmesh->instances.erase(instmesh->instances.begin() + index);
        }
        std::reverse(removed.begin(), removed.end());

        instmesh->needUpdateInstances = true;
        sceneProject->isModified = true;
        return !removed.empty();
    }

    void undo() override{
        SceneProject* sceneProject = project->getScene(sceneId);
        if (!sceneProject){
            return;
        }
        InstancedMeshComponent* instmesh = sceneProject->scene->findComponent<InstancedMeshComponent>(host);
        if (!instmesh){
            return;
        }

        for (size_t i = 0; i < indices.size() && i < removed.size(); i++){
            const size_t index = std::min(indices[i], instmesh->instances.size());
            instmesh->instances.insert(instmesh->instances.begin() + index, removed[i]);
        }
        instmesh->needUpdateInstances = true;
        sceneProject->isModified = wasModified;
    }

    bool mergeWith(editor::Command* otherCommand) override{
        return false;
    }

    bool affectsStructure() const override{
        return false;
    }
};

// One undo step per stroke: each stamp merges into the previous one while the stroke id
// matches, so a drag that drops thirty rocks undoes as a single action.
class editor::TerrainEditWindow::TerrainObjectStrokeCmd: public editor::Command{
private:
    uint64_t strokeId;
    std::vector<editor::Command*> commands;
    size_t executedCount = 0;

public:
    TerrainObjectStrokeCmd(uint64_t strokeId, editor::Command* command): strokeId(strokeId){
        commands.push_back(command);
    }

    ~TerrainObjectStrokeCmd() override{
        for (editor::Command* command : commands){
            delete command;
        }
    }

    bool execute() override{
        bool applied = false;
        while (executedCount < commands.size()){
            editor::Command* command = commands[executedCount];
            if (!command->execute()){
                // Dropped, so undo never runs against something that was not created.
                delete command;
                commands.erase(commands.begin() + executedCount);
                continue;
            }
            executedCount++;
            applied = true;
        }
        return applied;
    }

    void undo() override{
        for (size_t i = executedCount; i > 0; i--){
            commands[i - 1]->undo();
        }
        executedCount = 0;
    }

    bool mergeWith(editor::Command* otherCommand) override{
        TerrainObjectStrokeCmd* otherCmd = dynamic_cast<TerrainObjectStrokeCmd*>(otherCommand);
        if (!otherCmd || otherCmd->strokeId != strokeId){
            return false;
        }
        // The history deletes the older command after a merge, so its placements move out.
        commands.insert(commands.begin(), otherCmd->commands.begin(), otherCmd->commands.end());
        executedCount = commands.size();
        otherCmd->commands.clear();
        otherCmd->executedCount = 0;
        return true;
    }

    // Read before an undo runs, so it describes the whole stroke.
    bool affectsStructure() const override{
        for (editor::Command* command : commands){
            if (command->affectsStructure()){
                return true;
            }
        }
        return false;
    }
};

SceneProject* editor::TerrainEditWindow::findSceneProject(Scene* scene) const{
    if (!project || !scene){
        return nullptr;
    }
    for (SceneProject& sceneProject : project->getScenes()){
        if (sceneProject.scene == scene){
            return &sceneProject;
        }
    }
    return nullptr;
}

SceneProject* editor::TerrainEditWindow::getTargetSceneProject() const{
    if (!project || selectedSceneId == NULL_PROJECT_SCENE){
        return nullptr;
    }
    return project->getScene(selectedSceneId);
}

bool editor::TerrainEditWindow::updateTargetFromSelection(){
    if (!project){
        selectedSceneId = NULL_PROJECT_SCENE;
        selectedEntity = NULL_ENTITY;
        return false;
    }

    uint32_t sceneId = project->getSelectedSceneForProperties();
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject){
        sceneProject = project->getSelectedScene();
    }
    if (!sceneProject || !sceneProject->scene){
        selectedSceneId = NULL_PROJECT_SCENE;
        selectedEntity = NULL_ENTITY;
        return false;
    }

    std::vector<Entity> selected = project->getSelectedEntities(sceneProject->id);
    if (selected.size() == 1 && sceneProject->scene->findComponent<TerrainComponent>(selected[0])){
        selectedSceneId = sceneProject->id;
        selectedEntity = selected[0];
        return true;
    }

    selectedSceneId = NULL_PROJECT_SCENE;
    selectedEntity = NULL_ENTITY;
    brushActive = false;
    return false;
}

bool editor::TerrainEditWindow::hasValidTarget(SceneProject* sceneProject) const{
    SceneProject* targetScene = sceneProject ? sceneProject : getTargetSceneProject();
    return targetScene &&
           targetScene->scene &&
           targetScene->playState == ScenePlayState::STOPPED &&
           selectedEntity != NULL_ENTITY &&
           targetScene->scene->isEntityCreated(selectedEntity) &&
           targetScene->scene->findComponent<TerrainComponent>(selectedEntity) &&
           targetScene->scene->findComponent<Transform>(selectedEntity);
}

int editor::TerrainEditWindow::mapResolutionFor(TerrainMapTarget target) const{
    if (target == TerrainMapTarget::HeightMap){
        return heightMapResolution;
    }
    if (target == TerrainMapTarget::DensityMap){
        return densityMapResolution;
    }
    // The weight and material maps share the tile grid, so both take the blend map setting
    return blendMapResolution;
}

editor::TerrainMapRef editor::TerrainEditWindow::getBrushMapRef() const{
    if (isHeightBrush()){
        return TerrainMapRef(TerrainMapTarget::HeightMap);
    }
    if (isDensityBrush()){
        return TerrainMapRef(TerrainMapTarget::DensityMap, selectedFoliageLayer);
    }
    // Index mode reads one weight map only, whatever material is selected
    SceneProject* sceneProject = getTargetSceneProject();
    if (sceneProject && sceneProject->scene && sceneProject->scene->isEntityCreated(selectedEntity)){
        const TerrainComponent* terrain = sceneProject->scene->findComponent<TerrainComponent>(selectedEntity);
        if (terrain && terrain->materialIndexMode){
            return TerrainMapRef(TerrainMapTarget::BlendMap, 0);
        }
    }
    // three layers share a blend map, so the selected one picks which map the stroke edits
    return TerrainMapRef(TerrainMapTarget::BlendMap, selectedTextureLayer / 3);
}

bool editor::TerrainEditWindow::isHeightBrush() const{
    return brushMode == TerrainBrushMode::Raise ||
           brushMode == TerrainBrushMode::Lower ||
           brushMode == TerrainBrushMode::Smooth ||
           brushMode == TerrainBrushMode::Flatten ||
           brushMode == TerrainBrushMode::Sharpen ||
           brushMode == TerrainBrushMode::Noise ||
           brushMode == TerrainBrushMode::Terrace ||
           brushMode == TerrainBrushMode::Stamp ||
           brushMode == TerrainBrushMode::Erode ||
           brushMode == TerrainBrushMode::Ramp;
}

bool editor::TerrainEditWindow::isBlendBrush() const{
    return brushMode == TerrainBrushMode::PaintBase || brushMode == TerrainBrushMode::PaintLayer;
}

bool editor::TerrainEditWindow::isDensityBrush() const{
    return brushMode == TerrainBrushMode::PaintDensity || brushMode == TerrainBrushMode::EraseDensity;
}

bool editor::TerrainEditWindow::isPlacementBrush() const{
    return brushMode == TerrainBrushMode::PlaceObject || brushMode == TerrainBrushMode::EraseObject;
}

bool editor::TerrainEditWindow::isPlacementReady() const{
    return brushMode == TerrainBrushMode::EraseObject || !placeAssetPath.empty();
}

// Height and density share the single-channel storage and stamping path.
bool editor::TerrainEditWindow::isScalarTarget(TerrainMapTarget target){
    return target == TerrainMapTarget::HeightMap || target == TerrainMapTarget::DensityMap;
}

bool editor::TerrainEditWindow::findTerrainHit(Scene* scene, const Ray& ray, Entity& entity, Vector3& localPoint, Vector3& worldPoint, float& localHeight, const ActiveStroke* activeStroke) const{
    SceneProject* sceneProject = findSceneProject(scene);
    if (!sceneProject || sceneProject->id != selectedSceneId || !hasValidTarget(sceneProject)){
        return false;
    }

    entity = selectedEntity;
    Transform& transform = scene->getComponent<Transform>(entity);
    TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);
    const bool useHeightReference = activeStroke &&
                                    activeStroke->active &&
                                    activeStroke->ref.target == TerrainMapTarget::HeightMap &&
                                    activeStroke->heightReferenceValid &&
                                    !activeStroke->heightReferencePixels.empty();

    Matrix4 inverseModel = transform.modelMatrix.inverse();
    if (!useHeightReference){
        if (!scene->getSystem<MeshSystem>()->raycastTerrainSurface(ray, terrain, transform, worldPoint)){
            return false;
        }

        localPoint = inverseModel * worldPoint;
        localHeight = localPoint.y;
        return true;
    }

    Vector3 localOrigin = inverseModel * ray.getOrigin();
    Vector3 localEnd = inverseModel * (ray.getOrigin() + ray.getDirection());
    Ray localRay(localOrigin, localEnd - localOrigin);

    if (!raycastTerrainStrokeSurface(localRay, terrain, activeStroke, localPoint, localHeight)){
        return false;
    }

    worldPoint = transform.modelMatrix * localPoint;
    return true;
}

// Full-strength height deposition rate in normalized map units per second of painting.
static constexpr float BRUSH_FLOW_PER_SECOND = 1.5f;
// Blend painting deposits much faster than height sculpting: switching an area to a
// new texture means overpainting a channel that is often already at full strength,
// which is impractically slow at the sculpt rate (a normal drag would leave the new
// channel in the single digits under the old one), so texture painting gets its own
// higher flow. Tune this, not brushStrength, to change how quickly textures switch.
static constexpr float BRUSH_BLEND_FLOW_PER_SECOND = 10.0f;
// Time budget granted to a single click (one stamp), so a tap gives a small,
// predictable nudge instead of a full-strength jump.
static constexpr float BRUSH_CLICK_SECONDS = 1.0f / 60.0f;
// Longest interval a single event may deposit, so hitches don't cause spikes.
static constexpr float BRUSH_MAX_STAMP_SECONDS = 0.05f;
// Droplets released per square texel of brush area, per second at full strength.
static constexpr float ERODE_DROPLETS_PER_SECOND = 0.4f;
// Slope a thermal pass leaves standing, in world height units per texel of run.
static constexpr float ERODE_TALUS = 0.7f;
// Octaves in the noise brush: enough for a broken surface, not so many it reads as grain.
static constexpr int NOISE_OCTAVES = 4;
// Fixed, so going over the same ground again deepens the field instead of replacing it.
static constexpr uint32_t NOISE_SEED = 0;
// Objects any closer than this would stack on top of each other
static constexpr float MIN_PLACE_SPACING = 0.05f;

bool editor::TerrainEditWindow::applyBrush(SceneProject* sceneProject, Entity entity, const Vector3& localPoint){
    if (!sceneProject || !stroke.active || !sceneProject->scene->findComponent<TerrainComponent>(entity)){
        return false;
    }

    TerrainComponent& terrain = sceneProject->scene->getComponent<TerrainComponent>(entity);
    if (terrain.terrainSize <= std::numeric_limits<float>::epsilon()){
        return false;
    }
    const TerrainMapRef ref = stroke.ref;
    const TerrainMapTarget target = ref.target;
    if (!ensureEditableMap(project, sceneProject, entity, ref, mapResolutionFor(target))){
        return false;
    }

    Texture* texture = TerrainMapUtils::findTexture(terrain, ref);
    if (!texture){
        return false;
    }

    TextureData& data = texture->getData();
    if (!data.getData() || data.getWidth() <= 0 || data.getHeight() <= 0){
        return false;
    }

    // Time-based flow: deposition scales with elapsed time instead of event rate,
    // so frame rate and mouse event frequency don't change stroke intensity.
    const auto now = std::chrono::steady_clock::now();
    float deltaTime = BRUSH_CLICK_SECONDS;
    if (stroke.hasLastPoint){
        deltaTime = std::chrono::duration<float>(now - stroke.lastStampTime).count();
        deltaTime = std::clamp(deltaTime, 0.0f, BRUSH_MAX_STAMP_SECONDS);
    }

    // Interpolate stamps along the path so fast strokes stay continuous; the time
    // budget is split across the stamps, keeping total deposition speed-independent.
    int stampCount = 1;
    Vector3 startPoint = localPoint;
    if (stroke.hasLastPoint){
        startPoint = stroke.lastPoint;
        const float dx = localPoint.x - startPoint.x;
        const float dz = localPoint.z - startPoint.z;
        const float distance = std::sqrt(dx * dx + dz * dz);
        const float spacing = std::max(brushSize * 0.25f, terrain.terrainSize / 4096.0f);
        // The spacing floor bounds distance/spacing by ~1.42 * 4096 for any segment
        // inside the terrain, so this cap never truncates a real stroke into dots;
        // it only guards degenerate inputs.
        stampCount = std::clamp(static_cast<int>(std::ceil(distance / spacing)), 1, 8192);
    }

    const float stampDelta = deltaTime / static_cast<float>(stampCount);
    bool applied = false;
    for (int i = 1; i <= stampCount; i++){
        const float t = static_cast<float>(i) / static_cast<float>(stampCount);
        const Vector3 point(startPoint.x + (localPoint.x - startPoint.x) * t, 0.0f,
                            startPoint.z + (localPoint.z - startPoint.z) * t);
        applied |= stampBrush(terrain, data, target, point, stampDelta);
    }

    stroke.lastPoint = localPoint;
    stroke.hasLastPoint = true;
    stroke.lastStampTime = now;

    if (applied){
        TerrainMapUtils::refresh(sceneProject, entity, ref);
        if (stroke.paintsMaterialIds && !stroke.materialDirtyRegion.empty()){
            TerrainMapUtils::refresh(sceneProject, entity, stroke.materialRef);
        }
    }
    return applied;
}

bool editor::TerrainEditWindow::stampBrush(TerrainComponent& terrain, TextureData& data, TerrainMapTarget target, const Vector3& localPoint, float deltaTime){
    unsigned char* pixels = static_cast<unsigned char*>(data.getData());
    const int width = data.getWidth();
    const int height = data.getHeight();
    const int channels = data.getChannels();
    const int bytesPerChannel = TextureData::getBytesPerChannel(data.getColorFormat());
    const size_t texelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    const int workingChannels = isScalarTarget(target) ? 1 : 4;

    if (!pixels || (target == TerrainMapTarget::BlendMap && channels < 3)){
        return false;
    }

    // Lazily decode the map into the stroke's float working buffer.
    if (stroke.workingWidth != width || stroke.workingHeight != height ||
        stroke.workingPixels.size() != texelCount * static_cast<size_t>(workingChannels)){
        stroke.workingPixels.resize(texelCount * static_cast<size_t>(workingChannels));
        if (isScalarTarget(target)){
            for (size_t i = 0; i < texelCount; i++){
                stroke.workingPixels[i] = decodeHeightTexel(pixels, i, channels, bytesPerChannel);
            }
        }else{
            for (size_t i = 0; i < texelCount; i++){
                for (int c = 0; c < 4; c++){
                    const int srcChannel = std::min(c, channels - 1);
                    stroke.workingPixels[i * 4 + c] = pixels[(i * channels + srcChannel) * bytesPerChannel] / 255.0f;
                }
            }
        }
        stroke.workingWidth = width;
        stroke.workingHeight = height;
    }

    const TerrainBrushMode mode = stroke.effectiveMode;

    // Index mode paints the material id beside the weight: slot 0 of the weight map and the
    // R channel of the tile's material entry always move together, so the material the
    // boosted channel addresses is the one being painted
    unsigned char* materialPixels = nullptr;
    int materialWidth = 0;
    int materialHeight = 0;
    int materialChannels = 0;
    const bool indexPaint = terrain.materialIndexMode && mode == TerrainBrushMode::PaintLayer &&
                            target == TerrainMapTarget::BlendMap && stroke.paintsMaterialIds &&
                            terrain.materialMap.hasData() && terrain.materialMap.getData().getData();
    if (indexPaint){
        TextureData& materialData = terrain.materialMap.getData();
        materialWidth = materialData.getWidth();
        materialHeight = materialData.getHeight();
        materialChannels = materialData.getChannels();
        materialPixels = static_cast<unsigned char*>(materialData.getData());
    }
    const float halfSize = terrain.terrainSize * 0.5f;
    auto texelOfX = [&](float local){ return terrainTexel(local, terrain.terrainSize, width); };
    auto texelOfY = [&](float local){ return terrainTexel(local, terrain.terrainSize, height); };
    const float centerX = texelOfX(localPoint.x);
    const float centerY = texelOfY(localPoint.z);
    // Per-axis texel radii keep the brush circular in world space on non-square
    // maps, and float precision allows sub-texel radii for very small brushes.
    const float radiusX = std::max(0.01f, (brushSize / terrain.terrainSize) * static_cast<float>(width));
    const float radiusY = std::max(0.01f, (brushSize / terrain.terrainSize) * static_cast<float>(height));

    // A ramp is one line from the stroke start to the cursor, so its stamp spans the segment
    const bool rampBrush = mode == TerrainBrushMode::Ramp;
    const float startX = rampBrush ? texelOfX(stroke.rampStart.x) : centerX;
    const float startY = rampBrush ? texelOfY(stroke.rampStart.z) : centerY;

    const int minX = std::max(0, static_cast<int>(std::floor(std::min(centerX, startX) - radiusX)));
    const int maxX = std::min(width - 1, static_cast<int>(std::ceil(std::max(centerX, startX) + radiusX)));
    const int minY = std::max(0, static_cast<int>(std::floor(std::min(centerY, startY) - radiusY)));
    const int maxY = std::min(height - 1, static_cast<int>(std::ceil(std::max(centerY, startY) + radiusY)));
    if (minX > maxX || minY > maxY){
        return false;
    }

    const float flattenTargetValue = std::clamp(flattenPickOnStroke ? stroke.flattenTarget : flattenHeight, 0.0f, 1.0f);
    const float flowRate = target == TerrainMapTarget::HeightMap ? BRUSH_FLOW_PER_SECOND : BRUSH_BLEND_FLOW_PER_SECOND;

    // Smooth samples a radius-scaled kernel from a snapshot of the stamp region, so
    // results don't depend on texel visit order.
    std::vector<float> smoothSource;
    int smoothStep = 1;
    int srcMinX = 0, srcMinY = 0, srcWidth = 0, srcHeight = 0;
    if ((mode == TerrainBrushMode::Smooth || mode == TerrainBrushMode::Sharpen) && target == TerrainMapTarget::HeightMap){
        smoothStep = std::max(1, static_cast<int>(std::lround(std::min(radiusX, radiusY) * 0.25f)));
        srcMinX = std::max(0, minX - smoothStep);
        srcMinY = std::max(0, minY - smoothStep);
        const int srcMaxX = std::min(width - 1, maxX + smoothStep);
        const int srcMaxY = std::min(height - 1, maxY + smoothStep);
        srcWidth = srcMaxX - srcMinX + 1;
        srcHeight = srcMaxY - srcMinY + 1;
        smoothSource.resize(static_cast<size_t>(srcWidth) * static_cast<size_t>(srcHeight));
        for (int y = 0; y < srcHeight; y++){
            const float* srcRow = stroke.workingPixels.data() + static_cast<size_t>(srcMinY + y) * width + srcMinX;
            std::memcpy(smoothSource.data() + static_cast<size_t>(y) * srcWidth, srcRow, static_cast<size_t>(srcWidth) * sizeof(float));
        }
    }

    auto smoothSample = [&](int x, int y){
        const int sx = std::clamp(x, srcMinX, srcMinX + srcWidth - 1) - srcMinX;
        const int sy = std::clamp(y, srcMinY, srcMinY + srcHeight - 1) - srcMinY;
        return smoothSource[static_cast<size_t>(sy) * srcWidth + sx];
    };

    // Base owns no channel: painting it clears the others and lets the base texture back in.
    // Classic layers own fixed channels; an index tile picks a slot per tile below, because
    // every tile's three ids are read on their own and need not match its neighbour.
    const bool indexedPaint = (mode == TerrainBrushMode::PaintLayer) && terrain.materialIndexMode;
    const int paintChannel = (mode == TerrainBrushMode::PaintLayer && !terrain.materialIndexMode) ? (selectedTextureLayer % 3) : -1;

    // Both ends of the ramp are read the same way, or they disagree by a texel
    Vector2 rampAxis(0.0f, 0.0f);
    float rampAxisLengthSq = 0.0f;
    float rampStartHeight = stroke.rampStartHeight;
    float rampEndHeight = stroke.rampStartHeight;
    if (rampBrush){
        rampAxis = Vector2(centerX - startX, centerY - startY);
        rampAxisLengthSq = rampAxis.x * rampAxis.x + rampAxis.y * rampAxis.y;
        if (stroke.heightReferenceValid){
            auto referenceHeight = [&](float localX, float localZ){
                const float refX = terrainTexel(localX, terrain.terrainSize, stroke.heightReferenceWidth);
                const float refY = terrainTexel(localZ, terrain.terrainSize, stroke.heightReferenceHeight);
                return bilinearHeightSample(stroke.heightReferencePixels.data(), stroke.heightReferenceWidth, stroke.heightReferenceHeight,
                                            stroke.heightReferenceChannels, stroke.heightReferenceBytesPerChannel, refX, refY);
            };
            rampStartHeight = referenceHeight(stroke.rampStart.x, stroke.rampStart.z);
            rampEndHeight = referenceHeight(localPoint.x, localPoint.z);
        }
    }

    // One noise cell every noiseSize world units, so the field stays put as the brush moves
    const float noiseFrequency = terrain.terrainSize / (static_cast<float>(std::max(1, width)) * std::max(0.01f, noiseSize));
    // Levels include both ends of the range, so N of them leave N-1 intervals
    const float terraceIntervals = static_cast<float>(std::clamp(terraceSteps, MIN_TERRACE_STEPS, MAX_TERRACE_STEPS) - 1);
    // For Stamp the mask is the relief, not the falloff
    const bool maskAsFalloff = !brushMaskPixels.empty() && mode != TerrainBrushMode::Stamp;

    // How far along the ramp a texel sits, 0 for every other brush
    auto rampAlong = [&](int x, int y){
        if (rampAxisLengthSq <= std::numeric_limits<float>::epsilon()){
            return 0.0f;
        }
        return std::clamp(((static_cast<float>(x) - startX) * rampAxis.x + (static_cast<float>(y) - startY) * rampAxis.y) / rampAxisLengthSq, 0.0f, 1.0f);
    };

    // Brush-local coordinates, so the falloff and the mask read the same frame. Measuring
    // from the nearest point on the ramp is what makes its stamp a capsule.
    auto brushLocal = [&](int x, int y){
        const float along = rampAlong(x, y);
        const float baseX = startX + rampAxis.x * along;
        const float baseY = startY + rampAxis.y * along;
        return Vector2((static_cast<float>(x) - baseX) / radiusX, (static_cast<float>(y) - baseY) / radiusY);
    };

    auto brushWeight = [&](int x, int y){
        const Vector2 local = brushLocal(x, y);
        const float distance = brushShape == TerrainBrushShape::Circle ?
            std::sqrt(local.x * local.x + local.y * local.y) : std::max(std::abs(local.x), std::abs(local.y));
        if (distance > 1.0f){
            return 0.0f;
        }
        float falloff = 1.0f;
        if (brushFalloff == TerrainBrushFalloff::Linear){
            falloff = 1.0f - distance;
        }else if (brushFalloff == TerrainBrushFalloff::Smooth){
            const float t = 1.0f - distance;
            falloff = t * t * (3.0f - 2.0f * t);
        }
        if (maskAsFalloff){
            falloff *= sampleBrushMask(local.x, local.y);
        }
        return falloff;
    };

    // "Rock above 40 degrees" and the like: texels outside the range keep what they had
    const bool useMask = paintUseMask && target == TerrainMapTarget::BlendMap;
    std::shared_ptr<MeshSystem> meshSystem;
    if (useMask){
        SceneProject* maskScene = project->getScene(stroke.sceneId);
        if (maskScene){
            meshSystem = maskScene->scene->getSystem<MeshSystem>();
        }
        // Nothing to test the terrain against, so the mask holds everything back
        if (!meshSystem){
            return false;
        }
    }
    auto maskedOut = [&](int x, int y){
        const float localX = ((static_cast<float>(x) + 0.5f) / static_cast<float>(width)) * terrain.terrainSize - halfSize;
        const float localZ = ((static_cast<float>(y) + 0.5f) / static_cast<float>(height)) * terrain.terrainSize - halfSize;
        float surfaceHeight = 0.0f;
        Vector3 normal(0.0f, 1.0f, 0.0f);
        meshSystem->sampleTerrainSurface(terrain, localX, localZ, surfaceHeight, normal);

        const float slope = Angle::radToDeg(std::acos(std::clamp(normal.y, -1.0f, 1.0f)));
        if (slope < paintMinSlope || slope > paintMaxSlope){
            return true;
        }
        const float normalized = (terrain.maxHeight != 0.0f) ? (surfaceHeight / terrain.maxHeight) : 0.0f;
        return normalized < paintMinHeight || normalized > paintMaxHeight;
    };

    auto applyTexel = [&](int x, int y, float weight){
        const size_t texelIndex = static_cast<size_t>(y) * width + x;
        if (target == TerrainMapTarget::DensityMap){
            const float current = stroke.workingPixels[texelIndex];
            const float targetValue = mode == TerrainBrushMode::EraseDensity ? 0.0f : 1.0f;
            stroke.workingPixels[texelIndex] = current + (targetValue - current) * weight;
        }else if (target == TerrainMapTarget::HeightMap){
            const float current = stroke.workingPixels[texelIndex];
            float next = current;
            if (mode == TerrainBrushMode::Raise){
                next = current + weight;
            }else if (mode == TerrainBrushMode::Lower){
                next = current - weight;
            }else if (mode == TerrainBrushMode::Flatten){
                next = current + (flattenTargetValue - current) * weight;
            }else if ((mode == TerrainBrushMode::Smooth || mode == TerrainBrushMode::Sharpen) && !smoothSource.empty()){
                float sum = 0.0f;
                for (int oy = -1; oy <= 1; oy++){
                    for (int ox = -1; ox <= 1; ox++){
                        sum += smoothSample(x + ox * smoothStep, y + oy * smoothStep);
                    }
                }
                const float blurred = sum / 9.0f;
                // Sharpen is the same kernel pushed the other way: what the blur removed is added back
                next = (mode == TerrainBrushMode::Smooth) ? current + (blurred - current) * weight
                                                          : current + (current - blurred) * weight;
            }else if (mode == TerrainBrushMode::Noise){
                next = current + TerrainNoise::fractal(static_cast<float>(x) * noiseFrequency, static_cast<float>(y) * noiseFrequency,
                                                       NOISE_SEED, NOISE_OCTAVES) * weight;
            }else if (mode == TerrainBrushMode::Terrace){
                next = current + (std::round(current * terraceIntervals) / terraceIntervals - current) * weight;
            }else if (mode == TerrainBrushMode::Stamp){
                const Vector2 local = brushLocal(x, y);
                next = current + sampleBrushMask(local.x, local.y) * weight;
            }else if (mode == TerrainBrushMode::Ramp){
                const float rampTarget = rampStartHeight + (rampEndHeight - rampStartHeight) * rampAlong(x, y);
                next = current + (rampTarget - current) * weight;
            }
            stroke.workingPixels[texelIndex] = std::clamp(next, 0.0f, 1.0f);
        }else{
            // Below half a step of the stored 8-bit weight nothing survives quantisation,
            // so touching ids here would rewrite them without changing any weight
            if (weight < 0.5f / 255.0f){
                return;
            }
            const size_t index = texelIndex * 4;
            int activeChannel = paintChannel;
            if (indexedPaint && materialPixels && materialWidth > 0 && materialHeight > 0 && materialChannels >= 3){
                const int tileX = std::clamp(static_cast<int>((static_cast<float>(x) + 0.5f) * materialWidth / width), 0, materialWidth - 1);
                const int tileY = std::clamp(static_cast<int>((static_cast<float>(y) + 0.5f) * materialHeight / height), 0, materialHeight - 1);
                const size_t tileIndex = (static_cast<size_t>(tileY) * materialWidth + tileX) * static_cast<size_t>(materialChannels);
                const unsigned char materialId = static_cast<unsigned char>(std::clamp(selectedTextureLayer, 0, MAX_TERRAIN_MATERIALS - 1));

                // One material id per tile, possibly several weight texels per tile in the
                // finer weight map. Every weight texel the tile owns must land in the same
                // slot, so pick the slot once from the tile's total weight.
                int slot = -1;
                for (int c = 0; c < 3; c++){
                    if (materialPixels[tileIndex + c] == materialId){
                        slot = c;
                        break;
                    }
                }
                const int firstWX = std::clamp(static_cast<int>(std::floor(static_cast<float>(tileX) * width / materialWidth)), 0, width - 1);
                const int lastWX = std::clamp(static_cast<int>(std::ceil(static_cast<float>(tileX + 1) * width / materialWidth)) - 1, firstWX, width - 1);
                const int firstWY = std::clamp(static_cast<int>(std::floor(static_cast<float>(tileY) * height / materialHeight)), 0, height - 1);
                const int lastWY = std::clamp(static_cast<int>(std::ceil(static_cast<float>(tileY + 1) * height / materialHeight)) - 1, firstWY, height - 1);

                if (slot < 0){
                    slot = 0;
                    float least = std::numeric_limits<float>::max();
                    for (int c = 0; c < 3; c++){
                        float total = 0.0f;
                        for (int wy = firstWY; wy <= lastWY; wy++){
                            for (int wx = firstWX; wx <= lastWX; wx++){
                                total += stroke.workingPixels[(static_cast<size_t>(wy) * width + wx) * 4 + c];
                            }
                        }
                        if (total < least){
                            least = total;
                            slot = c;
                        }
                    }

                    materialPixels[tileIndex + slot] = materialId;
                    stroke.materialDirtyRegion.merge(tileX, tileY, tileX, tileY);

                    // The replaced material left its slot across the whole tile. Redistribute
                    // its weight onto the other two slots so each texel still sums to one.
                    for (int wy = firstWY; wy <= lastWY; wy++){
                        for (int wx = firstWX; wx <= lastWX; wx++){
                            const size_t wi = (static_cast<size_t>(wy) * width + wx) * 4;
                            const float oldWeight = stroke.workingPixels[wi + slot];
                            if (oldWeight <= 0.0f){
                                continue;
                            }
                            float otherWeight = 0.0f;
                            for (int c = 0; c < 3; c++){
                                if (c != slot){
                                    otherWeight += stroke.workingPixels[wi + c];
                                }
                            }
                            if (otherWeight > 1e-5f){
                                for (int c = 0; c < 3; c++){
                                    if (c != slot){
                                        stroke.workingPixels[wi + c] += oldWeight * stroke.workingPixels[wi + c] / otherWeight;
                                    }
                                }
                            }
                            stroke.workingPixels[wi + slot] = 0.0f;
                        }
                    }
                }
                activeChannel = slot;
            }

            // Index painting needs a tile id to write into; without a loaded material map
            // the stroke would only clear weights that address nothing
            if (indexedPaint && activeChannel < 0){
                return;
            }

            if (indexedPaint){
                // The painted slot grows toward its brush coverage and the other two slots
                // are scaled to share exactly the remainder. Rescaling (not lerping each one
                // toward zero) keeps the sum at one even when an imported tile sums to more
                // than one, so the residual land has an even fade instead of a seam at every
                // tile where the old weight totals differed.
                const float current = stroke.workingPixels[index + activeChannel];
                const float painted = current + (1.0f - current) * weight;
                float otherSum = 0.0f;
                for (int c = 0; c < 3; c++){
                    if (c != activeChannel){
                        otherSum += stroke.workingPixels[index + c];
                    }
                }
                if (otherSum > 1e-5f){
                    const float scale = (1.0f - painted) / otherSum;
                    for (int c = 0; c < 3; c++){
                        if (c != activeChannel){
                            stroke.workingPixels[index + c] *= scale;
                        }
                    }
                }else{
                    // Nothing else shares this tile: the painted channel alone carries the
                    // coverage, so the area outside the brush falls back to the base color
                    for (int c = 0; c < 3; c++){
                        if (c != activeChannel){
                            stroke.workingPixels[index + c] = 0.0f;
                        }
                    }
                }
                stroke.workingPixels[index + activeChannel] = painted;
            }else{
                for (int c = 0; c < 3; c++){
                    const float current = stroke.workingPixels[index + c];
                    const float targetValue = (c == activeChannel) ? 1.0f : ((normalizeBlendPaint || activeChannel < 0) ? 0.0f : current);
                    stroke.workingPixels[index + c] = current + (targetValue - current) * weight;
                }
            }
            stroke.workingPixels[index + 3] = 1.0f;
        }
    };

    // Index painting writes a material share, not an alpha overlay: one stamp makes the
    // painted material fill the brush core (weight = 1) and fade out along the falloff
    // alone, so a single pass covers the old material instead of trickling in a fraction
    // of brushStrength per mouse event. The classic path keeps its time-based flow.
    const bool indexedCoverage = terrain.materialIndexMode && target == TerrainMapTarget::BlendMap &&
                                 (mode == TerrainBrushMode::PaintLayer || mode == TerrainBrushMode::PaintBase);
    const float timedStep = brushStrength * flowRate * deltaTime;
    auto coverageOf = [&](float falloff){
        return std::clamp(indexedCoverage ? falloff : falloff * timedStep, 0.0f, 1.0f);
    };

    bool touched = false;
    if (mode == TerrainBrushMode::Erode){
        // Droplets are released over time, and the leftover fraction carries to the next stamp
        const float texelSize = terrain.terrainSize / static_cast<float>(std::max(1, width));
        const float heightScale = (texelSize > std::numeric_limits<float>::epsilon()) ? terrain.maxHeight / texelSize : 1.0f;
        stroke.erodeCarry += radiusX * radiusY * ERODE_DROPLETS_PER_SECOND * brushStrength * deltaTime;
        const int droplets = static_cast<int>(stroke.erodeCarry);
        stroke.erodeCarry -= static_cast<float>(droplets);

        const TerrainMapRegion region{minX, minY, maxX, maxY};
        if (droplets > 0){
            TerrainErosion::hydraulic(stroke.workingPixels, width, height, region, heightScale, droplets, ++stroke.erodeSeed, brushWeight);
        }
        // Talus is time-scaled on its own, so it settles on every stamp
        TerrainErosion::thermal(stroke.workingPixels, width, height, region, heightScale, ERODE_TALUS,
                                std::clamp(brushStrength * flowRate * deltaTime, 0.0f, 1.0f), brushWeight);
        touched = true;
    }else{
        for (int y = minY; y <= maxY; y++){
            for (int x = minX; x <= maxX; x++){
                const float falloff = brushWeight(x, y);
                if (falloff <= 0.0f){
                    continue;
                }
                if (useMask && maskedOut(x, y)){
                    continue;
                }

                applyTexel(x, y, coverageOf(falloff));
                touched = true;
            }
        }

        // Sub-texel brushes can miss every texel center; guarantee the nearest texel
        // still receives the stamp so tiny brushes keep working.
        if (!touched){
            const int x = std::clamp(static_cast<int>(std::lround(centerX)), minX, maxX);
            const int y = std::clamp(static_cast<int>(std::lround(centerY)), minY, maxY);
            if (!useMask || !maskedOut(x, y)){
                const float center = maskAsFalloff ? sampleBrushMask(0.0f, 0.0f) : 1.0f;
                applyTexel(x, y, coverageOf(center));
                touched = true;
            }
        }
    }

    if (!touched){
        return false;
    }

    int writeMinX = minX;
    int writeMaxX = maxX;
    int writeMinY = minY;
    int writeMaxY = maxY;
    if (indexPaint && materialWidth > 0 && materialHeight > 0){
        // Replacing a material id changes that slot across the whole tile, including
        // sub-texels of the finer weight map the stamp did not reach. Write every
        // touched tile completely so id and weights never disagree.
        const int firstTileX = std::clamp(static_cast<int>(std::floor(static_cast<float>(minX) * materialWidth / width)), 0, materialWidth - 1);
        const int lastTileX = std::clamp(static_cast<int>(std::floor(static_cast<float>(maxX) * materialWidth / width)), 0, materialWidth - 1);
        const int firstTileY = std::clamp(static_cast<int>(std::floor(static_cast<float>(minY) * materialHeight / height)), 0, materialHeight - 1);
        const int lastTileY = std::clamp(static_cast<int>(std::floor(static_cast<float>(maxY) * materialHeight / height)), 0, materialHeight - 1);
        writeMinX = std::clamp(static_cast<int>(std::floor(static_cast<float>(firstTileX) * width / materialWidth)), 0, width - 1);
        writeMaxX = std::clamp(static_cast<int>(std::ceil(static_cast<float>(lastTileX + 1) * width / materialWidth)) - 1, writeMinX, width - 1);
        writeMinY = std::clamp(static_cast<int>(std::floor(static_cast<float>(firstTileY) * height / materialHeight)), 0, height - 1);
        writeMaxY = std::clamp(static_cast<int>(std::ceil(static_cast<float>(lastTileY + 1) * height / materialHeight)) - 1, writeMinY, height - 1);
    }
    stroke.dirtyRegion.merge(writeMinX, writeMinY, writeMaxX, writeMaxY);

    // Quantize the touched rect from the float working buffer back into the stored
    // pixel data.
    for (int y = writeMinY; y <= writeMaxY; y++){
        for (int x = writeMinX; x <= writeMaxX; x++){
            const size_t texelIndex = static_cast<size_t>(y) * width + x;
            if (isScalarTarget(target)){
                writeHeight(data, x, y, stroke.workingPixels[texelIndex]);
            }else{
                const size_t index = texelIndex * static_cast<size_t>(channels);
                for (int c = 0; c < std::min(channels, 4); c++){
                    pixels[index + c] = clampByte(stroke.workingPixels[texelIndex * 4 + c] * 255.0f);
                }
            }
        }
    }

    return touched;
}

// Builds the stroke's undo patch, or returns false when the map is no longer the one the stroke
// started on and the caller must fall back to whole-map snapshots.
// Builds the undo entry for one map of a finished stroke: a region patch while the map is
// still the file it was cut from, else a whole-map snapshot diff. Null when nothing changed.
Command* editor::TerrainEditWindow::makeStrokeCommand(SceneProject* sceneProject, Texture& texture, const TerrainMapRef& ref, const TerrainMapSnapshot& before, const TerrainMapRegion& region){
    const std::string path = texture.getPath(0);
    if (!before.pixels.empty() && region.fitsIn(before.width, before.height) &&
        !path.empty() && path == before.path && TerrainMapUtils::hasLoadedData(texture)){
        TextureData& data = texture.getData();
        const int bytesPerTexel = before.channels * TextureData::getBytesPerChannel(before.colorFormat);
        const size_t mapBytes = static_cast<size_t>(before.width) * static_cast<size_t>(before.height) * static_cast<size_t>(bytesPerTexel);
        if (data.getWidth() == before.width && data.getHeight() == before.height &&
            data.getChannels() == before.channels && data.getColorFormat() == before.colorFormat &&
            before.pixels.size() >= mapBytes && data.getData() && data.getSize() >= mapBytes){
            TerrainMapPatch patch;
            patch.path = path;
            patch.colorFormat = before.colorFormat;
            patch.mapWidth = before.width;
            patch.mapHeight = before.height;
            patch.channels = before.channels;
            patch.region = region;
            patch.beforePixels = TerrainMapUtils::copyRegion(before.pixels.data(), patch.mapWidth, bytesPerTexel, patch.region);
            patch.afterPixels = TerrainMapUtils::copyRegion(static_cast<const unsigned char*>(data.getData()), patch.mapWidth, bytesPerTexel, patch.region);

            if (patch.beforePixels != patch.afterPixels){
                return new TerrainMapPatchCmd(project, sceneProject->id, stroke.entity, ref, std::move(patch));
            }
            return nullptr;
        }
    }

    TerrainMapSnapshot after = captureSnapshot(project, texture, true);
    if (!snapshotsEqual(before, after)){
        return new TerrainTextureEditCmd(this, project, sceneProject->id, stroke.entity, ref, before, after);
    }
    return nullptr;
}

// The brush places models, instanced hosts and bundle roots. A light or a camera parented
// to the terrain is not a prop, so it neither blocks spacing nor answers to the erase brush.
static bool isPlacedObject(Scene* scene, Entity entity){
    return scene->findComponent<MeshComponent>(entity) != nullptr ||
           scene->findComponent<BundleComponent>(entity) != nullptr;
}

Entity editor::TerrainEditWindow::findInstanceHost(SceneProject* sceneProject, Entity terrainEntity, const std::string& assetPath){
    Scene* scene = sceneProject->scene;
    for (Entity entity : sceneProject->entities){
        Transform* transform = scene->findComponent<Transform>(entity);
        if (!transform || transform->parent != terrainEntity){
            continue;
        }
        if (!scene->findComponent<InstancedMeshComponent>(entity)){
            continue;
        }
        ModelComponent* model = scene->findComponent<ModelComponent>(entity);
        if (model && model->filename == assetPath){
            return entity;
        }
    }
    return NULL_ENTITY;
}

// A bundle is a hierarchy of entities, so there is nothing to instance it into
bool editor::TerrainEditWindow::useInstancedPlacement() const{
    return placeInstanced && !Util::isBundleFile(placeAssetPath) && placeAssetPath != instancingRejectedAsset;
}

// Props are direct children of the terrain, and an instanced host counts as its instances
std::vector<Vector2> editor::TerrainEditWindow::collectPlacedPoints(SceneProject* sceneProject, Entity terrainEntity) const{
    std::vector<Vector2> points;
    Scene* scene = sceneProject->scene;
    for (Entity entity : sceneProject->entities){
        Transform* transform = scene->findComponent<Transform>(entity);
        if (!transform || transform->parent != terrainEntity || !isPlacedObject(scene, entity)){
            continue;
        }
        if (InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(entity)){
            for (const InstanceData& instance : instmesh->instances){
                points.push_back(Vector2(transform->position.x + instance.position.x,
                                         transform->position.z + instance.position.z));
            }
            continue;
        }
        points.push_back(Vector2(transform->position.x, transform->position.z));
    }
    return points;
}

editor::Command* editor::TerrainEditWindow::makePlacementCommand(SceneProject* sceneProject, Entity terrainEntity, const Vector3& localPosition, const Quaternion& rotation, const Vector3& scale){
    // Bundle paths are stored relative to the project, asset paths relative to the assets directory
    if (Util::isBundleFile(placeAssetPath)){
        ImportEntityBundleCmd* command = new ImportEntityBundleCmd(project, sceneProject->id, fs::path(placeAssetPath), terrainEntity, true);
        command->setQuiet(true);
        command->setPlacement(localPosition, rotation, scale);
        return command;
    }

    if (!Util::isModelFile(placeAssetPath)){
        return nullptr;
    }

    std::string name = fs::path(placeAssetPath).stem().string();
    if (name.empty()){
        name = "Object";
    }
    return new ModelLoadCmd(project, sceneProject->id, name, terrainEntity, localPosition, rotation, scale, placeAssetPath);
}

void editor::TerrainEditWindow::addStrokeObjectCommand(SceneProject* sceneProject, Command* command){
    CommandHandle::get(sceneProject->id)->addCommand(new TerrainObjectStrokeCmd(stroke.placementStrokeId, command));
}

bool editor::TerrainEditWindow::applyPlacement(SceneProject* sceneProject, Entity entity, const Vector3& localPoint){
    Scene* scene = sceneProject->scene;
    TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);
    const float halfSize = std::max(terrain.terrainSize, std::numeric_limits<float>::epsilon()) * 0.5f;

    std::uniform_real_distribution<float> unit(0.0f, 1.0f);

    // One attempt per event, scattered inside the brush: a click drops one, a drag lays a trail
    float offsetX = 0.0f;
    float offsetZ = 0.0f;
    if (brushShape == TerrainBrushShape::Circle){
        const float angle = unit(placementRandom) * 6.28318530718f;
        const float radius = brushSize * std::sqrt(unit(placementRandom));
        offsetX = std::cos(angle) * radius;
        offsetZ = std::sin(angle) * radius;
    }else{
        offsetX = (unit(placementRandom) * 2.0f - 1.0f) * brushSize;
        offsetZ = (unit(placementRandom) * 2.0f - 1.0f) * brushSize;
    }

    const float localX = std::clamp(localPoint.x + offsetX, -halfSize, halfSize);
    const float localZ = std::clamp(localPoint.z + offsetZ, -halfSize, halfSize);

    const float spacing = std::max(placeSpacing, MIN_PLACE_SPACING);
    const float spacingSquared = spacing * spacing;
    for (const Vector2& point : stroke.placedPoints){
        const float dx = point.x - localX;
        const float dz = point.y - localZ;
        if ((dx * dx + dz * dz) < spacingSquared){
            return false;
        }
    }

    float height = 0.0f;
    Vector3 normal(0.0f, 1.0f, 0.0f);
    scene->getSystem<MeshSystem>()->sampleTerrainSurface(terrain, localX, localZ, height, normal);

    // Same jitter the foliage scatter uses, so grass and props sit on the surface alike
    const float scaleRange = std::max(0.0f, placeMaxScale - placeMinScale);
    const Vector3 scale = Vector3(placeMinScale + unit(placementRandom) * scaleRange);
    Quaternion rotation(unit(placementRandom) * Angle::degToDefault(360.0f) * placeRotationJitter, Vector3(0.0f, 1.0f, 0.0f));

    if (placeAlignToNormal > 0.0f){
        const float slope = Angle::radToDefault(std::acos(std::clamp(normal.y, -1.0f, 1.0f)));
        const Vector3 axis = Vector3(0.0f, 1.0f, 0.0f).crossProduct(normal);
        if (axis.length() > std::numeric_limits<float>::epsilon()){
            const Quaternion tilt(slope, axis.normalized());
            rotation = Quaternion::slerp(placeAlignToNormal, Quaternion(), tilt) * rotation;
        }
    }

    const Vector3 position(localX, height, localZ);

    if (stroke.instanced){
        InstanceData instance;
        instance.position = position;
        instance.rotation = rotation;
        instance.scale = scale;

        addStrokeObjectCommand(sceneProject, new TerrainInstancePlaceCmd(project, sceneProject->id, entity, placeAssetPath, instance));

        // A host that could not be built leaves nothing behind, so the stroke drops back to entities
        if (findInstanceHost(sceneProject, entity, placeAssetPath) != NULL_ENTITY){
            stroke.placedPoints.push_back(Vector2(localX, localZ));
            return true;
        }

        stroke.instanced = false;
        instancingRejectedAsset = placeAssetPath;
        Out::warning("Cannot instance '%s', placing separate entities instead", placeAssetPath.c_str());
    }

    Command* command = makePlacementCommand(sceneProject, entity, position, rotation, scale);
    if (!command){
        return false;
    }

    // A command the history dropped placed nothing, so its spot stays open for the stroke
    const size_t before = sceneProject->entities.size();
    addStrokeObjectCommand(sceneProject, command);
    if (sceneProject->entities.size() == before){
        return false;
    }

    stroke.placedPoints.push_back(Vector2(localX, localZ));
    return true;
}

bool editor::TerrainEditWindow::applyObjectErase(SceneProject* sceneProject, Entity entity, const Vector3& localPoint){
    Scene* scene = sceneProject->scene;
    const float radiusSquared = brushSize * brushSize;

    auto underBrush = [&](float x, float z){
        const float dx = x - localPoint.x;
        const float dz = z - localPoint.z;
        if (brushShape == TerrainBrushShape::Circle){
            return (dx * dx + dz * dz) <= radiusSquared;
        }
        return std::abs(dx) <= brushSize && std::abs(dz) <= brushSize;
    };

    std::vector<Entity> targets;
    // One command per host, since each edits its own array
    std::vector<std::pair<Entity, std::vector<size_t>>> instanceTargets;

    for (Entity candidate : sceneProject->entities){
        Transform* transform = scene->findComponent<Transform>(candidate);
        if (!transform || transform->parent != entity || !isPlacedObject(scene, candidate)){
            continue;
        }

        if (InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(candidate)){
            std::vector<size_t> indices;
            for (size_t i = 0; i < instmesh->instances.size(); i++){
                const Vector3& position = instmesh->instances[i].position;
                if (underBrush(transform->position.x + position.x, transform->position.z + position.z)){
                    indices.push_back(i);
                }
            }
            if (!indices.empty()){
                instanceTargets.emplace_back(candidate, std::move(indices));
            }
            continue;
        }

        if (underBrush(transform->position.x, transform->position.z)){
            targets.push_back(candidate);
        }
    }

    if (targets.empty() && instanceTargets.empty()){
        return false;
    }

    for (const auto& hostTarget : instanceTargets){
        addStrokeObjectCommand(sceneProject, new TerrainInstanceEraseCmd(project, sceneProject->id, hostTarget.first, hostTarget.second));
    }
    if (!targets.empty()){
        addStrokeObjectCommand(sceneProject, new DeleteEntityCmd(project, sceneProject->id, targets));
    }

    // What is left is what the spacing test should see for the rest of the stroke.
    stroke.placedPoints = collectPlacedPoints(sceneProject, entity);
    return true;
}

void editor::TerrainEditWindow::clearStroke(){
    stroke = ActiveStroke();
}

bool editor::TerrainEditWindow::createMapForTarget(const TerrainMapRef& ref, int width, int height){
    SceneProject* sceneProject = getTargetSceneProject();
    if (!hasValidTarget(sceneProject)){
        return false;
    }

    TerrainComponent& terrain = sceneProject->scene->getComponent<TerrainComponent>(selectedEntity);
    ensureMapSlot(terrain, ref);
    Texture* texture = TerrainMapUtils::findTexture(terrain, ref);
    if (!texture){
        return false;
    }

    const bool forceBeforePixels = texture->getPath(0).empty() || isOwnedEditableTexturePath(texture->getPath(0), sceneProject->id, selectedEntity, ref);
    TerrainMapSnapshot before = captureSnapshot(project, *texture, forceBeforePixels);
    TerrainMapSnapshot after;
    after.empty = false;
    after.path = makeEditableTexturePath(project, sceneProject->id, selectedEntity, ref);
    after.id = after.path;
    after.minFilter = texture->getMinFilter();
    after.magFilter = texture->getMagFilter();
    after.wrapU = texture->getWrapU();
    after.wrapV = texture->getWrapV();
    after.colorFormat = expectedFormat(ref.target);
    after.channels = expectedChannels(ref.target);
    after.width = std::max(2, width);
    after.height = std::max(2, height);
    after.pixels = makeInitialMapPixels(ref.target, after.width, after.height);

    if (snapshotsEqual(before, after)){
        return false;
    }

    CommandHandle::get(sceneProject->id)->addCommandNoMerge(new TerrainTextureEditCmd(this, project, sceneProject->id, selectedEntity, ref, before, after));
    return true;
}

bool editor::TerrainEditWindow::deleteMapForTarget(const TerrainMapRef& ref){
    SceneProject* sceneProject = getTargetSceneProject();
    if (!hasValidTarget(sceneProject)){
        return false;
    }

    TerrainComponent& terrain = sceneProject->scene->getComponent<TerrainComponent>(selectedEntity);
    Texture* texture = TerrainMapUtils::findTexture(terrain, ref);
    if (!texture || texture->empty()){
        return false;
    }

    const bool forceBeforePixels = texture->getPath(0).empty() || isOwnedEditableTexturePath(texture->getPath(0), sceneProject->id, selectedEntity, ref);
    TerrainMapSnapshot before = captureSnapshot(project, *texture, forceBeforePixels);
    TerrainMapSnapshot after;

    if (snapshotsEqual(before, after)){
        return false;
    }

    CommandHandle::get(sceneProject->id)->addCommandNoMerge(new TerrainTextureEditCmd(this, project, sceneProject->id, selectedEntity, ref, before, after));
    return true;
}

// The mode switch is one undo step with the maps it has to create to be usable: the weight
// map the channels are read from and the material map naming what they address
void editor::TerrainEditWindow::setMaterialIndexMode(SceneProject* sceneProject, bool enabled){
    if (!sceneProject || !hasValidTarget(sceneProject)){
        return;
    }
    TerrainComponent& terrain = sceneProject->scene->getComponent<TerrainComponent>(selectedEntity);

    CommandHistory* history = CommandHandle::get(sceneProject->id);
    const size_t start = history->getIndex();
    history->addCommandNoMerge(new PropertyCmd<bool>(project, sceneProject->id, selectedEntity, ComponentType::TerrainComponent, "materialIndexMode", enabled));

    if (enabled){
        // Both maps share one tile grid, so whichever already exists sets the size: an id
        // texel per tile, and TERRAIN_WEIGHT_SUPERSAMPLE weight samples per tile in each
        // axis so a brush fades inside a tile and neighbours cross-fade over one tile.
        int grid = std::clamp(blendMapResolution, 2, 8192);
        const TerrainMapInfo materialInfo = !terrain.materialMap.empty() ? getTerrainMapInfo(terrain.materialMap) : TerrainMapInfo{};
        const TerrainMapInfo weightInfo = !terrain.blendMaps.empty() && !terrain.blendMaps[0].empty() ? getTerrainMapInfo(terrain.blendMaps[0]) : TerrainMapInfo{};
        const bool hasMaterialMap = materialInfo.present && materialInfo.sizeKnown && materialInfo.width > 1;
        const bool hasWeightMap = weightInfo.present && weightInfo.sizeKnown && weightInfo.width > 1;
        if (hasMaterialMap){
            grid = materialInfo.width;
        }else if (hasWeightMap){
            // An existing map was authored against this grid (a classic blend map is one
            // texel per tile), so keep its resolution instead of guessing a supersample.
            grid = weightInfo.width;
        }
        const int weightResolution = grid * TERRAIN_WEIGHT_SUPERSAMPLE;

        if (!hasWeightMap){
            createMapForTarget(TerrainMapRef(TerrainMapTarget::BlendMap, 0), weightResolution, weightResolution);
        }
        if (!hasMaterialMap){
            createMapForTarget(TerrainMapRef(TerrainMapTarget::MaterialMap), grid, grid);
        }
    }

    history->groupFrom(start);
}

bool editor::TerrainEditWindow::setFoliageLayers(const std::vector<TerrainFoliageLayer>& layers){
    SceneProject* sceneProject = getTargetSceneProject();
    if (!hasValidTarget(sceneProject)){
        return false;
    }

    CommandHandle::get(sceneProject->id)->addCommandNoMerge(new PropertyCmd<std::vector<TerrainFoliageLayer>>(
        project, sceneProject->id, selectedEntity, ComponentType::TerrainComponent, "foliageLayers", layers));
    return true;
}

template<typename T>
bool editor::TerrainEditWindow::setFoliageLayerProperty(const char* field, const T& value){
    SceneProject* sceneProject = getTargetSceneProject();
    if (!hasValidTarget(sceneProject)){
        return false;
    }

    const std::string property = "foliageLayers[" + std::to_string(selectedFoliageLayer) + "]." + field;
    CommandHandle::get(sceneProject->id)->addCommand(new PropertyCmd<T>(
        project, sceneProject->id, selectedEntity, ComponentType::TerrainComponent, property, value));
    return true;
}

void editor::TerrainEditWindow::updateFoliagePreview(){
    if (!project){
        return;
    }

    const bool editing = windowOpen && !project->isAnyScenePlaying() && hasValidTarget();
    for (SceneProject& sceneProject : project->getScenes()){
        if (!sceneProject.scene){
            continue;
        }
        const Entity preview = editing && sceneProject.id == selectedSceneId ? selectedEntity : NULL_ENTITY;
        if (sceneProject.scene->getSystem<MeshSystem>()->setFoliagePreviewEntity(preview)){
            sceneProject.needUpdateRender = true;
        }
    }
}

static bool beginTerrainProperties(const char* id){
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV)){
        return false;
    }
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, std::min(ImGui::GetFontSize() * 8.0f, ImGui::GetContentRegionAvail().x * 0.4f));
    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

static void terrainPropertyRow(const char* label, const char* tooltip = nullptr, bool child = false){
    ImGui::TableNextRow();
    if (child){
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::ColorConvertFloat4ToU32(ImGui::GetStyle().Colors[ImGuiCol_PopupBg]));
    }
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (tooltip){
        ImGui::SetItemTooltip("%s", tooltip);
    }
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-1.0f);
}

void editor::TerrainEditWindow::drawMapSettings(const TerrainMapRef& ref, const char* label, int& resolution){
    TerrainComponent& terrain = getTargetSceneProject()->scene->getComponent<TerrainComponent>(selectedEntity);
    Texture* texture = TerrainMapUtils::findTexture(terrain, ref);
    const TerrainMapInfo info = texture ? getTerrainMapInfo(*texture) : TerrainMapInfo{};
    const bool heightMap = ref.target == TerrainMapTarget::HeightMap;
    const bool materialMap = ref.target == TerrainMapTarget::MaterialMap;
    // In index mode the weight map and the material map share one tile grid: ids are one
    // texel per tile, so whichever map already exists fixes the size the other is created at
    const bool indexBlendMap = ref.target == TerrainMapTarget::BlendMap && ref.layer == 0 && terrain.materialIndexMode;
    TerrainMapInfo lockedGrid;
    bool lockGrid = false;
    if (materialMap && !terrain.materialMap.empty()){
        // Recreating the id map keeps its own tile grid
        lockedGrid = getTerrainMapInfo(terrain.materialMap);
        lockGrid = true;
    }else if (materialMap && !terrain.blendMaps.empty() && !terrain.blendMaps[0].empty()){
        // No id map yet: an existing weight map was authored against its own resolution,
        // so it becomes one sample per tile instead of assuming a supersampled grid
        lockedGrid = getTerrainMapInfo(terrain.blendMaps[0]);
        lockGrid = true;
    }else if (indexBlendMap && !terrain.materialMap.empty()){
        lockedGrid = getTerrainMapInfo(terrain.materialMap);
        if (lockedGrid.present && lockedGrid.sizeKnown){
            lockedGrid.width *= TERRAIN_WEIGHT_SUPERSAMPLE;
            lockedGrid.height *= TERRAIN_WEIGHT_SUPERSAMPLE;
        }
        lockGrid = true;
    }
    const bool sharesGrid = lockGrid && lockedGrid.present && lockedGrid.sizeKnown && lockedGrid.width > 1 && lockedGrid.height > 1;
    const ImVec2 buttonSize(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const int actionCount = (info.present ? 2 : 1) + (heightMap ? 1 : 0);

    ImGui::PushID(label);
    terrainPropertyRow(label, info.present ? "Recreate or remove this map. Map changes can be undone." : "Choose a resolution, then create a map to enable painting.");
    const float valueWidth = std::max(1.0f, ImGui::GetContentRegionAvail().x - (buttonSize.x + spacing) * actionCount);
    if (info.present){
        ImGui::BeginChild("size", ImVec2(valueWidth, buttonSize.y), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::AlignTextToFramePadding();
        if (info.sizeKnown){
            ImGui::Text("%d x %d", info.width, info.height);
        }else{
            ImGui::TextDisabled("Unknown size");
        }
        ImGui::EndChild();
        showTooltip(texture->getPath(0).empty() ? "Editable map" : texture->getPath(0).c_str());
    }else{
        if (sharesGrid){
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%d x %d", lockedGrid.width, lockedGrid.height);
            showTooltip(materialMap ? "Matches the weight map: one material id per tile" : "Matches the material map's tile grid");
        }else{
            resolution = std::clamp(resolution, 2, 8192);
            ImGui::SetNextItemWidth(valueWidth);
            UIUtils::dragInt("##resolution", &resolution, 1.0f, 2, 8192, "%d px", ImGuiSliderFlags_AlwaysClamp);
            showTooltip("New map resolution (width and height)");
        }
    }
    if (heightMap){
        ImGui::SameLine();
        if (iconButton(ICON_FA_CIRCLE_HALF_STROKE, "middle", "Start new heightmaps at middle height", heightMapStartAtMiddle, buttonSize)){
            heightMapStartAtMiddle = !heightMapStartAtMiddle;
        }
    }
    ImGui::SameLine();
    if (info.present){
        ImGui::BeginDisabled(!info.sizeKnown);
        if (iconButton(ICON_FA_ARROWS_ROTATE, "recreate", "Recreate map at its current resolution", false, buttonSize)){
            endStroke();
            if (sharesGrid){
                createMapForTarget(ref, lockedGrid.width, lockedGrid.height);
            }else{
                createMapForTarget(ref, info.width, info.height);
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (iconButton(ICON_FA_TRASH_CAN, "remove", "Remove map", false, buttonSize)){
            endStroke();
            deleteMapForTarget(ref);
        }
    }else if (iconButton(ICON_FA_PLUS, "create", "Create map", false, buttonSize)){
        endStroke();
        if (sharesGrid){
            createMapForTarget(ref, lockedGrid.width, lockedGrid.height);
        }else{
            createMapForTarget(ref, resolution, resolution);
        }
    }
    ImGui::PopID();
}

// Returns the size it drew at, which decides whether the details fit beside it
float editor::TerrainEditWindow::drawAssetThumbnail(const std::string& path, const char* id, bool selected, float scale){
    const float thumbSize = std::min(ImGui::GetFrameHeight() * scale, std::max(1.0f, ImGui::GetContentRegionAvail().x));
    int width = 0;
    int height = 0;
    ImTextureID thumbnail = Backend::getApp().getResourcesWindow()->getAssetThumbnail(path, width, height);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float rounding = ImGui::GetStyle().FrameRounding;
    const ImVec4 background = selected ? Theme::Colors::ButtonActivated : ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
    drawList->AddRectFilled(p, ImVec2(p.x + thumbSize, p.y + thumbSize), ImGui::GetColorU32(background), rounding);
    if (thumbnail && width > 0 && height > 0){
        const float fit = thumbSize / std::max(width, height);
        const ImVec2 min(p.x + (thumbSize - width * fit) * 0.5f, p.y + (thumbSize - height * fit) * 0.5f);
        Widgets::addImageRounded(drawList, thumbnail, min, ImVec2(min.x + width * fit, min.y + height * fit), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, rounding, ImDrawFlags_RoundAll);
    }else{
        const ImVec2 size = ImGui::CalcTextSize(ICON_FA_CUBE);
        drawList->AddText(ImVec2(p.x + (thumbSize - size.x) * 0.5f, p.y + (thumbSize - size.y) * 0.5f), ImGui::GetColorU32(ImGuiCol_TextDisabled), ICON_FA_CUBE);
    }
    if (selected){
        drawList->AddRect(p, ImVec2(p.x + thumbSize, p.y + thumbSize), ImGui::GetColorU32(ImGuiCol_NavHighlight), rounding, 2.0f);
    }
    ImGui::InvisibleButton(id, ImVec2(thumbSize, thumbSize));
    if (ImGui::IsItemHovered() && thumbnail){
        ImGui::BeginTooltip();
        const float scale = std::min(1.0f, ImGui::GetFontSize() * 18.0f / std::max(width, height));
        Widgets::image(thumbnail, ImVec2(width * scale, height * scale));
        ImGui::TextUnformatted(path.c_str());
        ImGui::EndTooltip();
    }
    return thumbSize;
}

// The blend map channels as a material list, so nobody has to remember which one is the rock
void editor::TerrainEditWindow::drawTextureLayers(TerrainComponent& terrain){
    SceneProject* sceneProject = getTargetSceneProject();
    const ImVec2 buttonSize(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
    const ImVec2 spacing = ImGui::GetStyle().ItemSpacing;
    const ImVec2 detailsSpacing(spacing.x * 0.5f, spacing.y * 0.5f);
    const float labelHeight = ImGui::GetTextLineHeight();
    const float previewHeight = buttonSize.y * 2.0f + spacing.y;

    // The whole vector is set at once, so assigning a layer can also grow it
    auto assignLayer = [&](int index, const fs::path& path){
        if (!path.empty() && !project->isInsideAssetsPath(path)){
            Backend::getApp().registerOutsideAssetsAlert(path.string());
            return;
        }
        endStroke();
        std::vector<TerrainSurfaceLayer> layers = terrain.surfaceLayers;
        if (index >= static_cast<int>(layers.size())){
            layers.resize(index + 1);
        }
        // Only the color changes: a PBR layer keeps the rest of its surface
        layers[index].colorTexture = path.empty() ? Texture() : Texture(project->normalizeToAssetsRelative(path).generic_string());
        setSurfaceLayers(layers);
    };

    // index is -1 for the base, whose texture belongs to the material, not the terrain
    auto layerRow = [&](const char* label, const char* tooltip, const std::string& path, int index){
        terrainPropertyRow(label, tooltip);
        ImGui::PushID(label);
        ImGui::BeginGroup();

        const float available = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        const float startY = ImGui::GetCursorPosY();
        // The highlight marks which layer is selected, not whether its brush can draw:
        // a layer whose blend map has not been created yet still has to stay selected
        // so its Blendmap row is reachable and the map can be added from there.
        const bool selected = (index < 0) ? (brushMode == TerrainBrushMode::PaintBase)
                                          : (brushMode == TerrainBrushMode::PaintLayer && selectedTextureLayer == index);
        const float thumbSize = drawAssetThumbnail(path, "##thumb", selected, previewHeight / buttonSize.y);
        // Marked on the preview, so the list shows at a glance which layers carry a surface
        if (index >= 0 && terrain.surfaceLayers[index].pbr){
            const float inset = ImGui::GetStyle().FramePadding.x * 0.5f;
            const ImVec2 thumbMax = ImGui::GetItemRectMax();
            const ImVec2 textSize = ImGui::CalcTextSize("PBR");
            const ImVec2 badgeMax(thumbMax.x - inset, thumbMax.y - inset);
            const ImVec2 badgeMin(badgeMax.x - textSize.x - inset * 2.0f, badgeMax.y - textSize.y);
            ImDrawList* drawList = ImGui::GetWindowDrawList();
            drawList->AddRectFilled(badgeMin, badgeMax, ImGui::GetColorU32(Theme::Colors::ButtonActivated), ImGui::GetStyle().FrameRounding);
            drawList->AddText(ImVec2(badgeMin.x + inset, badgeMin.y), ImGui::GetColorU32(ImGuiCol_Text), "PBR");
        }
        if (ImGui::IsItemClicked()){
            const bool wasActive = brushActive && (index < 0 ? brushMode == TerrainBrushMode::PaintBase
                                                             : (brushMode == TerrainBrushMode::PaintLayer && selectedTextureLayer == index));
            endStroke();
            brushMode = (index < 0) ? TerrainBrushMode::PaintBase : TerrainBrushMode::PaintLayer;
            if (index >= 0){
                selectedTextureLayer = index;
            }
            brushActive = !wasActive;
        }

        const char* emptyLabel = (index >= 0) ? "No texture" : "Material base color";
        const float detailsWidth = std::max(ImGui::CalcTextSize(emptyLabel).x, buttonSize.x * 3.0f + detailsSpacing.x * 2.0f);
        if (available >= thumbSize + spacing.x + detailsWidth){
            ImGui::SameLine(0.0f, spacing.x);
            const float detailsHeight = labelHeight + ((index >= 0) ? detailsSpacing.y + buttonSize.y : 0.0f);
            ImGui::SetCursorPosY(startY + std::floor(std::max(0.0f, (thumbSize - detailsHeight) * 0.5f)));
        }
        ImGui::BeginGroup();
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, detailsSpacing);
        // Give the label its own baseline and clip long filenames to the value column.
        if (ImGui::BeginChild("##texture_name", ImVec2(std::max(1.0f, ImGui::GetContentRegionAvail().x), labelHeight), ImGuiChildFlags_None,
                              ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)){
            if (path.empty()){
                ImGui::TextDisabled("%s", emptyLabel);
            }else{
                ImGui::TextUnformatted(fs::path(path).filename().string().c_str());
            }
        }
        ImGui::EndChild();
        if (!path.empty()){
            showTooltip(path.c_str());
        }
        if (index >= 0){
            if (iconButton(ICON_FA_FOLDER_OPEN, "browse", "Choose layer texture", false, buttonSize)){
                const std::string chosen = FileDialogs::openFileDialog(project->getAssetsPath().string(), FILE_DIALOG_IMAGE);
                if (!chosen.empty()){
                    assignLayer(index, chosen);
                }
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(path.empty());
            if (iconButton(ICON_FA_XMARK, "clear", "Clear layer texture", false, buttonSize)){
                assignLayer(index, {});
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::ArrowButton("##toggle_layer", expandedLayers[index] ? ImGuiDir_Up : ImGuiDir_Down)){
                expandedLayers[index] = !expandedLayers[index];
            }
            showTooltip("Layer settings");
        }
        ImGui::PopStyleVar();
        ImGui::EndGroup();
        ImGui::EndGroup();

        // An image is the layer color; a material fills every map it can
        if (index >= 0 && ImGui::BeginDragDropTarget()){
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("resource_files")){
                const std::vector<std::string> dropped = Util::getStringsFromPayload(payload);
                if (!dropped.empty() && Util::isImageFile(dropped[0])){
                    assignLayer(index, dropped[0]);
                }else if (!dropped.empty() && Util::isMaterialFile(dropped[0])){
                    applyLayerMaterial(terrain, index, dropped[0]);
                }
            }
            ImGui::EndDragDropTarget();
        }
        if (index >= 0 && expandedLayers[index]){
            drawLayerSurface(terrain, index);
        }
        ImGui::PopID();
    };

    std::string basePath;
    if (MeshComponent* mesh = sceneProject->scene->findComponent<MeshComponent>(selectedEntity)){
        if (mesh->numSubmeshes > 0){
            basePath = mesh->submeshes[0].material.baseColorTexture.getPath(0);
        }
    }

    const bool indexed = terrain.materialIndexMode;
    layerRow("Base", indexed ? "The material's base color. Painting it clears the weight map's three slots and lets the base back in." : "The material's base color. Painting it clears the blend map the selected layer sits on.", basePath, -1);

    // The renderer samples this many, so the list never offers an entry that cannot paint
    const int layerLimit = getTerrainLayerLimit(terrain);
    const int layerCount = std::min(static_cast<int>(terrain.surfaceLayers.size()), layerLimit);
    for (int i = 0; i < layerCount; i++){
        const std::string label = (indexed ? "Material " : "Layer ") + std::to_string(i + 1);
        layerRow(label.c_str(), indexed ? "Click to paint this material. Tiles name their materials through the material map."
                                        : "Click to paint this layer. Every three layers share a blend map.",
                 terrain.surfaceLayers[i].colorTexture.getPath(0), i);
    }

    terrainPropertyRow(indexed ? "Materials" : "Layers", indexed ? "Up to 64 materials, three ids per tile." : "Up to nine, three per blend map.");
    const ImVec2 commandSize = commandButtonSize();
    ImGui::BeginDisabled(layerCount >= layerLimit);
    if (iconButton(ICON_FA_PLUS, "add_texture_layer", indexed ? "Add material" : "Add texture layer", false, commandSize)){
        endStroke();
        std::vector<TerrainSurfaceLayer> layers = terrain.surfaceLayers;
        layers.resize(layers.size() + 1);
        setSurfaceLayers(layers);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    // In index mode the material map stores absolute ids, so only the last entry may go; and
    // while entries from the other mode are hidden above the current limit, moving the vector
    // would silently repoint tiles, so the list waits until the mode shows them again
    ImGui::BeginDisabled(layerCount == 0 || terrain.surfaceLayers.size() > (size_t)layerLimit);
    if (iconButton(ICON_FA_TRASH_CAN, "remove_texture_layer", indexed ? "Remove the last material" : "Remove the last texture layer", false, commandSize)){
        endStroke();
        std::vector<TerrainSurfaceLayer> layers = terrain.surfaceLayers;
        layers.pop_back();
        setSurfaceLayers(layers);
        selectedTextureLayer = std::clamp(selectedTextureLayer, 0, std::max(0, static_cast<int>(layers.size()) - 1));
    }
    ImGui::EndDisabled();
}

// Merging is for values dragged in the UI, so one drag is one undo step
bool editor::TerrainEditWindow::setSurfaceLayers(const std::vector<TerrainSurfaceLayer>& layers, bool merge){
    SceneProject* sceneProject = getTargetSceneProject();
    if (!sceneProject){
        return false;
    }
    auto* command = new PropertyCmd<std::vector<TerrainSurfaceLayer>>(
        project, sceneProject->id, selectedEntity, ComponentType::TerrainComponent, "surfaceLayers", layers);
    if (merge){
        CommandHandle::get(sceneProject->id)->addCommand(command);
    }else{
        CommandHandle::get(sceneProject->id)->addCommandNoMerge(command);
    }
    return true;
}

// A material is copied into the layer, not linked: the asset system has no way to keep a
// live reference here, and the layer only renders part of what a material can hold.
void editor::TerrainEditWindow::applyLayerMaterial(TerrainComponent& terrain, int index, const std::string& materialPath){
    if (index < 0){
        return;
    }

    Material material;
    try{
        material = Stream::decodeMaterial(TextEncoding::loadYamlFile(project->getProjectPath() / materialPath));
    }catch (const std::exception& e){
        Out::error("Failed to read material '%s': %s", materialPath.c_str(), e.what());
        return;
    }

    endStroke();
    std::vector<TerrainSurfaceLayer> layers = terrain.surfaceLayers;
    if (index >= static_cast<int>(layers.size())){
        layers.resize(index + 1);
    }

    layers[index] = terrainLayerFromMaterial(material, layers[index]);
    setSurfaceLayers(layers);

    if (!material.emissiveTexture.empty() || material.emissiveFactor != Vector3(0, 0, 0)){
        Out::info("Terrain layers do not render emission, so it was left out of layer %d", index + 1);
    }
}

// The layer's own settings, as rows of the layer list. A color layer shows only what it
// can use; the rest appears once it is a PBR layer.
void editor::TerrainEditWindow::drawLayerSurface(TerrainComponent& terrain, int index){
    if (index < 0 || index >= static_cast<int>(terrain.surfaceLayers.size())){
        return;
    }

    const TerrainSurfaceLayer& layer = terrain.surfaceLayers[index];
    const ImVec2 buttonSize(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
    const float spacing = ImGui::GetStyle().ItemSpacing.x;

    auto edit = [&](const std::function<void(TerrainSurfaceLayer&)>& change, bool merge = false){
        endStroke();
        std::vector<TerrainSurfaceLayer> layers = terrain.surfaceLayers;
        change(layers[index]);
        setSurfaceLayers(layers, merge);
    };

    auto assignMap = [&](Texture TerrainSurfaceLayer::*map, const std::string& file){
        if (!project->isInsideAssetsPath(file)){
            Backend::getApp().registerOutsideAssetsAlert(file);
            return;
        }
        const std::string relative = project->normalizeToAssetsRelative(file).generic_string();
        edit([&](TerrainSurfaceLayer& target){ target.*map = Texture(relative); });
    };

    auto mapRow = [&](const char* label, const char* tooltip, Texture TerrainSurfaceLayer::*map){
        terrainPropertyRow(label, tooltip, true);
        ImGui::PushID(label);
        const std::string path = (layer.*map).getPath(0);
        const float fieldWidth = std::max(1.0f, ImGui::GetContentRegionAvail().x - (buttonSize.x + spacing) * 2.0f);

        // Read-only field rather than plain text: it lines up with the buttons beside it
        // and clips a long file name on its own
        char name[256];
        snprintf(name, sizeof(name), "%s", path.empty() ? "" : fs::path(path).filename().string().c_str());
        ImGui::SetNextItemWidth(fieldWidth);
        ImGui::InputTextWithHint("##map", "None", name, sizeof(name), ImGuiInputTextFlags_ReadOnly);
        if (!path.empty()){
            showTooltip(path.c_str());
        }
        if (ImGui::BeginDragDropTarget()){
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("resource_files")){
                const std::vector<std::string> dropped = Util::getStringsFromPayload(payload);
                if (!dropped.empty() && Util::isImageFile(dropped[0])){
                    assignMap(map, dropped[0]);
                }
            }
            ImGui::EndDragDropTarget();
        }

        ImGui::SameLine();
        if (iconButton(ICON_FA_FOLDER_OPEN, "browse", "Choose map", false, buttonSize)){
            const std::string chosen = FileDialogs::openFileDialog(project->getAssetsPath().string(), FILE_DIALOG_IMAGE);
            if (!chosen.empty()){
                assignMap(map, chosen);
            }
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(path.empty());
        if (iconButton(ICON_FA_XMARK, "clear", "Clear map", false, buttonSize)){
            edit([&](TerrainSurfaceLayer& target){ target.*map = Texture(); });
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    };

    auto factorRow = [&](const char* label, const char* tooltip, float TerrainSurfaceLayer::*factor, float maxValue){
        terrainPropertyRow(label, tooltip, true);
        ImGui::PushID(label);
        float value = layer.*factor;
        if (UIUtils::sliderFloat("##factor", &value, 0.0f, maxValue, "%.3f", ImGuiSliderFlags_AlwaysClamp)){
            edit([&](TerrainSurfaceLayer& target){ target.*factor = value; }, true);
        }
        ImGui::PopID();
    };

    terrainPropertyRow("Enable PBR", "Off blends only this layer's color and leaves the rest to the terrain material. On gives the layer its own normal, roughness, metallic and occlusion.", true);
    bool pbr = layer.pbr;
    if (ImGui::Checkbox("##pbr", &pbr)){
        edit([&](TerrainSurfaceLayer& target){ target.pbr = pbr; });
    }

    terrainPropertyRow("Material", "Fill this layer from a material file. Emission and transparency are not copied.", true);
    if (ImGui::Button(ICON_FA_FILE_IMPORT " Copy from material", ImVec2(-1, 0))){
        const std::string chosen = FileDialogs::openFileDialog(project->getProjectPath().string(), FILE_DIALOG_MATERIAL);
        if (!chosen.empty()){
            std::error_code ec;
            const fs::path relative = fs::relative(chosen, project->getProjectPath(), ec);
            if (!ec){
                applyLayerMaterial(terrain, index, relative.lexically_normal().generic_string());
            }
        }
    }

    // Tiling rides on every layer, so only the maps below wait for the PBR surface.
    // Index mode applies tint to color-only materials too, so they show it as well.
    if (layer.pbr || terrain.materialIndexMode){
        terrainPropertyRow("Tint", "Multiplies the layer color", true);
        Vector4 tint = Color::linearTosRGB(layer.colorFactor);
        if (ImGui::ColorEdit4("##tint", &tint.x, UIUtils::colorSwatchFlags)){
            const Vector4 linear = Color::sRGBToLinear(tint);
            edit([&](TerrainSurfaceLayer& target){ target.colorFactor = linear; }, true);
        }
    }

    if (layer.pbr){
        mapRow("Normal", "Tangent-space normal map, projected with the layer", &TerrainSurfaceLayer::normalTexture);
        factorRow("Normal Strength", "How far the normal map tilts the surface", &TerrainSurfaceLayer::normalStrength, 2.0f);
        mapRow("Roughness", "Read from green, or from the only channel of a grayscale map", &TerrainSurfaceLayer::roughnessTexture);
        factorRow("Roughness Factor", "Multiplies the roughness map", &TerrainSurfaceLayer::roughnessFactor, 1.0f);
        mapRow("Metallic", "Read from blue, or from the only channel of a grayscale map", &TerrainSurfaceLayer::metallicTexture);
        factorRow("Metallic Factor", "Multiplies the metallic map", &TerrainSurfaceLayer::metallicFactor, 1.0f);
        mapRow("Occlusion", "Read from red. White is unoccluded", &TerrainSurfaceLayer::occlusionTexture);
        factorRow("Occlusion Strength", "How far the occlusion map darkens ambient light", &TerrainSurfaceLayer::occlusionStrength, 1.0f);
        mapRow("Height", "Biases the blend toward this layer where it is taller. It never moves geometry", &TerrainSurfaceLayer::heightTexture);
    }

    terrainPropertyRow("UV Scale", "Multiplies the shared detail tiling for this layer alone", true);
    Vector2 uvScale = layer.uvScale;
    if (UIUtils::dragFloat2("##uv_scale", &uvScale.x, 0.01f)){
        edit([&](TerrainSurfaceLayer& target){ target.uvScale = uvScale; }, true);
    }

    terrainPropertyRow("UV Offset", "Shifts this layer inside its tile", true);
    Vector2 uvOffset = layer.uvOffset;
    if (UIUtils::dragFloat2("##uv_offset", &uvOffset.x, 0.01f)){
        edit([&](TerrainSurfaceLayer& target){ target.uvOffset = uvOffset; }, true);
    }
}

void editor::TerrainEditWindow::drawFoliageShader(const TerrainFoliageLayer& layer){
    terrainPropertyRow("Shader", "Mesh shader file of the instances. Without one, a layer that sways uses the engine's wind shader.");
    SceneProject* sceneProject = getTargetSceneProject();
    if (!sceneProject){
        return;
    }
    Scene* scene = sceneProject->scene;
    const std::string shader = getFoliageLayerShader(layer);
    const bool sways = layer.shader.empty() && !shader.empty();
    auto setShader = [&](const std::string& path){
        endStroke();
        const std::string property = "foliageLayers[" + std::to_string(selectedFoliageLayer) + "].shader";
        CommandHandle::get(sceneProject->id)->addCommandNoMerge(new PropertyCmd<std::string>(
            project, sceneProject->id, selectedEntity, ComponentType::TerrainComponent, property, path));
    };
    const std::string name = layer.meshPath.empty() ? "Foliage" : fs::path(layer.meshPath).stem().string();
    Backend::getApp().getPropertiesWindow()->drawShaderFileRow(ShaderType::MESH, layer.shader, name, setShader, "foliage_shader",
        sways ? shader : scene->getDefaultCustomShader(ShaderType::MESH), sways ? "wind sway" : "scene default");

    // a failed shader draws the instances with the built-in
    for (Entity chunk : scene->getSystem<MeshSystem>()->getFoliageEntities(selectedEntity)){
        const MeshComponent* mesh = scene->findComponent<MeshComponent>(chunk);
        if (mesh && mesh->numSubmeshes > 0 && mesh->submeshes[0].material.shader == shader &&
                Catalog::isCustomShaderBuildFailed(scene, chunk, ComponentType::MeshComponent)){
            terrainPropertyRow("");
            ImGui::TextDisabled("Shader failed to build");
            break;
        }
    }
}

void editor::TerrainEditWindow::drawFoliageMesh(const TerrainFoliageLayer& layer){
    terrainPropertyRow("Mesh", "Choose a model or drag one from Resources.");
    ImGui::BeginGroup();
    const float available = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float startY = ImGui::GetCursorPosY();
    const float thumbSize = drawAssetThumbnail(layer.meshPath, "##foliage_preview");
    if (available > thumbSize + ImGui::GetFrameHeight() * 4.0f){
        ImGui::SameLine();
        const float detailsHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y + ImGui::GetFrameHeight();
        ImGui::SetCursorPosY(startY + std::max(0.0f, (thumbSize - detailsHeight) * 0.5f));
    }
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
    if (layer.meshPath.empty()){
        ImGui::TextDisabled("No mesh selected");
    }else{
        ImGui::TextUnformatted(fs::path(layer.meshPath).filename().string().c_str());
        showTooltip(layer.meshPath.c_str());
    }
    ImGui::PopTextWrapPos();

    auto assignMesh = [&](const fs::path& path){
        if (!path.empty() && !project->isInsideAssetsPath(path)){
            Backend::getApp().registerOutsideAssetsAlert(path.string());
            return;
        }

        endStroke();
        SceneProject* sceneProject = getTargetSceneProject();
        const std::string property = "foliageLayers[" + std::to_string(selectedFoliageLayer) + "].meshPath";
        const std::string meshPath = path.empty() ? std::string() : project->normalizeToAssetsRelative(path).generic_string();
        // An FBX loads from its import, created here the first time
        if (!project->prepareModelFile(meshPath)){
            return;
        }
        CommandHandle::get(sceneProject->id)->addCommandNoMerge(new PropertyCmd<std::string>(
            project, sceneProject->id, selectedEntity, ComponentType::TerrainComponent, property, meshPath));
    };
    const ImVec2 buttonSize(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
    if (iconButton(ICON_FA_FOLDER_OPEN, "browse_foliage_mesh", "Choose foliage mesh", false, buttonSize)){
        const std::string path = FileDialogs::openFileDialog(project->getAssetsPath().string(), FILE_DIALOG_MODEL);
        if (!path.empty()){
            assignMesh(path);
        }
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(layer.meshPath.empty());
    if (iconButton(ICON_FA_XMARK, "clear_foliage_mesh", "Clear foliage mesh", false, buttonSize)){
        assignMesh({});
    }
    ImGui::EndDisabled();
    ImGui::EndGroup();
    ImGui::EndGroup();
    if (ImGui::BeginDragDropTarget()){
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("resource_files")){
            const std::vector<std::string> dropped = Util::getStringsFromPayload(payload);
            if (!dropped.empty() && Util::isModelFile(dropped[0])){
                assignMesh(dropped[0]);
            }
        }
        ImGui::EndDragDropTarget();
    }
}

void editor::TerrainEditWindow::setBrushMask(const std::string& path){
    endStroke();
    brushMaskPath = path;
    brushMaskLoadedPath.clear();
    brushMaskPixels.clear();
    brushMaskWidth = 0;
    brushMaskHeight = 0;
}

// Decoded once per path: the brush reads a plain float field, whatever the file was.
bool editor::TerrainEditWindow::loadBrushMask(){
    if (brushMaskPath.empty()){
        return false;
    }
    if (brushMaskLoadedPath == brushMaskPath){
        return !brushMaskPixels.empty();
    }

    brushMaskLoadedPath = brushMaskPath;
    brushMaskPixels.clear();
    brushMaskWidth = 0;
    brushMaskHeight = 0;

    TextureData data;
    if (!loadTerrainTextureDataFromPath(project, brushMaskPath, data)){
        Out::error("Could not load brush mask '%s'", brushMaskPath.c_str());
        return false;
    }

    const unsigned char* pixels = static_cast<const unsigned char*>(data.getData());
    const int channels = data.getChannels();
    const int bytesPerChannel = TextureData::getBytesPerChannel(data.getColorFormat());
    brushMaskWidth = data.getWidth();
    brushMaskHeight = data.getHeight();
    brushMaskPixels.resize(static_cast<size_t>(brushMaskWidth) * static_cast<size_t>(brushMaskHeight));
    for (size_t i = 0; i < brushMaskPixels.size(); i++){
        brushMaskPixels[i] = decodeHeightTexel(pixels, i, channels, bytesPerChannel);
    }

    return true;
}

float editor::TerrainEditWindow::sampleBrushMask(float localX, float localY) const{
    if (brushMaskPixels.empty() || brushMaskWidth <= 0 || brushMaskHeight <= 0){
        return 0.0f;
    }

    if (std::abs(brushRotation) > std::numeric_limits<float>::epsilon()){
        const float angle = Angle::degToRad(brushRotation);
        const float cosine = std::cos(angle);
        const float sine = std::sin(angle);
        const float rotatedX = localX * cosine - localY * sine;
        localY = localX * sine + localY * cosine;
        localX = rotatedX;
    }

    const float texelX = std::clamp((localX * 0.5f + 0.5f), 0.0f, 1.0f) * static_cast<float>(brushMaskWidth - 1);
    const float texelY = std::clamp((localY * 0.5f + 0.5f), 0.0f, 1.0f) * static_cast<float>(brushMaskHeight - 1);
    const int lowerX = std::clamp(static_cast<int>(std::floor(texelX)), 0, brushMaskWidth - 1);
    const int lowerY = std::clamp(static_cast<int>(std::floor(texelY)), 0, brushMaskHeight - 1);
    const int upperX = std::min(lowerX + 1, brushMaskWidth - 1);
    const int upperY = std::min(lowerY + 1, brushMaskHeight - 1);
    const float blendX = texelX - static_cast<float>(lowerX);
    const float blendY = texelY - static_cast<float>(lowerY);

    auto texel = [&](int x, int y){
        return brushMaskPixels[static_cast<size_t>(y) * static_cast<size_t>(brushMaskWidth) + static_cast<size_t>(x)];
    };

    const float lower = texel(lowerX, lowerY) + (texel(upperX, lowerY) - texel(lowerX, lowerY)) * blendX;
    const float upper = texel(lowerX, upperY) + (texel(upperX, upperY) - texel(lowerX, upperY)) * blendX;
    return lower + (upper - lower) * blendY;
}

void editor::TerrainEditWindow::drawBrushMask(){
    terrainPropertyRow("Mask", "Grayscale texture shaping the brush, and the relief the Stamp brush lays down. Drag one from Resources.");
    ImGui::BeginGroup();
    const float available = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float startY = ImGui::GetCursorPosY();
    const float thumbSize = drawAssetThumbnail(brushMaskPath, "##brush_mask_preview");
    if (available > thumbSize + ImGui::GetFrameHeight() * 4.0f){
        ImGui::SameLine();
        const float detailsHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y + ImGui::GetFrameHeight();
        ImGui::SetCursorPosY(startY + std::max(0.0f, (thumbSize - detailsHeight) * 0.5f));
    }
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
    if (brushMaskPath.empty()){
        ImGui::TextDisabled("No mask");
    }else{
        ImGui::TextUnformatted(fs::path(brushMaskPath).filename().string().c_str());
        showTooltip(brushMaskPath.c_str());
    }
    ImGui::PopTextWrapPos();

    auto assignMask = [&](const fs::path& path){
        if (path.empty()){
            setBrushMask({});
            return;
        }
        if (!project->isInsideAssetsPath(path)){
            Backend::getApp().registerOutsideAssetsAlert(path.string());
            return;
        }
        setBrushMask(project->normalizeToAssetsRelative(path).generic_string());
    };

    const ImVec2 buttonSize(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
    if (iconButton(ICON_FA_FOLDER_OPEN, "browse_brush_mask", "Choose brush mask", false, buttonSize)){
        const std::string path = FileDialogs::openFileDialog(project->getAssetsPath().string(), FILE_DIALOG_IMAGE);
        if (!path.empty()){
            assignMask(path);
        }
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(brushMaskPath.empty());
    if (iconButton(ICON_FA_XMARK, "clear_brush_mask", "Clear brush mask", false, buttonSize)){
        assignMask({});
    }
    ImGui::EndDisabled();
    ImGui::EndGroup();
    ImGui::EndGroup();
    if (ImGui::BeginDragDropTarget()){
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("resource_files")){
            const std::vector<std::string> dropped = Util::getStringsFromPayload(payload);
            if (!dropped.empty() && Util::isImageFile(dropped[0])){
                assignMask(dropped[0]);
            }
        }
        ImGui::EndDragDropTarget();
    }
}

void editor::TerrainEditWindow::drawPlacementAsset(){
    terrainPropertyRow("Asset", "Model or entity bundle the placement brush drops. Drag one from Resources.");
    ImGui::BeginGroup();
    const float available = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float startY = ImGui::GetCursorPosY();
    const float thumbSize = drawAssetThumbnail(placeAssetPath, "##place_preview");
    if (available > thumbSize + ImGui::GetFrameHeight() * 4.0f){
        ImGui::SameLine();
        const float detailsHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y + ImGui::GetFrameHeight();
        ImGui::SetCursorPosY(startY + std::max(0.0f, (thumbSize - detailsHeight) * 0.5f));
    }
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
    if (placeAssetPath.empty()){
        ImGui::TextDisabled("No asset selected");
    }else{
        ImGui::TextUnformatted(fs::path(placeAssetPath).filename().string().c_str());
        showTooltip(placeAssetPath.c_str());
    }
    ImGui::PopTextWrapPos();

    // Bundles are stored relative to the project, models relative to the assets directory
    auto assignAsset = [&](const fs::path& path){
        endStroke();
        instancingRejectedAsset.clear();
        if (path.empty()){
            placeAssetPath.clear();
            return;
        }
        if (Util::isBundleFile(path.string())){
            std::error_code ec;
            const fs::path relative = fs::relative(path, project->getProjectPath(), ec);
            if (ec || relative.empty() || *relative.begin() == ".."){
                Backend::getApp().registerOutsideAssetsAlert(path.string());
                return;
            }
            placeAssetPath = relative.generic_string();
            return;
        }
        if (!project->isInsideAssetsPath(path)){
            Backend::getApp().registerOutsideAssetsAlert(path.string());
            return;
        }
        const std::string assetPath = project->normalizeToAssetsRelative(path).generic_string();
        if (project->prepareModelFile(assetPath)){
            placeAssetPath = assetPath;
        }
    };

    const ImVec2 buttonSize(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
    if (iconButton(ICON_FA_FOLDER_OPEN, "browse_place_asset", "Choose model or bundle", false, buttonSize)){
        const std::string path = FileDialogs::openFileDialog(project->getAssetsPath().string(), FILE_DIALOG_MODEL | FILE_DIALOG_BUNDLE);
        if (!path.empty()){
            assignAsset(path);
        }
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(placeAssetPath.empty());
    if (iconButton(ICON_FA_XMARK, "clear_place_asset", "Clear placement asset", false, buttonSize)){
        assignAsset({});
    }
    ImGui::EndDisabled();
    ImGui::EndGroup();
    ImGui::EndGroup();
    if (ImGui::BeginDragDropTarget()){
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("resource_files")){
            const std::vector<std::string> dropped = Util::getStringsFromPayload(payload);
            if (!dropped.empty() && (Util::isModelFile(dropped[0]) || Util::isBundleFile(dropped[0]))){
                assignAsset(dropped[0]);
            }
        }
        ImGui::EndDragDropTarget();
    }
}

void editor::TerrainEditWindow::show(){
    if (windowOpen){
        updateTargetFromSelection();
    }
    updateFoliagePreview();
    if (!windowOpen){
        return;
    }
    if (!settingsLoaded){
        loadSettings();
    }

    ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 27.0f, ImGui::GetFontSize() * 44.0f), ImGuiCond_FirstUseEver);
    if (focusRequested){
        ImGui::SetNextWindowFocus();
        focusRequested = false;
    }
    if (!ImGui::Begin(WINDOW_NAME, &windowOpen)){
        ImGui::End();
        if (!windowOpen){
            setOpen(false);
        }
        return;
    }

    SceneProject* sceneProject = getTargetSceneProject();
    if (!hasValidTarget(sceneProject)){
        // a save only pauses the brush
        const bool saving = sceneProject && sceneProject->playState == ScenePlayState::SAVING;
        if (!saving){
            brushActive = false;
        }
        endStroke();
        ImGui::TextWrapped("%s", saving ? "Saving the scene..." : project->isAnyScenePlaying() ? "Stop the scene to edit terrain." : "Select a terrain in the scene to sculpt, paint, or edit foliage.");
        ImGui::End();
        if (!windowOpen){
            setOpen(false);
        }
        return;
    }

    TerrainComponent& terrain = sceneProject->scene->getComponent<TerrainComponent>(selectedEntity);
    ImGui::TextWrapped(ICON_FA_MOUNTAIN "  %s", sceneProject->scene->getEntityName(selectedEntity).c_str());
    ImGui::Spacing();
    const int layerCount = static_cast<int>(terrain.foliageLayers.size());
    selectedFoliageLayer = std::clamp(selectedFoliageLayer, 0, std::max(0, layerCount - 1));
    const int textureLayerLimit = getTerrainLayerLimit(terrain);
    const int selectableTextureLayers = std::min(static_cast<int>(terrain.surfaceLayers.size()), textureLayerLimit);
    selectedTextureLayer = std::clamp(selectedTextureLayer, 0, std::max(0, selectableTextureLayers - 1));
    const ImVec2 buttonSize(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
    const ImVec2 commandSize = commandButtonSize();
    const float spacing = ImGui::GetStyle().ItemSpacing.x;

    auto brushButton = [&](TerrainBrushMode mode, const char* icon, const char* id, const char* tooltip){
        const bool selected = brushActive && brushMode == mode;
        if (iconButton(icon, id, tooltip, selected, commandSize)){
            endStroke();
            brushMode = mode;
            brushActive = !selected;
        }
    };

    if (ImGui::CollapsingHeader("Sculpt", ImGuiTreeNodeFlags_DefaultOpen) && beginTerrainProperties("sculpt_properties")){
        drawMapSettings(TerrainMapTarget::HeightMap, "Heightmap", heightMapResolution);
        terrainPropertyRow("Brushes");
        ImGui::BeginDisabled(terrain.heightMap.empty());
        brushButton(TerrainBrushMode::Raise, ICON_FA_ARROW_UP, "terrain_raise", "Raise terrain (Ctrl lowers, Shift smooths)");
        ImGui::SameLine();
        brushButton(TerrainBrushMode::Lower, ICON_FA_ARROW_DOWN, "terrain_lower", "Lower terrain (Ctrl raises, Shift smooths)");
        ImGui::SameLine();
        brushButton(TerrainBrushMode::Smooth, ICON_FA_WATER, "terrain_smooth", "Smooth terrain");
        ImGui::SameLine();
        brushButton(TerrainBrushMode::Flatten, ICON_FA_GRIP_LINES, "terrain_flatten", "Flatten terrain (Shift smooths)");

        brushButton(TerrainBrushMode::Sharpen, ICON_FA_CHART_LINE, "terrain_sharpen", "Sharpen terrain, pulling ridges back out of a smoothed surface");
        ImGui::SameLine();
        brushButton(TerrainBrushMode::Noise, ICON_FA_HILL_ROCKSLIDE, "terrain_noise", "Break up the surface with fractal noise");
        ImGui::SameLine();
        brushButton(TerrainBrushMode::Terrace, ICON_FA_STAIRS, "terrain_terrace", "Step the terrain into flat terraces");
        ImGui::SameLine();
        ImGui::BeginDisabled(brushMaskPath.empty());
        brushButton(TerrainBrushMode::Stamp, ICON_FA_STAMP, "terrain_stamp", "Stamp the brush mask into the terrain as relief");
        ImGui::EndDisabled();
        ImGui::SameLine();
        brushButton(TerrainBrushMode::Erode, ICON_FA_DROPLET, "terrain_erode", "Erode with water and slope, cutting channels and settling scree");
        ImGui::SameLine();
        brushButton(TerrainBrushMode::Ramp, ICON_FA_ROAD, "terrain_ramp", "Drag a ramp between the height where the stroke starts and where it ends");
        ImGui::EndDisabled();
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader("Texture Paint", ImGuiTreeNodeFlags_DefaultOpen) && beginTerrainProperties("texture_paint_properties")){
        const bool indexMode = terrain.materialIndexMode;
        terrainPropertyRow("Index mode", "On: one weight map and one material map, and every tile names up to three materials of the library (up to 64). Off: the classic nine layers, three per blend map.");
        bool indexed = indexMode;
        if (ImGui::Checkbox("##index_mode", &indexed)){
            endStroke();
            setMaterialIndexMode(sceneProject, indexed);
        }
        const int blendMapIndex = indexMode ? 0 : selectedTextureLayer / 3;
        drawMapSettings(TerrainMapRef(TerrainMapTarget::BlendMap, blendMapIndex), indexMode ? "Weight map" : "Blendmap", blendMapResolution);
        if (indexMode){
            drawMapSettings(TerrainMapRef(TerrainMapTarget::MaterialMap), "Material map", blendMapResolution);
        }
        const bool blendMapReady = blendMapIndex < static_cast<int>(terrain.blendMaps.size()) &&
                                   !terrain.blendMaps[blendMapIndex].empty();
        const bool materialMapReady = !indexMode || !terrain.materialMap.empty();
        // The list itself stays enabled: choosing a layer (and setting its texture) has
        // to work before its blend map exists, otherwise a fresh classic terrain or one
        // switched from index mode cannot reach the layers on the missing maps. What
        // needs the maps is painting, and the brush controls test that on their own.
        drawTextureLayers(terrain);
        terrainPropertyRow("Normalize", indexMode ? "Index mode always keeps the three slot weights summing to one: the painted slot takes its coverage and the other two share the remainder."
                                                  : "Fade the other layers sharing this blend map. Layers on the other maps keep their weight.");
        // Index weights are shares of one tile, so they are normalized by definition
        ImGui::BeginDisabled(!blendMapReady || !materialMapReady || indexMode || brushMode == TerrainBrushMode::PaintBase);
        ImGui::Checkbox("##normalize_blend", &normalizeBlendPaint);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader("Foliage", ImGuiTreeNodeFlags_DefaultOpen) && beginTerrainProperties("foliage_properties")){
        terrainPropertyRow("Layer");
        auto layerLabel = [&](int index){
            const std::string& path = terrain.foliageLayers[index].meshPath;
            return std::to_string(index + 1) + "  " + (path.empty() ? "Empty layer" : fs::path(path).stem().string());
        };
        const std::string preview = layerCount ? layerLabel(selectedFoliageLayer) : "No layers";
        ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - (buttonSize.x + spacing) * 2.0f));
        ImGui::BeginDisabled(layerCount == 0);
        if (ImGui::BeginCombo("##foliage_layer", preview.c_str())){
            for (int i = 0; i < layerCount; ++i){
                const bool selected = i == selectedFoliageLayer;
                if (ImGui::Selectable(layerLabel(i).c_str(), selected)){
                    endStroke();
                    selectedFoliageLayer = i;
                }
                if (selected){
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        bool layersChanged = false;
        ImGui::SameLine();
        if (iconButton(ICON_FA_PLUS, "add_foliage_layer", "Add foliage layer", false, buttonSize)){
            endStroke();
            std::vector<TerrainFoliageLayer> layers = terrain.foliageLayers;
            layers.emplace_back();
            if (setFoliageLayers(layers)){
                selectedFoliageLayer = static_cast<int>(layers.size()) - 1;
                layersChanged = true;
            }
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(layerCount == 0 || layersChanged);
        if (iconButton(ICON_FA_TRASH_CAN, "remove_foliage_layer", "Remove foliage layer", false, buttonSize)){
            endStroke();
            std::vector<TerrainFoliageLayer> layers = terrain.foliageLayers;
            layers.erase(layers.begin() + selectedFoliageLayer);
            layersChanged = setFoliageLayers(layers);
            if (layersChanged){
                brushActive = false;
            }
        }
        ImGui::EndDisabled();

        if (layerCount > 0 && !layersChanged){
            TerrainFoliageLayer layer = terrain.foliageLayers[selectedFoliageLayer];
            drawFoliageMesh(layer);
            drawFoliageShader(layer);
            drawMapSettings(TerrainMapRef(TerrainMapTarget::DensityMap, selectedFoliageLayer), "Density map", densityMapResolution);
            terrainPropertyRow("Paint");
            ImGui::BeginDisabled(terrain.foliageLayers[selectedFoliageLayer].densityMap.empty());
            brushButton(TerrainBrushMode::PaintDensity, ICON_FA_BRUSH, "terrain_paint_density", "Paint foliage density (Ctrl erases)");
            ImGui::SameLine();
            brushButton(TerrainBrushMode::EraseDensity, ICON_FA_ERASER, "terrain_erase_density", "Erase foliage density (Ctrl paints)");
            ImGui::EndDisabled();

            terrainPropertyRow("Density", "Instances per square world unit at full painted density.");
            if (UIUtils::dragFloat("##foliage_density", &layer.density, 0.05f, 0.0f, 20.0f)){
                setFoliageLayerProperty("density", std::max(0.0f, layer.density));
            }
            const TerrainFoliageLayer& currentLayer = terrain.foliageLayers[selectedFoliageLayer];
            terrainPropertyRow("Scale range", "Minimum and maximum random scale per instance.");
            if (UIUtils::dragFloatRange2("##foliage_scale", &layer.minScale, &layer.maxScale, 0.01f, 0.01f, 20.0f)){
                layer.minScale = std::max(0.01f, layer.minScale);
                layer.maxScale = std::max(layer.minScale, layer.maxScale);
                if (layer.minScale != currentLayer.minScale){
                    setFoliageLayerProperty("minScale", layer.minScale);
                }
                if (layer.maxScale != currentLayer.maxScale){
                    setFoliageLayerProperty("maxScale", layer.maxScale);
                }
            }
            terrainPropertyRow("Slope range", "Allowed ground slope in degrees, from flat (0) to vertical (90).");
            if (UIUtils::dragFloatRange2("##foliage_slope", &layer.minSlope, &layer.maxSlope, 0.5f, 0.0f, 90.0f, "%.0f deg", "%.0f deg", ImGuiSliderFlags_AlwaysClamp)){
                if (layer.minSlope != currentLayer.minSlope){
                    setFoliageLayerProperty("minSlope", layer.minSlope);
                }
                if (layer.maxSlope != currentLayer.maxSlope){
                    setFoliageLayerProperty("maxSlope", layer.maxSlope);
                }
            }
            terrainPropertyRow("Height range", "Allowed ground height, from the terrain base (0) to its max height (1).");
            if (UIUtils::dragFloatRange2("##foliage_height", &layer.minHeight, &layer.maxHeight, 0.01f, 0.0f, 1.0f, "%.3f", nullptr, ImGuiSliderFlags_AlwaysClamp)){
                if (layer.minHeight != currentLayer.minHeight){
                    setFoliageLayerProperty("minHeight", layer.minHeight);
                }
                if (layer.maxHeight != currentLayer.maxHeight){
                    setFoliageLayerProperty("maxHeight", layer.maxHeight);
                }
            }
            terrainPropertyRow("Rotation", "Random yaw as a share of a full turn.");
            float rotation = layer.rotationJitter * 100.0f;
            if (UIUtils::sliderFloat("##foliage_rotation", &rotation, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)){
                setFoliageLayerProperty("rotationJitter", rotation / 100.0f);
            }
            terrainPropertyRow("Normal alignment", "Blend from upright (0%) to aligned with the terrain normal (100%).");
            float alignment = layer.alignToNormal * 100.0f;
            if (UIUtils::sliderFloat("##foliage_align", &alignment, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)){
                setFoliageLayerProperty("alignToNormal", alignment / 100.0f);
            }
            terrainPropertyRow("Draw distance", "Foliage visibility distance in world units. Ignored while editing terrain; restored when editing ends or play starts.");
            if (UIUtils::dragFloat("##foliage_distance", &layer.drawDistance, 1.0f, 1.0f, 500.0f, "%.0f")){
                setFoliageLayerProperty("drawDistance", std::max(1.0f, layer.drawDistance));
            }
            terrainPropertyRow("Min distance", "Instances nearer than this are skipped, so a copy of the layer with a simpler mesh can take over past this one's draw distance.");
            if (UIUtils::dragFloat("##foliage_min_distance", &layer.minDrawDistance, 1.0f, 0.0f, 500.0f, "%.0f")){
                setFoliageLayerProperty("minDrawDistance", std::max(0.0f, layer.minDrawDistance));
            }
            terrainPropertyRow("Cast shadows", "Turn off for grass-scale scatter so it skips the shadow cascades.");
            if (ImGui::Checkbox("##foliage_cast_shadows", &layer.castShadows)){
                setFoliageLayerProperty("castShadows", layer.castShadows);
            }
            terrainPropertyRow("Wind sway", "How far the tips bend in 10 m/s of the scene wind. 0 keeps them still.");
            if (UIUtils::dragFloat("##foliage_wind_sway", &layer.windSway, 0.01f, 0.0f, 2.0f)){
                setFoliageLayerProperty("windSway", std::max(0.0f, layer.windSway));
            }
            terrainPropertyRow("Seed", "Change the seed to reshuffle instance positions.");
            if (UIUtils::inputScalar("##foliage_seed", ImGuiDataType_U32, &layer.seed)){
                setFoliageLayerProperty("seed", layer.seed);
            }
        }
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader("Objects", ImGuiTreeNodeFlags_DefaultOpen) && beginTerrainProperties("object_properties")){
        drawPlacementAsset();
        terrainPropertyRow("Place", "Props are parented to the terrain, so they show in the outliner and can be transformed one by one.");
        ImGui::BeginDisabled(placeAssetPath.empty());
        brushButton(TerrainBrushMode::PlaceObject, ICON_FA_TREE, "terrain_place_object", "Place objects along the drag (Ctrl erases)");
        ImGui::EndDisabled();
        ImGui::SameLine();
        brushButton(TerrainBrushMode::EraseObject, ICON_FA_ERASER, "terrain_erase_object", "Erase the terrain's child objects under the brush (Ctrl places)");

        terrainPropertyRow("Instanced", "Batch every object of this asset into one draw. Instances can be moved but carry no components of their own, so turn this off for props that need collision, scripts or animation.");
        ImGui::BeginDisabled(Util::isBundleFile(placeAssetPath));
        ImGui::Checkbox("##place_instanced", &placeInstanced);
        ImGui::EndDisabled();
        terrainPropertyRow("Spacing", "Closest two placed objects are allowed to get, in world units.");
        if (UIUtils::dragFloat("##place_spacing", &placeSpacing, 0.05f, MIN_PLACE_SPACING, 100.0f)){
            placeSpacing = std::clamp(placeSpacing, MIN_PLACE_SPACING, 100.0f);
        }
        terrainPropertyRow("Scale range", "Random scale per object. Left at 1, a model keeps the scale its file authored.");
        if (UIUtils::dragFloatRange2("##place_scale", &placeMinScale, &placeMaxScale, 0.01f, 0.01f, 20.0f)){
            placeMinScale = std::max(0.01f, placeMinScale);
            placeMaxScale = std::max(placeMinScale, placeMaxScale);
        }
        terrainPropertyRow("Rotation", "Random yaw as a share of a full turn.");
        float placeRotation = placeRotationJitter * 100.0f;
        if (UIUtils::sliderFloat("##place_rotation", &placeRotation, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)){
            placeRotationJitter = placeRotation / 100.0f;
        }
        terrainPropertyRow("Normal alignment", "Blend from upright (0%) to aligned with the terrain normal (100%).");
        float placeAlignment = placeAlignToNormal * 100.0f;
        if (UIUtils::sliderFloat("##place_align", &placeAlignment, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)){
            placeAlignToNormal = placeAlignment / 100.0f;
        }
        ImGui::EndTable();
    }

    const bool placementBrush = isPlacementBrush();
    Texture* brushTexture = placementBrush ? nullptr : TerrainMapUtils::findTexture(terrain, getBrushMapRef());
    bool brushTargetAvailable = placementBrush ? isPlacementReady() : (brushTexture && !brushTexture->empty());
    if (!placementBrush && terrain.materialIndexMode && brushMode == TerrainBrushMode::PaintLayer){
        // Painting materials addresses tiles through the material map, so it has to exist
        brushTargetAvailable = brushTargetAvailable && !terrain.materialMap.empty();
    }
    // Selecting a layer its missing blend map cannot paint yet still keeps the brush
    // armed (and the layer visibly selected); creating the map from the row above then
    // makes it paintable without another click. A layer whose map disappears is still
    // guarded by isEditingScene, which refuses to start a stroke without a target.
    const bool paintMapMissing = brushMode == TerrainBrushMode::PaintLayer && !placementBrush &&
                                 (!brushTexture || brushTexture->empty());
    if (brushActive && !brushTargetAvailable && !paintMapMissing){
        brushActive = false;
        endStroke();
    }
    if (ImGui::CollapsingHeader("Brush", ImGuiTreeNodeFlags_DefaultOpen) && beginTerrainProperties("brush_properties")){
        ImGui::BeginDisabled(!brushTargetAvailable);
        terrainPropertyRow("Shape");
        if (iconButton(ICON_FA_CIRCLE, "shape_circle", "Circle brush", brushShape == TerrainBrushShape::Circle, commandSize)){
            brushShape = TerrainBrushShape::Circle;
        }
        ImGui::SameLine();
        if (iconButton(ICON_FA_SQUARE, "shape_square", "Square brush", brushShape == TerrainBrushShape::Square, commandSize)){
            brushShape = TerrainBrushShape::Square;
        }
        ImGui::BeginDisabled(placementBrush);
        terrainPropertyRow("Falloff", "How brush strength fades from its center to its edge.");
        int falloff = static_cast<int>(brushFalloff);
        if (ImGui::Combo("##falloff", &falloff, "Smooth\0Linear\0Constant\0")){
            brushFalloff = static_cast<TerrainBrushFalloff>(falloff);
        }
        ImGui::EndDisabled();
        const char* sizeTooltip = placementBrush ?
            "How far objects scatter from the cursor, in world units. Adjust with [ and ] while painting." :
            "Brush size in world units. Adjust with [ and ] while painting.";
        terrainPropertyRow("Size", sizeTooltip);
        brushSize = std::clamp(brushSize, MIN_BRUSH_SIZE, MAX_BRUSH_SIZE);
        UIUtils::sliderFloatInput("##brush_size", &brushSize, MIN_BRUSH_SIZE, MAX_BRUSH_SIZE);
        ImGui::BeginDisabled(placementBrush);
        terrainPropertyRow("Strength", "Brush flow while held. Adjust with Shift+[ and Shift+] while painting.");
        float strength = std::clamp(brushStrength, MIN_BRUSH_STRENGTH, MAX_BRUSH_STRENGTH) * 100.0f;
        if (UIUtils::sliderFloatInput("##brush_strength", &strength, MIN_BRUSH_STRENGTH * 100.0f, MAX_BRUSH_STRENGTH * 100.0f, "%.0f%%")){
            brushStrength = strength / 100.0f;
        }
        ImGui::EndDisabled();
        if (isBlendBrush()){
            terrainPropertyRow("Mask", "Restrict painting to a range of slope and height.");
            ImGui::Checkbox("##paint_mask", &paintUseMask);
            ImGui::BeginDisabled(!paintUseMask);
            terrainPropertyRow("Slope range", "Allowed ground slope in degrees, from flat (0) to vertical (90).");
            UIUtils::dragFloatRange2("##paint_slope", &paintMinSlope, &paintMaxSlope, 0.5f, 0.0f, 90.0f, "%.0f deg", "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
            terrainPropertyRow("Height range", "Allowed ground height, from the terrain base (0) to its max height (1).");
            UIUtils::dragFloatRange2("##paint_height", &paintMinHeight, &paintMaxHeight, 0.01f, 0.0f, 1.0f, "%.3f", nullptr, ImGuiSliderFlags_AlwaysClamp);
            ImGui::EndDisabled();
        }
        if (!placementBrush){
            drawBrushMask();
            ImGui::BeginDisabled(brushMaskPath.empty());
            terrainPropertyRow("Mask rotation", "Turns the mask under the brush.");
            UIUtils::sliderFloatInput("##brush_rotation", &brushRotation, 0.0f, 360.0f, "%.0f deg");
            ImGui::EndDisabled();
        }
        if (brushMode == TerrainBrushMode::Noise){
            terrainPropertyRow("Noise size", "Width of one noise feature in world units.");
            UIUtils::sliderFloatInput("##noise_size", &noiseSize, 0.1f, 50.0f);
        }
        if (brushMode == TerrainBrushMode::Terrace){
            terrainPropertyRow("Terrace steps", "How many flat levels the height range is cut into.");
            UIUtils::sliderInt("##terrace_steps", &terraceSteps, MIN_TERRACE_STEPS, MAX_TERRACE_STEPS);
        }
        if (brushMode == TerrainBrushMode::Flatten){
            terrainPropertyRow("Sample height", "Pick the flatten height from the terrain at the start of each stroke.");
            ImGui::Checkbox("##flatten_pick", &flattenPickOnStroke);
            terrainPropertyRow("Flatten height", "Normalized terrain height.");
            ImGui::BeginDisabled(flattenPickOnStroke);
            UIUtils::sliderFloatInput("##flatten_height", &flattenHeight, 0.0f, 1.0f, "%.3f");
            ImGui::EndDisabled();
        }
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::End();

    TerrainEditorSettings& ts = project->getTerrainEditorSettings();
    ts.brushMode = static_cast<int>(brushMode);
    ts.brushShape = static_cast<int>(brushShape);
    ts.brushFalloff = static_cast<int>(brushFalloff);
    ts.brushSize = brushSize;
    ts.brushStrength = brushStrength;
    ts.brushRotation = brushRotation;
    ts.brushMaskPath = brushMaskPath;
    ts.flattenHeight = flattenHeight;
    ts.terraceSteps = terraceSteps;
    ts.noiseSize = noiseSize;
    ts.heightMapResolution = heightMapResolution;
    ts.blendMapResolution = blendMapResolution;
    ts.densityMapResolution = densityMapResolution;
    ts.normalizeBlendPaint = normalizeBlendPaint;
    ts.heightMapStartAtMiddle = heightMapStartAtMiddle;
    ts.flattenPickOnStroke = flattenPickOnStroke;
    ts.paintUseMask = paintUseMask;
    ts.paintMinSlope = paintMinSlope;
    ts.paintMaxSlope = paintMaxSlope;
    ts.paintMinHeight = paintMinHeight;
    ts.paintMaxHeight = paintMaxHeight;
    ts.placeAssetPath = placeAssetPath;
    ts.placeInstanced = placeInstanced;
    ts.placeSpacing = placeSpacing;
    ts.placeMinScale = placeMinScale;
    ts.placeMaxScale = placeMaxScale;
    ts.placeRotationJitter = placeRotationJitter;
    ts.placeAlignToNormal = placeAlignToNormal;
    if (!windowOpen){
        setOpen(false);
    }
}

void editor::TerrainEditWindow::open(){
    setOpen(true);
    focusRequested = true;
}

void editor::TerrainEditWindow::setOpen(bool open){
    if (open){
        if (!windowOpen){
            focusRequested = true;
        }
        windowOpen = true;
        updateTargetFromSelection();
        updateFoliagePreview();
        return;
    }

    windowOpen = false;
    focusRequested = false;
    brushActive = false;
    endStroke();
    updateFoliagePreview();
}

void editor::TerrainEditWindow::openForEntity(Entity entity, uint32_t sceneId){
    open();
    selectedSceneId = sceneId;
    selectedEntity = entity;
    updateFoliagePreview();
}

void editor::TerrainEditWindow::resetProjectState(){
    settingsLoaded = false;
}

void editor::TerrainEditWindow::loadSettings(){
    settingsLoaded = true;
    const TerrainEditorSettings& ts = project->getTerrainEditorSettings();
    brushMode     = static_cast<TerrainBrushMode>(ts.brushMode);
    brushShape    = static_cast<TerrainBrushShape>(ts.brushShape);
    brushFalloff  = static_cast<TerrainBrushFalloff>(ts.brushFalloff);
    brushSize     = std::clamp(ts.brushSize, MIN_BRUSH_SIZE, MAX_BRUSH_SIZE);
    brushStrength = std::clamp(ts.brushStrength, MIN_BRUSH_STRENGTH, MAX_BRUSH_STRENGTH);
    brushRotation = std::clamp(ts.brushRotation, 0.0f, 360.0f);
    setBrushMask(ts.brushMaskPath);
    flattenHeight = ts.flattenHeight;
    terraceSteps = std::clamp(ts.terraceSteps, MIN_TERRACE_STEPS, MAX_TERRACE_STEPS);
    noiseSize = std::max(0.1f, ts.noiseSize);
    heightMapResolution = ts.heightMapResolution;
    blendMapResolution  = ts.blendMapResolution;
    densityMapResolution = ts.densityMapResolution;
    normalizeBlendPaint = ts.normalizeBlendPaint;
    heightMapStartAtMiddle = ts.heightMapStartAtMiddle;
    flattenPickOnStroke = ts.flattenPickOnStroke;
    paintUseMask = ts.paintUseMask;
    paintMinSlope = std::clamp(ts.paintMinSlope, 0.0f, 90.0f);
    paintMaxSlope = std::clamp(ts.paintMaxSlope, paintMinSlope, 90.0f);
    paintMinHeight = std::clamp(ts.paintMinHeight, 0.0f, 1.0f);
    paintMaxHeight = std::clamp(ts.paintMaxHeight, paintMinHeight, 1.0f);
    placeAssetPath = ts.placeAssetPath;
    placeInstanced = ts.placeInstanced;
    placeSpacing = std::max(MIN_PLACE_SPACING, ts.placeSpacing);
    placeMinScale = std::max(0.01f, ts.placeMinScale);
    placeMaxScale = std::max(placeMinScale, ts.placeMaxScale);
    placeRotationJitter = std::clamp(ts.placeRotationJitter, 0.0f, 1.0f);
    placeAlignToNormal = std::clamp(ts.placeAlignToNormal, 0.0f, 1.0f);
}

bool editor::TerrainEditWindow::isOpen() const{
    return windowOpen;
}

bool editor::TerrainEditWindow::isEditingScene(Scene* scene) const{
    if (!windowOpen || !brushActive || !scene){
        return false;
    }
    SceneProject* sceneProject = findSceneProject(scene);
    if (!sceneProject || sceneProject->id != selectedSceneId || !hasValidTarget(sceneProject)){
        return false;
    }

    TerrainComponent* terrain = sceneProject->scene->findComponent<TerrainComponent>(selectedEntity);
    if (!terrain){
        return false;
    }

    if (isPlacementBrush()){
        return isPlacementReady();
    }
    // Stamp lays the mask down, so without one there is nothing for a stroke to write
    if (brushMode == TerrainBrushMode::Stamp && brushMaskPath.empty()){
        return false;
    }
    // Index mode painting writes the material map beside the weights; without one the
    // stroke would only move weights that address no material
    if (terrain->materialIndexMode && brushMode == TerrainBrushMode::PaintLayer && terrain->materialMap.empty()){
        return false;
    }

    Texture* texture = TerrainMapUtils::findTexture(*terrain, getBrushMapRef());
    return texture && !texture->empty();
}

bool editor::TerrainEditWindow::beginStroke(Scene* scene, const Ray& ray){
    if (!isEditingScene(scene)){
        return false;
    }

    SceneProject* sceneProject = findSceneProject(scene);
    Entity entity = NULL_ENTITY;
    Vector3 localPoint;
    Vector3 worldPoint;
    float localHeight = 0.0f;
    if (!findTerrainHit(scene, ray, entity, localPoint, worldPoint, localHeight)){
        return false;
    }

    const ImGuiIO& io = ImGui::GetIO();

    if (isPlacementBrush()){
        clearStroke();
        stroke.active = true;
        stroke.placement = true;
        stroke.sceneId = sceneProject->id;
        stroke.entity = entity;
        stroke.placementStrokeId = ++placementStrokeCounter;
        stroke.instanced = useInstancedPlacement();
        stroke.placedPoints = collectPlacedPoints(sceneProject, entity);

        // Ctrl swaps place and erase for the stroke, matching the paint brushes.
        stroke.effectiveMode = brushMode;
        if (io.KeyCtrl){
            if (brushMode == TerrainBrushMode::PlaceObject){
                stroke.effectiveMode = TerrainBrushMode::EraseObject;
            }else if (!placeAssetPath.empty()){
                stroke.effectiveMode = TerrainBrushMode::PlaceObject;
            }
        }

        if (stroke.effectiveMode == TerrainBrushMode::EraseObject){
            return applyObjectErase(sceneProject, entity, localPoint);
        }
        return applyPlacement(sceneProject, entity, localPoint);
    }

    const TerrainMapRef ref = getBrushMapRef();
    Texture* texture = TerrainMapUtils::findTexture(scene->getComponent<TerrainComponent>(entity), ref);
    if (!texture){
        return false;
    }

    clearStroke();
    loadBrushMask();
    stroke.active = true;
    stroke.sceneId = sceneProject->id;
    stroke.entity = entity;
    stroke.ref = ref;

    // Modifiers picked up at stroke start and held for the whole stroke:
    // Shift turns any sculpt brush into Smooth, Ctrl inverts Raise/Lower and paint/erase.
    stroke.effectiveMode = brushMode;
    if (isHeightBrush()){
        if (io.KeyShift){
            stroke.effectiveMode = TerrainBrushMode::Smooth;
        }else if (io.KeyCtrl){
            if (brushMode == TerrainBrushMode::Raise){
                stroke.effectiveMode = TerrainBrushMode::Lower;
            }else if (brushMode == TerrainBrushMode::Lower){
                stroke.effectiveMode = TerrainBrushMode::Raise;
            }
        }
    }else if (isDensityBrush() && io.KeyCtrl){
        stroke.effectiveMode = brushMode == TerrainBrushMode::PaintDensity ? TerrainBrushMode::EraseDensity : TerrainBrushMode::PaintDensity;
    }

    // The stroke rewrites the map in place, so the undo snapshot needs its pixels even
    // when the file is one the scene imported rather than one the editor created.
    const bool forceBeforePixels = true;
    stroke.beforeSnapshot = captureSnapshot(project, *texture, forceBeforePixels);

    if (brushMode == TerrainBrushMode::PaintLayer && ref.target == TerrainMapTarget::BlendMap){
        TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);
        if (terrain.materialIndexMode && !terrain.materialMap.empty()){
            const TerrainMapRef materialRef(TerrainMapTarget::MaterialMap);
            // An imported map is copied to an editable file on first paint, like the blend
            // map; snapshot after that so the patch matches the file the stroke writes
            if (ensureEditableMap(project, sceneProject, entity, materialRef, mapResolutionFor(TerrainMapTarget::MaterialMap))){
                if (Texture* materialTexture = TerrainMapUtils::findTexture(terrain, materialRef)){
                    stroke.paintsMaterialIds = true;
                    stroke.materialRef = materialRef;
                    stroke.materialBeforeSnapshot = captureSnapshot(project, *materialTexture, true);
                }
            }
        }
    }

    if (ref.target == TerrainMapTarget::HeightMap){
        TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);
        captureStrokeHeightReference(terrain);

        // Flatten levels toward the height under the first click (slider value is
        // used instead when picking is disabled).
        stroke.flattenTarget = flattenHeight;
        if (std::abs(terrain.maxHeight) > std::numeric_limits<float>::epsilon()){
            stroke.flattenTarget = std::clamp(localHeight / terrain.maxHeight, 0.0f, 1.0f);
        }

        // A ramp runs from here to wherever the drag ends
        stroke.rampStart = localPoint;
        stroke.rampStartHeight = stroke.flattenTarget;
    }

    return applyBrush(sceneProject, entity, localPoint);
}

bool editor::TerrainEditWindow::paintStroke(Scene* scene, const Ray& ray){
    if (!stroke.active || !isEditingScene(scene)){
        return false;
    }

    SceneProject* sceneProject = findSceneProject(scene);
    Entity entity = NULL_ENTITY;
    Vector3 localPoint;
    Vector3 worldPoint;
    float localHeight = 0.0f;
    if (!findTerrainHit(scene, ray, entity, localPoint, worldPoint, localHeight, &stroke)){
        // The ray left the terrain: drop the path anchor so re-entering doesn't
        // interpolate a streak across the gap.
        stroke.hasLastPoint = false;
        return false;
    }
    if (entity != stroke.entity || sceneProject->id != stroke.sceneId){
        return false;
    }

    if (stroke.placement){
        if (stroke.effectiveMode == TerrainBrushMode::EraseObject){
            return applyObjectErase(sceneProject, entity, localPoint);
        }
        return applyPlacement(sceneProject, entity, localPoint);
    }

    return applyBrush(sceneProject, entity, localPoint);
}

void editor::TerrainEditWindow::endStroke(){
    if (!stroke.active){
        return;
    }

    // Placement already pushed its own commands; there is no map to diff.
    if (stroke.placement){
        clearStroke();
        return;
    }

    SceneProject* sceneProject = project->getScene(stroke.sceneId);
    if (sceneProject && sceneProject->scene->isEntityCreated(stroke.entity)){
        TerrainComponent* terrain = sceneProject->scene->findComponent<TerrainComponent>(stroke.entity);
        if (terrain){
            // Index mode writes the weight map and the material map in the same stroke: one
            // undo entry has to restore both, so the two patches travel in a group
            std::vector<Command*> commands;
            if (Texture* texture = TerrainMapUtils::findTexture(*terrain, stroke.ref)){
                if (Command* command = makeStrokeCommand(sceneProject, *texture, stroke.ref, stroke.beforeSnapshot, stroke.dirtyRegion)){
                    commands.push_back(command);
                }
            }
            if (stroke.paintsMaterialIds && !stroke.materialDirtyRegion.empty()){
                if (Texture* materialTexture = TerrainMapUtils::findTexture(*terrain, stroke.materialRef)){
                    if (Command* command = makeStrokeCommand(sceneProject, *materialTexture, stroke.materialRef, stroke.materialBeforeSnapshot, stroke.materialDirtyRegion)){
                        commands.push_back(command);
                    }
                }
            }

            if (commands.size() == 1){
                CommandHandle::get(stroke.sceneId)->addCommandNoMerge(commands[0]);
            }else if (commands.size() > 1){
                CommandHandle::get(stroke.sceneId)->addCommandNoMerge(new GroupCmd(commands));
            }
        }
    }

    clearStroke();
}

bool editor::TerrainEditWindow::updateCursor(Scene* scene, const Ray& ray, TerrainBrushCursor& cursor) const{
    if (!isEditingScene(scene)){
        return false;
    }

    Entity entity = NULL_ENTITY;
    Vector3 localPoint;
    Vector3 worldPoint;
    float localHeight = 0.0f;
    if (!findTerrainHit(scene, ray, entity, localPoint, worldPoint, localHeight, stroke.active ? &stroke : nullptr)){
        return false;
    }

    Transform& transform = scene->getComponent<Transform>(entity);
    TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);

    // Drape the cursor over the live heightmap so it follows the terrain's
    // topology (including edits still in progress).
    const unsigned char* heightPixels = nullptr;
    int mapWidth = 0, mapHeight = 0, mapChannels = 0, mapBytesPerChannel = 1;
    if (!terrain.heightMap.empty() && !terrain.heightMap.isFramebuffer() && TerrainMapUtils::hasLoadedData(terrain.heightMap)){
        TextureData& heightData = terrain.heightMap.getData();
        heightPixels = static_cast<const unsigned char*>(heightData.getData());
        mapWidth = heightData.getWidth();
        mapHeight = heightData.getHeight();
        mapChannels = heightData.getChannels();
        mapBytesPerChannel = TextureData::getBytesPerChannel(heightData.getColorFormat());
    }

    const float terrainSize = std::max(terrain.terrainSize, std::numeric_limits<float>::epsilon());
    const float halfSize = terrainSize * 0.5f;
    const float lift = std::max(0.03f, std::abs(terrain.maxHeight) * 0.01f);
    auto surfacePoint = [&](float localX, float localZ){
        const float clampedX = std::clamp(localX, -halfSize, halfSize);
        const float clampedZ = std::clamp(localZ, -halfSize, halfSize);
        float surfaceHeight = 0.0f;
        if (heightPixels){
            surfaceHeight = bilinearHeightSample(heightPixels, mapWidth, mapHeight, mapChannels, mapBytesPerChannel,
                                                 terrainTexel(clampedX, terrainSize, mapWidth), terrainTexel(clampedZ, terrainSize, mapHeight)) * terrain.maxHeight;
        }
        return transform.modelMatrix * Vector3(clampedX, surfaceHeight + lift, clampedZ);
    };

    auto buildLoop = [&](float radius, int segmentsPerQuarter, std::vector<Vector3>& points){
        points.clear();
        if (brushShape == TerrainBrushShape::Circle){
            const int segments = segmentsPerQuarter * 4;
            const float twoPi = 6.28318530718f;
            points.reserve(segments);
            for (int i = 0; i < segments; i++){
                const float angle = (twoPi * static_cast<float>(i)) / static_cast<float>(segments);
                points.push_back(surfacePoint(localPoint.x + radius * std::cos(angle), localPoint.z + radius * std::sin(angle)));
            }
        }else{
            const Vector2 corners[4] = {
                Vector2(localPoint.x - radius, localPoint.z - radius),
                Vector2(localPoint.x + radius, localPoint.z - radius),
                Vector2(localPoint.x + radius, localPoint.z + radius),
                Vector2(localPoint.x - radius, localPoint.z + radius)};
            points.reserve(segmentsPerQuarter * 4);
            for (int edge = 0; edge < 4; edge++){
                const Vector2& from = corners[edge];
                const Vector2& to = corners[(edge + 1) % 4];
                for (int i = 0; i < segmentsPerQuarter; i++){
                    const float t = static_cast<float>(i) / static_cast<float>(segmentsPerQuarter);
                    points.push_back(surfacePoint(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t));
                }
            }
        }
    };

    cursor.visible = true;
    buildLoop(brushSize, 16, cursor.outerPoints);
    // Placement has no falloff — the ring is the area objects can scatter into.
    if (brushFalloff != TerrainBrushFalloff::Constant && !isPlacementBrush()){
        // Half-strength contour: both smoothstep and linear falloff reach 0.5 at
        // half the brush radius.
        buildLoop(brushSize * 0.5f, 12, cursor.innerPoints);
    }else{
        cursor.innerPoints.clear();
    }
    return true;
}

void editor::TerrainEditWindow::adjustBrushSize(float factor){
    brushSize = std::clamp(brushSize * factor, MIN_BRUSH_SIZE, MAX_BRUSH_SIZE);
}

void editor::TerrainEditWindow::adjustBrushStrength(float factor){
    brushStrength = std::clamp(brushStrength * factor, MIN_BRUSH_STRENGTH, MAX_BRUSH_STRENGTH);
}

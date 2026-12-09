// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ImageViewerWindow.h"

#include "Backend.h"
#include "external/IconsFontAwesome6.h"
#include "Out.h"
#include "Project.h"
#include "util/FileUtils.h"

using namespace doriax;

editor::ImageViewerWindow::ImageViewerWindow(Project* project) : project(project) {
}

editor::ImageViewerWindow::~ImageViewerWindow() {
    closeAll();
    releaseRetiredTextures();
}

std::filesystem::path editor::ImageViewerWindow::resolveFilepath(const std::filesystem::path& path) const {
    if (path.is_absolute()) {
        return path;
    }
    return project->getProjectPath() / path;
}

std::string editor::ImageViewerWindow::toRelativePath(const std::filesystem::path& path) const {
    const std::filesystem::path normalizedPath = path.lexically_normal();
    if (normalizedPath.is_relative() || project->getProjectPath().empty()) {
        return normalizedPath.string();
    }

    std::error_code ec;
    std::filesystem::path relativePath = std::filesystem::relative(
        normalizedPath,
        project->getProjectPath(),
        ec
    );
    return (!ec && !relativePath.empty()) ? relativePath.lexically_normal().string()
                                          : normalizedPath.string();
}

std::string editor::ImageViewerWindow::getWindowId(const std::filesystem::path& relativePath) {
    return "###ImageViewer:" + relativePath.lexically_normal().string();
}

void editor::ImageViewerWindow::retireTexture(Texture& texture) {
    if (!texture.empty()) {
        // ImGui renders submitted draw lists after App::show().
        retiredTextures.push_back(texture);
    }
    texture = Texture();
}

void editor::ImageViewerWindow::releaseRetiredTextures() {
    for (Texture& texture : retiredTextures) {
        texture.destroy();
    }
    retiredTextures.clear();
}

void editor::ImageViewerWindow::loadImage(Instance& instance) {
    TextureData imageData;
    const std::filesystem::path fullPath = resolveFilepath(instance.filepath);
    std::error_code ec;
    instance.writeTime = std::filesystem::last_write_time(fullPath, ec);
    const bool decoded = imageData.loadTextureFromFile(fullPath.string().c_str());
    if (!decoded || !imageData.getData() || imageData.getWidth() <= 0 || imageData.getHeight() <= 0) {
        imageData.releaseImageData();
        retireTexture(instance.texture);
        instance.loadError = "The image could not be decoded.";
        Out::error("Unable to preview image '%s'", fullPath.string().c_str());
        return;
    }

    Texture nextTexture;
    const std::string textureId = "editor:image-viewer:" + std::to_string(++textureGeneration);
    nextTexture.setData(textureId, imageData);

    // upload now, the check below would read the per-frame slice wait as a failure
    const bool asyncLoading = Engine::isAsyncLoading();
    Engine::setAsyncLoading(false);
    TextureRender* render = nextTexture.getRender();
    Engine::setAsyncLoading(asyncLoading);
    if (!render || !render->isCreated()) {
        nextTexture.destroy();
        imageData.releaseImageData();
        retireTexture(instance.texture);
        instance.loadError = "The image was decoded, but its GPU texture could not be created.";
        Out::error("Unable to create image viewer texture for '%s'", fullPath.string().c_str());
        return;
    }

    nextTexture.releaseData();

    retireTexture(instance.texture);
    instance.texture = nextTexture;
    instance.loadError.clear();
}

bool editor::ImageViewerWindow::reloadChangedFiles() {
    bool reloaded = false;
    for (auto& [key, instance] : instances) {
        std::error_code ec;
        std::filesystem::file_time_type time = std::filesystem::last_write_time(resolveFilepath(instance.filepath), ec);
        if (!ec && time != instance.writeTime && !FileUtils::isBeingWritten(time)) {
            loadImage(instance);
            reloaded = true;
        }
    }

    return reloaded;
}

void editor::ImageViewerWindow::openFile(const std::filesystem::path& path, bool dockToCentral) {
    const std::string key = toRelativePath(path);
    if (key.empty()) {
        return;
    }

    auto existing = instances.find(key);
    if (existing != instances.end()) {
        existing->second.focusRequested = dockToCentral;
        loadImage(existing->second);
        Backend::getApp().addImageViewerWindowToDock(existing->second.filepath, dockToCentral);
        return;
    }

    Instance& instance = instances[key];
    instance.filepath = std::filesystem::path(key);
    instance.focusRequested = dockToCentral;

    loadImage(instance);

    project->addTab(TabType::IMAGE_VIEWER, key);
    project->saveWorkspaceFile();
    Backend::getApp().addImageViewerWindowToDock(instance.filepath, dockToCentral);
}

void editor::ImageViewerWindow::closeFile(const std::filesystem::path& path) {
    const std::string key = toRelativePath(path);

    auto instanceIt = instances.find(key);
    if (instanceIt != instances.end()) {
        retireTexture(instanceIt->second.texture);
        instances.erase(instanceIt);
    }

    if (project->hasTab(TabType::IMAGE_VIEWER, key)) {
        project->removeTab(TabType::IMAGE_VIEWER, key);
        project->saveWorkspaceFile();
    }
}

void editor::ImageViewerWindow::closeAll() {
    for (auto& entry : instances) {
        retireTexture(entry.second.texture);
    }
    instances.clear();
}

bool editor::ImageViewerWindow::isFileOpen(const std::filesystem::path& path) const {
    const std::string key = toRelativePath(path);
    return instances.find(key) != instances.end();
}

bool editor::ImageViewerWindow::handleFileRename(
    const std::filesystem::path& oldPath,
    const std::filesystem::path& newPath
) {
    const std::string oldKey = toRelativePath(oldPath);
    const std::string newKey = toRelativePath(newPath);
    auto oldIt = instances.find(oldKey);
    if (oldIt == instances.end() || newKey.empty()) {
        return false;
    }

    if (auto newIt = instances.find(newKey); newIt != instances.end()) {
        retireTexture(newIt->second.texture);
        instances.erase(newIt);
    }

    auto node = instances.extract(oldIt);
    node.key() = newKey;
    node.mapped().filepath = std::filesystem::path(newKey);
    node.mapped().focusRequested = true;
    instances.insert(std::move(node));

    project->removeTab(TabType::IMAGE_VIEWER, oldKey);
    project->addTab(TabType::IMAGE_VIEWER, newKey);
    project->saveWorkspaceFile();
    Backend::getApp().addImageViewerWindowToDock(std::filesystem::path(newKey));
    return true;
}

void editor::ImageViewerWindow::drawImage(Instance& instance) {
    if (!instance.loadError.empty()) {
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "Unable to display image");
        ImGui::Spacing();
        ImGui::TextWrapped("%s", instance.loadError.c_str());
        ImGui::Spacing();
        ImGui::TextDisabled("%s", resolveFilepath(instance.filepath).string().c_str());
        return;
    }

    TextureRender* render = instance.texture.getRender();
    const float imageWidth = static_cast<float>(instance.texture.getWidth());
    const float imageHeight = static_cast<float>(instance.texture.getHeight());
    if (!render || !render->isCreated() || imageWidth <= 0.0f || imageHeight <= 0.0f) {
        ImGui::TextDisabled("The image texture is unavailable.");
        return;
    }

    instance.canvas.drawToolbar(imageWidth, imageHeight);
    instance.canvas.draw(render, imageWidth, imageHeight);
}

void editor::ImageViewerWindow::show() {
    releaseRetiredTextures();

    bool tabsChanged = false;
    for (auto it = instances.begin(); it != instances.end();) {
        Instance& instance = it->second;

        if (instance.focusRequested) {
            ImGui::SetNextWindowFocus();
            instance.focusRequested = false;
        }
        ImGui::SetNextWindowSize(ImVec2(720.0f, 520.0f), ImGuiCond_FirstUseEver);

        std::string visibleTitle = instance.filepath.filename().string();
        if (visibleTitle.empty()) {
            visibleTitle = "Image Viewer";
        }
        const std::string windowTitle = ICON_FA_IMAGE "  " + visibleTitle + getWindowId(instance.filepath);

        const bool visible = ImGui::Begin(windowTitle.c_str(), &instance.isOpen);
        if (visible) {
            drawImage(instance);
        }
        ImGui::End();

        if (!instance.isOpen) {
            project->removeTab(TabType::IMAGE_VIEWER, instance.filepath.string());
            tabsChanged = true;
            retireTexture(instance.texture);
            it = instances.erase(it);
        } else {
            ++it;
        }
    }

    if (tabsChanged) {
        project->saveWorkspaceFile();
    }
}

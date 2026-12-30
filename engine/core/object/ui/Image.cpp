// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Image.h"

#include "util/Color.h"
#include "subsystem/RenderSystem.h"
#include "subsystem/UISystem.h"

#include <algorithm>

using namespace doriax;

Image::Image(Scene* scene): UILayout(scene){
    addComponent<UIComponent>();
    addComponent<ImageComponent>();
}

Image::Image(Scene* scene, Entity entity): UILayout(scene, entity){
}

Image::~Image(){
}

bool Image::createImage(){
    ImageComponent& img = getComponent<ImageComponent>();
    UIComponent& ui = getComponent<UIComponent>();
    UILayoutComponent& layout = getComponent<UILayoutComponent>();

    return scene->getSystem<UISystem>()->createOrUpdateImage(entity, img, ui, layout);
}

bool Image::load(){
    UIComponent& ui = getComponent<UIComponent>();

    auto renderSystem = scene->getSystem<RenderSystem>();
    return renderSystem->loadUI(entity, ui, renderSystem->getScenePipelines(), false);
}

// The header of a panel and the text of a text edit stand inside the margins
static void updatePatchBorder(Scene* scene, Entity entity){
    scene->getComponent<ImageComponent>(entity).needUpdatePatches = true;
    if (PanelComponent* panel = scene->findComponent<PanelComponent>(entity)) panel->needUpdatePanel = true;
    if (TextEditComponent* textedit = scene->findComponent<TextEditComponent>(entity)) textedit->needUpdateTextEdit = true;
}

void Image::setPatchMargin(unsigned int margin){
    ImageComponent& img = getComponent<ImageComponent>();
    
    img.patchMarginLeft = margin;
    img.patchMarginRight = margin;
    img.patchMarginBottom = margin;
    img.patchMarginTop = margin;

    updatePatchBorder(scene, entity);
}

void Image::setPatchMargin(unsigned int marginLeft, unsigned int marginRight, unsigned int marginTop, unsigned int marginBottom){
    ImageComponent& img = getComponent<ImageComponent>();

    img.patchMarginLeft = marginLeft;
    img.patchMarginRight = marginRight;
    img.patchMarginBottom = marginBottom;
    img.patchMarginTop = marginTop;

    updatePatchBorder(scene, entity);
}

void Image::setPatchMarginBottom(unsigned int marginBottom){
    ImageComponent& img = getComponent<ImageComponent>();
    
    img.patchMarginBottom = marginBottom;

    updatePatchBorder(scene, entity);
}

void Image::setPatchMarginLeft(unsigned int marginLeft){
    ImageComponent& img = getComponent<ImageComponent>();
    
    img.patchMarginLeft = marginLeft;

    updatePatchBorder(scene, entity);
}

void Image::setPatchMarginRight(unsigned int marginRight){
    ImageComponent& img = getComponent<ImageComponent>();
    
    img.patchMarginRight = marginRight;

    updatePatchBorder(scene, entity);
}

void Image::setPatchMarginTop(unsigned int marginTop){
    ImageComponent& img = getComponent<ImageComponent>();

    img.patchMarginTop = marginTop;

    updatePatchBorder(scene, entity);
}

unsigned int Image::getPatchMarginBottom() const{
    ImageComponent& img = getComponent<ImageComponent>();
    
    return img.patchMarginBottom;
}

unsigned int Image::getPatchMarginLeft() const{
    ImageComponent& img = getComponent<ImageComponent>();
    
    return img.patchMarginLeft;
}

unsigned int Image::getPatchMarginRight() const{
    ImageComponent& img = getComponent<ImageComponent>();
    
    return img.patchMarginRight;
}

unsigned int Image::getPatchMarginTop() const{
    ImageComponent& img = getComponent<ImageComponent>();
    
    return img.patchMarginTop;
}

void Image::setPatchScale(float patchScale){
    ImageComponent& img = getComponent<ImageComponent>();

    if (img.patchScale != patchScale){
        img.patchScale = patchScale;
        updatePatchBorder(scene, entity);
    }
}

float Image::getPatchScale() const{
    ImageComponent& img = getComponent<ImageComponent>();

    return img.patchScale;
}

void Image::setFillAmount(float fillAmount){
    ImageComponent& img = getComponent<ImageComponent>();

    // kept in range, so a value counted past an end comes back at once
    fillAmount = std::clamp(fillAmount, 0.0f, 1.0f);

    if (img.fillAmount != fillAmount){
        img.fillAmount = fillAmount;

        img.needUpdatePatches = true;
    }
}

float Image::getFillAmount() const{
    ImageComponent& img = getComponent<ImageComponent>();

    return img.fillAmount;
}

void Image::setFillDirection(ImageFillDirection fillDirection){
    ImageComponent& img = getComponent<ImageComponent>();

    img.fillDirection = fillDirection;

    img.needUpdatePatches = true;
}

ImageFillDirection Image::getFillDirection() const{
    ImageComponent& img = getComponent<ImageComponent>();

    return img.fillDirection;
}

void Image::setTexture(const std::string& path){
    UIComponent& ui = getComponent<UIComponent>();

    ui.texture.setPath(path);

    ui.needUpdateTexture = true;
}

void Image::setTexture(const std::string& id, TextureData data){
    UIComponent& ui = getComponent<UIComponent>();

    ui.texture.setData(id, data);

    ui.needUpdateTexture = true;
}

void Image::setTexture(Framebuffer* framebuffer){
    UIComponent& ui = getComponent<UIComponent>();

    ui.texture.setFramebuffer(framebuffer);

    ui.needUpdateTexture = true;
}

void Image::setTextureScaleFactor(float textureScaleFactor){
    ImageComponent& img = getComponent<ImageComponent>();
    
    if (img.textureScaleFactor != textureScaleFactor){
        img.textureScaleFactor = textureScaleFactor;
        img.needUpdatePatches = true;
    }
}

float Image::getTextureScaleFactor() const{
    ImageComponent& img = getComponent<ImageComponent>();
    
    return img.textureScaleFactor;
}

void Image::applyFrame(const SpriteFrameData& frame){
    ImageComponent& img = getComponent<ImageComponent>();

    // one that left its sheet only keeps the place
    if (frame.rect.isZero()){
        Log::error("Image frame without a part of the texture: %s", frame.name.c_str());
        return;
    }

    if (img.frame != frame){
        img.frame = frame;
        img.needUpdatePatches = true;
    }
}

void Image::setTextureRect(float x, float y, float width, float height){
    setTextureRect(Rect(x, y, width, height));
}

void Image::setTextureRect(Rect textureRect){
    applyFrame({"", textureRect, Rect()});
}

Rect Image::getTextureRect() const{
    ImageComponent& img = getComponent<ImageComponent>();

    return img.frame.rect;
}

void Image::addFrame(const std::string& name, Rect rect){
    addFrame(name, rect, Rect());
}

void Image::addFrame(const std::string& name, Rect rect, Rect region){
    ImageComponent& img = getComponent<ImageComponent>();

    for (SpriteFrameData& frame : img.frames){
        if (frame.name == name){
            frame = {name, rect, region};
            return;
        }
    }
    img.frames.push_back({name, rect, region});
}

void Image::addFrame(const std::string& name, float x, float y, float width, float height){
    addFrame(name, Rect(x, y, width, height));
}

void Image::removeFrame(const std::string& name){
    ImageComponent& img = getComponent<ImageComponent>();

    img.frames.erase(std::remove_if(img.frames.begin(), img.frames.end(), [&name](const SpriteFrameData& frame){
        return frame.name == name;
    }), img.frames.end());
}

void Image::setFrame(int id){
    ImageComponent& img = getComponent<ImageComponent>();

    if (id >= 0 && (size_t)id < img.frames.size()){
        applyFrame(img.frames[id]);
    }else{
        Log::error("Cannot use invalid image frame: %i", id);
    }
}

void Image::setFrame(const std::string& name){
    ImageComponent& img = getComponent<ImageComponent>();

    for (const SpriteFrameData& frame : img.frames){
        if (frame.name == name){
            applyFrame(frame);
            return;
        }
    }
    Log::error("Cannot use nonexistent image frame: %s", name.c_str());
}

void Image::startAnimation(std::vector<int> frames, std::vector<int> framesTime, bool loop){
    if (frames.empty() || framesTime.empty()){
        stopAnimation();
        Log::error("Cannot start image animation without frames or intervals");
        return;
    }

    if (!animation){
        animation = std::make_shared<SpriteAnimation>(scene);
        animation->setTarget(entity);
    }

    animation->setAnimation(std::move(frames), std::move(framesTime), loop);
    animation->restart();
}

void Image::startAnimation(std::initializer_list<int> frames, std::initializer_list<int> framesTime, bool loop){
    startAnimation(std::vector<int>(frames), std::vector<int>(framesTime), loop);
}

void Image::startAnimation(int startFrame, int endFrame, int interval, bool loop){
    const int last = std::min(endFrame, (int)getComponent<ImageComponent>().frames.size() - 1);
    std::vector<int> frames;
    for (int id = startFrame; id >= 0 && id <= last; id++){
        frames.push_back(id);
    }

    startAnimation(std::move(frames), {interval}, loop);
}

void Image::startAnimation(const std::string& name, int interval, bool loop){
    const std::vector<SpriteFrameData>& all = getComponent<ImageComponent>().frames;
    std::vector<int> frames;
    for (size_t id = 0; id < all.size(); id++){
        if (all[id].name.find(name) != std::string::npos){
            frames.push_back((int)id);
        }
    }

    startAnimation(std::move(frames), {interval}, loop);
}

void Image::pauseAnimation(){
    if (animation){
        animation->pause();
    }
}

void Image::resumeAnimation(){
    if (animation){
        animation->start();
    }
}

void Image::stopAnimation(){
    if (animation){
        animation->stop();
    }
}

void Image::setColor(Vector4 color){
    UIComponent& ui = getComponent<UIComponent>();

    ui.color = Color::sRGBToLinear(color);
}

void Image::setColor(const float red, const float green, const float blue, const float alpha){
    setColor(Vector4(red, green, blue, alpha));
}

void Image::setColor(const float red, const float green, const float blue){
    setColor(Vector4(red, green, blue, getColor().w));
}

void Image::setAlpha(const float alpha){
    Vector4 color = getColor();
    setColor(Vector4(color.x, color.y, color.z, alpha));
}

Vector4 Image::getColor() const{
    UIComponent& ui = getComponent<UIComponent>();

    return Color::linearTosRGB(ui.color);
}

float Image::getAlpha() const{
    return getColor().w;
}

void Image::setFlipY(bool flipY){
    UIComponent& ui = getComponent<UIComponent>();
    ImageComponent& img = getComponent<ImageComponent>();

    ui.automaticFlipY = false;
    if (ui.flipY != flipY){
        ui.flipY = flipY;

        img.needUpdatePatches = true;
    }
}

bool Image::isFlipY() const{
    UIComponent& ui = getComponent<UIComponent>();

    return ui.flipY;
}

AABB Image::getAABB() const{
    UIComponent& ui = getComponent<UIComponent>();

    return ui.aabb;
}

AABB Image::getWorldAABB() const{
    UIComponent& ui = getComponent<UIComponent>();

    return ui.worldAABB;
}

void Image::setShader(const std::string& path){
    UIComponent& ui = getComponent<UIComponent>();

    if (ui.shader != path){
        ui.shader = path;

        ui.needReload = true;
    }
}

std::string Image::getShader() const{
    UIComponent& ui = getComponent<UIComponent>();

    return ui.shader;
}

void Image::setShaderUniform(const std::string& name, const Vector4& value){
    UIComponent& ui = getComponent<UIComponent>();

    ShaderUniforms::set(ui.shaderUniforms, name, value);
    ui.needUpdateShaderUniforms = true;
}

void Image::setShaderUniform(const std::string& name, const Vector3& value){
    setShaderUniform(name, Vector4(value.x, value.y, value.z, 0.0f));
}

void Image::setShaderUniform(const std::string& name, const Vector2& value){
    setShaderUniform(name, Vector4(value.x, value.y, 0.0f, 0.0f));
}

void Image::setShaderUniform(const std::string& name, float value){
    setShaderUniform(name, Vector4(value, 0.0f, 0.0f, 0.0f));
}

Vector4 Image::getShaderUniform(const std::string& name) const{
    UIComponent& ui = getComponent<UIComponent>();

    return ShaderUniforms::get(ui.shaderUniforms, name);
}

bool Image::removeShaderUniform(const std::string& name){
    UIComponent& ui = getComponent<UIComponent>();

    if (!ShaderUniforms::remove(ui.shaderUniforms, name))
        return false;

    ui.needUpdateShaderUniforms = true;
    return true;
}

void Image::setShaderTexture(const std::string& name, const Texture& texture){
    UIComponent& ui = getComponent<UIComponent>();

    const Texture* current = ShaderTextures::find(ui.shaderTextures, name);
    if (current && *current == texture)
        return;

    ShaderTextures::set(ui.shaderTextures, name, texture);
    ui.needUpdateTexture = true;
}

Texture Image::getShaderTexture(const std::string& name) const{
    UIComponent& ui = getComponent<UIComponent>();

    return ShaderTextures::get(ui.shaderTextures, name);
}
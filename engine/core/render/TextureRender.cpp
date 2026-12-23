// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "TextureRender.h"
#include "Engine.h"

using namespace doriax;

TextureRender::TextureRender(){
 }

TextureRender::TextureRender(const TextureRender& rhs) noexcept : backend(rhs.backend), transparent(rhs.transparent) { }

TextureRender& TextureRender::operator=(const TextureRender& rhs) noexcept { 
    backend = rhs.backend;
    transparent = rhs.transparent;
    return *this; 
}

TextureRender::~TextureRender(){
    //Cannot destroy because its a handle
}

bool TextureRender::createTexture(
                const std::string& label, int width, int height,
                ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], 
                TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV, bool hasMipmaps, bool inParts){
    if (Engine::isViewLoaded() && !isCreated())
        return backend.createTexture(label, width, height, colorFormat, type, numFaces, data, size, minFilter, magFilter, wrapU, wrapV, hasMipmaps, inParts);
    else
        return false;
}

bool TextureRender::isUploading(TextureData& data) const{
    return backend.isUploading(data);
}

bool TextureRender::uploadPart(TextureData& data){
    return Engine::isViewLoaded() && backend.uploadPart(data);
}

bool TextureRender::replaceTexture(
                const std::string& label, int width, int height,
                ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], bool hasMipmaps){
    if (Engine::isViewLoaded())
        return backend.replaceTexture(label, width, height, colorFormat, type, numFaces, data, size, hasMipmaps);
    else
        return false;
}

bool TextureRender::createTextureCubeWithMips(
                const std::string& label, int width,
                ColorFormat colorFormat, int numMipmaps, void* data[], size_t size[],
                TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV){
    if (Engine::isViewLoaded() && !isCreated())
        return backend.createTextureCubeWithMips(label, width, colorFormat, numMipmaps, data, size, minFilter, magFilter, wrapU, wrapV);
    else
        return false;
}

bool TextureRender::createFramebufferTexture(
                TextureType type, bool depth, bool shadowMap, int width, int height,
                TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV,
                ColorFormat colorFormat, int numMipmaps){
    if (Engine::isViewLoaded() && !isCreated())
        return backend.createFramebufferTexture(type, depth, shadowMap, width, height, minFilter, magFilter, wrapU, wrapV, colorFormat, numMipmaps);
    else
        return false;
}

bool TextureRender::supportsStorageImage(ColorFormat format, bool readWrite){
    return SokolTexture::supportsStorageImage(format, readWrite);
}

bool TextureRender::createStorageImage(const std::string& label, int width, int height, ColorFormat format){
    return Engine::isViewLoaded() && !isCreated() && backend.createStorageImage(label, width, height, format);
}

bool TextureRender::createStorageImage3D(const std::string& label, int width, int height, int depth, ColorFormat format){
    return Engine::isViewLoaded() && !isCreated() && backend.createStorageImage(label, width, height, format, TextureType::TEXTURE_3D, depth);
}

bool TextureRender::createDynamicTexture(const std::string& label, int width, int height){
    return Engine::isViewLoaded() && !isCreated() &&
        backend.createDynamicTexture(label, width, height);
}

bool TextureRender::createDynamicTexture(const std::string& label, int width, int height, ColorFormat colorFormat,
        TextureFilter filter, TextureWrap wrap){
    return Engine::isViewLoaded() && !isCreated() &&
        backend.createDynamicTexture(label, width, height, colorFormat, filter, wrap);
}

bool TextureRender::createDynamicTextureArray(const std::string& label, int width, int height, int layers, int numMipmaps,
        TextureFilter minFilter, TextureWrap wrap){
    return Engine::isViewLoaded() && !isCreated() &&
        backend.createDynamicTextureArray(label, width, height, layers, numMipmaps, minFilter, wrap);
}

void TextureRender::updateTexture(const void* data, size_t size){
    backend.updateTexture(data, size);
}

void TextureRender::destroyTexture(){
    backend.destroyTexture();
}

uint32_t TextureRender::getGLHandler() const{
    return backend.getGLHandler();
}

const void* TextureRender::getMetalHandler() const{
    return backend.getMetalHandler();
}

const void* TextureRender::getD3D11Handler() const{
    return backend.getD3D11Handler();
}

const void* TextureRender::getVulkanHandler() const{
    return backend.getVulkanHandler();
}

const void* TextureRender::getVulkanImageHandler() const{
    return backend.getVulkanImageHandler();
}

uint32_t TextureRender::getViewId() const{
    return backend.getViewId();
}

bool TextureRender::isViewValid(uint32_t viewId){
    return SokolTexture::isViewValid(viewId);
}

void TextureRender::setVulkanViewDestroyHook(void (*hook)(const void* view)){
    SokolTexture::setVulkanViewDestroyHook(hook);
}

bool TextureRender::isCreated(){
    return backend.isCreated();
}

ColorFormat TextureRender::getColorFormat(){
    return backend.getColorFormat();
}

void TextureRender::setTransparent(bool transparent){
    this->transparent = transparent;
}

bool TextureRender::isTransparent() const{
    return transparent;
}

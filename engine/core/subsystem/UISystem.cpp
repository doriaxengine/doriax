// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "UISystem.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>
#include "Scene.h"
#include "Input.h"
#include "Engine.h"
#include "System.h"
#include "util/STBText.h"
#include "util/StringUtils.h"
#include "util/TextLayout.h"
#include "util/TextStyles.h"
#include "pool/FontPool.h"

using namespace doriax;

static constexpr float UI_DRAG_START_DISTANCE = 4.0f;
static constexpr double UI_DOUBLE_CLICK_TIME = 0.3;
static constexpr double UI_HINT_DELAY = 0.5;
// widest box of a hint, in letters of its size
static constexpr float UI_HINT_WIDTH = 24.0f;
// speed left of a scroll one second after the pointer let it go
static constexpr float UI_SCROLL_DECELERATION = 0.135f;
static constexpr float UI_SCROLL_MIN_SPEED = 10.0f;
// how fast the speed of a scroll follows the pointer, per second
static constexpr float UI_SCROLL_SPEED_RATE = 10.0f;
// speed of a view a selection leaves, per pixel beyond it
static constexpr float UI_SCROLL_SELECTION_RATE = 8.0f;
static constexpr float UI_SCROLL_MIN_BAR = 24.0f;

// zero for what a scale of zero hides
static float removeScale(float value, float scale){
    return (scale != 0.0f) ? value / scale : 0.0f;
}

// a way on the canvas in the units of an element, turned or mirrored
static Vector2 toLocalVector(const Matrix4& matrix, const Vector2& value){
    const float determinant = matrix[0][0] * matrix[1][1] - matrix[1][0] * matrix[0][1];

    return Vector2(removeScale(value.x * matrix[1][1] - value.y * matrix[1][0], determinant), removeScale(value.y * matrix[0][0] - value.x * matrix[0][1], determinant));
}

// from its top left corner
static Vector2 toLocalPoint(const Transform& transform, float x, float y){
    return toLocalVector(transform.modelMatrix, Vector2(x - transform.worldPosition.x, y - transform.worldPosition.y));
}

// the far sides belong to what comes after
static bool containsPoint(const Rect& rect, const Vector2& point){
    return point.x >= rect.getX() && point.x < rect.getX() + rect.getWidth() && point.y >= rect.getY() && point.y < rect.getY() + rect.getHeight();
}

static CursorType getEdgeCursor(PanelEdge edge){
    switch (edge){
        case PanelEdge::RIGHT:
        case PanelEdge::LEFT: return CursorType::RESIZE_EW;
        case PanelEdge::RIGHT_BOTTOM: return CursorType::RESIZE_NWSE;
        case PanelEdge::LEFT_BOTTOM: return CursorType::RESIZE_NESW;
        case PanelEdge::BOTTOM: return CursorType::RESIZE_NS;
        default: return CursorType::ARROW;
    }
}

// without margins when it has none
static const ImageComponent& getImage(Scene* scene, Entity entity){
    static const ImageComponent none;
    const ImageComponent* img = scene->findComponent<ImageComponent>(entity);

    return img ? *img : none;
}

// screen space, y grows down
static Vector2 getNavigationAxis(NavigationDirection direction){
    switch (direction){
        case NavigationDirection::UP: return Vector2(0, -1);
        case NavigationDirection::DOWN: return Vector2(0, 1);
        case NavigationDirection::LEFT: return Vector2(-1, 0);
        case NavigationDirection::RIGHT: return Vector2(1, 0);
        default: return Vector2(0, 0);
    }
}

UISystem::UISystem(Scene* scene): SubSystem(scene){
    signature.set(scene->getComponentId<UILayoutComponent>());

    eventId.clear();
    lastUIFromClick = NULL_ENTITY;
    textEditSelecting = NULL_ENTITY;
    selectedText = NULL_ENTITY;
    hoverUpdates = 0;
    hoveredLinkText = NULL_ENTITY;
    hintText = NULL_ENTITY;
    hoveredHint = -1;
    hintTime = 0.0;
    hintBox = NULL_ENTITY;
    lastClickTime = -1.0;

    navigating = false;
    navigationFocus = NULL_ENTITY;
    submitButton = NULL_ENTITY;
    focusRequest = 0;

    anchorReferenceWidth = 0;
    anchorReferenceHeight = 0;

    pendingImages = false;
    unloadedImages = false;
    pendingHighSurrogate = 0;
}

UISystem::~UISystem(){
}

// cuts one axis of the nine patches, texture included
static void cutPatches(float pos[4], float tex[4], float low, float high){
    float cutPos[4];
    float cutTex[4];

    for (int i = 0; i < 4; i++){
        cutPos[i] = std::clamp(pos[i], low, high);
        cutTex[i] = tex[i];
        if (cutPos[i] == pos[i]) continue;
        for (int p = 0; p < 3; p++){
            if (pos[p + 1] > pos[p] && cutPos[i] >= pos[p] && cutPos[i] <= pos[p + 1]){
                cutTex[i] = tex[p] + (tex[p + 1] - tex[p]) * (cutPos[i] - pos[p]) / (pos[p + 1] - pos[p]);
                break;
            }
        }
    }

    for (int i = 0; i < 4; i++){
        pos[i] = cutPos[i];
        tex[i] = cutTex[i];
    }
}

bool UISystem::createImagePatches(Entity entity, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout){
    // before the first load, see RenderSystem::loadUI
    ui.texture.setAlphaBorderAuto(true);

    // one on screen changes its shape with its texture
    if (ui.loaded && ui.needUpdateTexture && Engine::isDeferredLoading() && !ui.texture.isFramebuffer() && !ui.texture.isReady()){
        return false;
    }

    unsigned int texWidth = ui.texture.getWidth();
    unsigned int texHeight = ui.texture.getHeight();

    if ((texWidth == 0 || texHeight == 0) && !ui.texture.empty()){
        // Reuse cached texture metadata when available. Reloading here is only
        // needed for first-time loads, not when resize just rebuilds patches.
        TextureLoadResult texResult = ui.texture.load();
        if (texResult.state == ResourceLoadState::Finished){
            texWidth = ui.texture.getWidth();
            texHeight = ui.texture.getHeight();
        }else if (texResult.state == ResourceLoadState::Loading){
            return false;
        }
    }

    if (texWidth == 0 || texHeight == 0){
        texWidth = layout.width;
        texHeight = layout.height;
    }

    // the part of the texture in use, and its size in pixels before a trim
    const SpriteFrameData frame = getShownFrame(entity, img, ui);
    const Rect rect = frame.rect.normalized(texWidth, texHeight);
    const bool trimmed = frame.region.getWidth() > 0 && frame.region.getHeight() > 0;
    const Rect region = trimmed ? frame.region : Rect(0, 0, 1, 1);
    float frameWidth = texWidth * std::fabs(rect.getWidth()) / region.getWidth();
    float frameHeight = texHeight * std::fabs(rect.getHeight()) / region.getHeight();

    if (layout.width == 0 && layout.height == 0){
        layout.width = (unsigned int)std::lround(frameWidth);
        layout.height = (unsigned int)std::lround(frameHeight);
    }

    ui.primitiveType = PrimitiveType::TRIANGLES;

    ui.buffer.clear();
    ui.buffer.addAttribute(AttributeType::POSITION, 3);
    ui.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    ui.buffer.addAttribute(AttributeType::COLOR, 4);
    ui.buffer.setUsage(BufferUsage::DYNAMIC);

    ui.indices.clear();
    ui.indices.setUsage(BufferUsage::DYNAMIC);

    // an empty part still needs a size to divide by
    frameWidth = std::max(frameWidth, 1.0f);
    frameHeight = std::max(frameHeight, 1.0f);

    float texCutRatioW = 1.0 / frameWidth * img.textureScaleFactor;
    float texCutRatioH = 1.0 / frameHeight * img.textureScaleFactor;

    float x0 = texCutRatioW;
    float x1 = 1.0-texCutRatioW;
    float y0 = texCutRatioH;
    float y1 = 1.0-texCutRatioH;

    // margins that do not fit the image shrink, or the corners would cross
    const PatchBorder border = img.getPatchBorder();
    float marginWidth = border.left + border.right;
    float marginHeight = border.top + border.bottom;
    float fitX = marginWidth > layout.width ? layout.width / marginWidth : 1.0f;
    float fitY = marginHeight > layout.height ? layout.height / marginHeight : 1.0f;

    // columns and rows of the nine patches
    float posX[4] = {0, border.left * fitX, layout.width - border.right * fitX, (float)layout.width};
    float posY[4] = {0, border.top * fitY, layout.height - border.bottom * fitY, (float)layout.height};
    float texX[4] = {x0, img.patchMarginLeft/frameWidth, x1-(img.patchMarginRight/frameWidth), x1};
    float texY[4] = {y0, img.patchMarginTop/frameHeight, y1-(img.patchMarginBottom/frameHeight), y1};

    if (trimmed){
        const float top = ui.flipY ? 1.0f - region.getY() - region.getHeight() : region.getY();
        cutPatches(texX, posX, region.getX(), region.getX() + region.getWidth());
        cutPatches(texY, posY, top, top + region.getHeight());
    }

    float fill = std::clamp(img.fillAmount, 0.0f, 1.0f);
    if (fill < 1.0f){
        if (img.fillDirection == ImageFillDirection::LEFT_TO_RIGHT){
            cutPatches(posX, texX, 0, layout.width * fill);
        }else if (img.fillDirection == ImageFillDirection::RIGHT_TO_LEFT){
            cutPatches(posX, texX, layout.width * (1.0f - fill), layout.width);
        }else if (img.fillDirection == ImageFillDirection::TOP_TO_BOTTOM){
            cutPatches(posY, texY, 0, layout.height * fill);
        }else if (img.fillDirection == ImageFillDirection::BOTTOM_TO_TOP){
            cutPatches(posY, texY, layout.height * (1.0f - fill), layout.height);
        }
    }

    // from shares of the frame to shares of the texture
    for (int i = 0; i < 4; i++){
        if (ui.flipY) texY[i] = 1.0 - texY[i];
        texX[i] = rect.getX() + (texX[i] - region.getX()) / region.getWidth() * rect.getWidth();
        texY[i] = rect.getY() + (texY[i] - region.getY()) / region.getHeight() * rect.getHeight();
    }

    // column and row of each vertex
    static const int patchX[16] = {0, 3, 3, 0, 1, 2, 2, 1, 1, 0, 2, 3, 2, 3, 1, 0};
    static const int patchY[16] = {0, 0, 3, 3, 1, 1, 2, 2, 0, 1, 0, 1, 3, 2, 3, 2};

    Attribute* atrVertex = ui.buffer.getAttribute(AttributeType::POSITION);
    Attribute* atrTexcoord = ui.buffer.getAttribute(AttributeType::TEXCOORD1);

    for (int i = 0; i < 16; i++){
        ui.buffer.addVector3(atrVertex, Vector3(posX[patchX[i]], posY[patchY[i]], 0));
    }
    for (int i = 0; i < 16; i++){
        ui.buffer.addVector2(atrTexcoord, Vector2(texX[patchX[i]], texY[patchY[i]]));
    }

    Attribute* atrColor = ui.buffer.getAttribute(AttributeType::COLOR);

    for (int i = 0; i < ui.buffer.getCount(); i++){
        ui.buffer.addVector4(atrColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    }

    static const uint16_t indices_array[] = {
        4,  5,  6, // Center
        4,  6,  7,

        0,  8,  4, // Top-left
        0,  4,  9,

        8, 10,  5, // Top
        8,  5,  4,

        10, 1, 11, // Top-right
        10, 11, 5,

        5, 11, 13, // Right
        5, 13,  6,

        6, 13,  2, // Bottom-right
        6,  2, 12,

        7,  6, 12, // Bottom
        7, 12, 14,

        15, 7, 14, // Bottom-left
        15, 14, 3,

        9,  4,  7, // Left
        9,  7, 15
    };

    ui.indices.setValues(
        0, ui.indices.getAttribute(AttributeType::INDEX),
        54, (char*)&indices_array[0], sizeof(uint16_t));

    calculateUIAABB(ui);

    if (ui.loaded)
        ui.needUpdateBuffer = true;

    return true;
}

std::string UISystem::getFontId(const TextComponent& text) const{
    std::string fontId = text.font[0];
    if (fontId.empty())
        fontId = "font";

    //two texts only share an atlas when they fall back the same way
    for (size_t i = 1; i < text.font.size(); i++){
        if (!text.font[i].empty())
            fontId += std::string(";") + text.font[i];
    }

    fontId += std::string("|") + std::to_string(text.fontSize);

    //its sizes and styles do not grow the atlas of the plain texts
    if (text.richText)
        fontId += "|" + text.rich->boldFont + "|" + text.rich->italicFont + "|" + text.rich->boldItalicFont;

    return fontId;
}

std::string UISystem::getFontTextureId(const TextComponent& text) const{
    // Every atlas change gets its own texture. The previous one stays untouched for
    // the texts still using it, instead of being rebuilt while bound, and is
    // released when the last of them is rebuilt.
    return getFontId(text) + std::string("#") + std::to_string(text.stbtext->getAtlasVersion());
}

bool UISystem::isFontAtlasStale(const TextComponent& text) const{
    //another text using the same font can have added glyphs to the atlas
    return text.loaded && text.stbtext && text.stbtext->getAtlasVersion() != text.atlasVersion;
}

void UISystem::syncFontAtlas(TextComponent& text, UIComponent& ui){
    if (!text.stbtext || text.stbtext->getAtlasVersion() == text.atlasVersion)
        return;

    TextureData* atlas = text.stbtext->getTextureData();
    if (!atlas)
        return;

    ui.texture.setData(getFontTextureId(text), *atlas);

    text.atlasVersion = text.stbtext->getAtlasVersion();
    ui.needUpdateTexture = true;
}

bool UISystem::loadFontAtlas(TextComponent& text, UIComponent& ui, UILayoutComponent& layout){
    std::string fontId = getFontId(text);

    text.stbtext = FontPool::get(fontId);
    if (!text.stbtext){
        std::vector<std::string> fallbacks;
        for (size_t i = 1; i < text.font.size(); i++){
            if (!text.font[i].empty())
                fallbacks.push_back(text.font[i]);
        }

        text.stbtext = FontPool::get(fontId, text.font[0], fallbacks, text.fontSize, {text.rich->boldFont, text.rich->italicFont, text.rich->boldItalicFont});
        if (!text.stbtext) {
            Log::error("Cannot load font atlas from: %s", text.font[0].c_str());
            return false;
        }
    }

    //texture is published by syncFontAtlas, after createText rasterized the glyphs
    text.atlasVersion = 0;

    text.needReloadAtlas = false;
    text.loaded = true;

    return true;
}

bool UISystem::loadTextImages(TextComponent& text, std::vector<TextLayout::Image>& images){
    bool finished = true;

    auto load = [&finished](Texture& texture){
        texture.setAlphaBorderAuto(true);
        if (texture.getWidth() == 0 && !texture.empty())
            finished = (texture.load().state != ResourceLoadState::Loading) && finished;
        return texture.getWidth() > 0 && texture.getHeight() > 0;
    };

    std::vector<Texture> imageTextures;
    for (const TextImage& textImage : text.layout->text.images){
        TextLayout::Image image;
        image.texture = -1;

        auto icon = std::find_if(text.rich->icons.begin(), text.rich->icons.end(), [&](const SpriteFrameData& frame) { return frame.name == textImage.name; });
        if (icon != text.rich->icons.end()){
            image.width = icon->rect.getWidth();
            image.height = icon->rect.getHeight();
            // a trimmed frame keeps its height, not its sides
            if (!icon->region.isZero()){
                image.region = Rect(0, icon->region.getY(), 1, icon->region.getHeight());
                image.height /= icon->region.getHeight();
            }
            Texture& iconTexture = text.rich.edit().iconTexture;
            if (load(iconTexture)){
                const float width = iconTexture.getWidth();
                const float height = iconTexture.getHeight();
                image.texture = 0;
                image.rect = Rect(icon->rect.getX() / width, icon->rect.getY() / height, icon->rect.getWidth() / width, icon->rect.getHeight() / height);
            }
        }else if (textImage.name.find('.') != std::string::npos){
            size_t index = 0;
            while (index < imageTextures.size() && imageTextures[index].getPath() != textImage.name){
                index++;
            }
            if (index == imageTextures.size()){
                imageTextures.push_back(Texture(TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE));
                imageTextures.back().setPath(textImage.name);
            }
            if (load(imageTextures[index])){
                image.texture = (int)index + 1;
                image.width = imageTextures[index].getWidth();
                image.height = imageTextures[index].getHeight();
            }
        }else{
            text.layout->text.unknownTags.push_back("[img=" + textImage.name + "]");
        }

        images.push_back(image);
    }
    if (!imageTextures.empty() || !text.rich->imageTextures.empty())
        text.rich.edit().imageTextures = imageTextures;

    return finished;
}

// y0 < y1 in both flipY modes
static void clipTextQuad(TextQuad& quad, const Rect& clip, bool clipWidth, bool clipHeight){
    const float left = clip.getX();
    const float right = clip.getX() + clip.getWidth();
    const float bottom = clip.getY();
    const float top = clip.getY() + clip.getHeight();

    if ((clipWidth && (quad.x1 <= left || quad.x0 >= right)) || (clipHeight && (quad.y1 <= bottom || quad.y0 >= top))){
        quad.x0 = quad.y0 = quad.x1 = quad.y1 = 0.0f;
        return;
    }

    if (clipWidth && quad.x0 < left){
        quad.s0 += (quad.s1 - quad.s0) * (left - quad.x0) / (quad.x1 - quad.x0);
        quad.x0 = left;
    }
    if (clipWidth && quad.x1 > right){
        quad.s1 = quad.s0 + (quad.s1 - quad.s0) * (right - quad.x0) / (quad.x1 - quad.x0);
        quad.x1 = right;
    }
    if (clipHeight && quad.y0 < bottom){
        quad.t0 += (quad.t1 - quad.t0) * (bottom - quad.y0) / (quad.y1 - quad.y0);
        quad.y0 = bottom;
    }
    if (clipHeight && quad.y1 > top){
        quad.t1 = quad.t0 + (quad.t1 - quad.t0) * (top - quad.y0) / (quad.y1 - quad.y0);
        quad.y1 = top;
    }
}

void UISystem::writeTextBuffers(TextComponent& text, UIComponent& ui){
    // changed by the tags it starts or stops reading
    if (text.richText != (ui.buffer.getAttribute(AttributeType::TEXTGLYPH) != NULL)){
        ui.buffer.clearAll();
        ui.needReload = ui.needReload || ui.loadCalled;
    }

    unsigned int maxQuads = std::max(text.maxTextSize, 1u);
    while (maxQuads < textQuads.size()){
        maxQuads *= 2;
    }
    // GPU buffers keep the size they were loaded with
    if (ui.loadCalled && maxQuads * 4 <= ui.minBufferCount){
        maxQuads = ui.minBufferCount / 4;
    }else if (ui.loadCalled){
        ui.needReload = true;
    }

    ui.minBufferCount = maxQuads * 4;
    ui.minIndicesCount = maxQuads * 6;

    ui.buffer.clear();
    ui.buffer.addAttribute(AttributeType::POSITION, 3);
    ui.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    if (text.richText){
        ui.buffer.addAttribute(AttributeType::COLOR, 4);
        ui.buffer.addAttribute(AttributeType::TEXTGLYPH, 4);
    }
    ui.buffer.setUsage(BufferUsage::DYNAMIC);

    ui.aabb = AABB::ZERO;

    std::vector<float>& vertices = textVertices;
    vertices.clear();
    for (const TextQuad& quad : textQuads){
        const float corners[4][4] = {
            {quad.x0, quad.y0, quad.s0, quad.t0}, {quad.x1, quad.y0, quad.s1, quad.t0},
            {quad.x1, quad.y1, quad.s1, quad.t1}, {quad.x0, quad.y1, quad.s0, quad.t1}
        };
        for (const float* corner : corners){
            vertices.insert(vertices.end(), {corner[0], corner[1], 0.0f, corner[2], corner[3]});
            if (text.richText){
                vertices.insert(vertices.end(), {quad.color.x, quad.color.y, quad.color.z, quad.color.w});
                vertices.insert(vertices.end(), {quad.effectX, (float)quad.effectCharacter, (float)quad.effects, quad.texture >= 0 ? 1.0f : 0.0f});
            }
        }

        ui.aabb.merge(Vector3(quad.x0, quad.y0, 0.0f));
        ui.aabb.merge(Vector3(quad.x1, quad.y1, 0.0f));
    }
    ui.needUpdateAABB = true;

    const unsigned int numVertices = (unsigned int)textQuads.size() * 4;
    ui.buffer.importData(vertices.data(), vertices.size() * sizeof(float));
    for (AttributeType type : {AttributeType::POSITION, AttributeType::TEXCOORD1, AttributeType::COLOR, AttributeType::TEXTGLYPH}){
        if (Attribute* attribute = ui.buffer.getAttribute(type))
            attribute->setCount(numVertices);
    }
    ui.buffer.setCount(numVertices);

    static const unsigned int corners[6] = {0, 1, 2, 0, 2, 3};
    auto writeIndices = [&](auto index, AttributeDataType type){
        std::vector<decltype(index)> indices;
        indices.reserve(textQuads.size() * 6);
        for (size_t i = 0; i < textQuads.size() * 6; i++){
            indices.push_back((decltype(index))(i / 6 * 4 + corners[i % 6]));
        }

        ui.indices.clear();
        ui.indices.setUsage(BufferUsage::DYNAMIC);
        ui.indices.addAttribute(AttributeType::INDEX, type, 1, 0);
        ui.indices.setStride(sizeof(index));
        ui.indices.setValues(0, ui.indices.getAttribute(AttributeType::INDEX), (unsigned int)indices.size(), (char*)indices.data(), sizeof(index));
    };
    // a reload follows a change of type, as the size changed
    if (ui.minBufferCount > 65536){
        writeIndices(uint32_t(0), AttributeDataType::UNSIGNED_INT);
    }else{
        writeIndices(uint16_t(0), AttributeDataType::UNSIGNED_SHORT);
    }

    if (ui.loaded)
        ui.needUpdateBuffer = true;
}

bool UISystem::createText(TextComponent& text, UIComponent& ui, UILayoutComponent& layout){

    ui.primitiveType = PrimitiveType::TRIANGLES;

    // a copy of the component has its own
    if (!text.layout || text.layout.use_count() > 1)
        text.layout = std::make_shared<TextLayout>();
    TextLayout& textLayout = *text.layout;

    if (text.richText){
        textLayout.text.parse(text.text, text.align, (float)text.fontSize);
    }else{
        textLayout.text.setPlain(text.text, text.align);
    }
    text.stylesVersion = TextStyles::getVersion();

    // room for a longer text, zero has no limit;
    // a rich text counts the letters it shows, not its tags
    const size_t textSize = text.richText ? textLayout.text.codepoints.size() : StringUtils::countCodepoints(text.text);
    while (text.maxTextSize > 0 && text.maxTextSize < textSize){
        text.maxTextSize *= 2;
    }

    TextLayout::Options options;
    options.fontSize = (float)text.fontSize;
    options.width = (float)layout.width;
    options.fixedWidth = text.fixedWidth;
    options.multiline = text.multiline;
    options.outlineSize = text.outlineSize;
    options.shadow = text.shadowColor.w > 0.0f;
    options.shadowOffset = text.shadowOffset;
    if (text.hoveredLink >= (int)textLayout.text.links.size())
        text.hoveredLink = -1;
    options.hoveredLink = text.hoveredLink;
    options.selectionStart = std::max(std::min(text.selectionAnchor, text.selectionEnd), 0);
    options.selectionEnd = std::max(std::max(text.selectionAnchor, text.selectionEnd), 0);
    options.selectionColor = text.selectionColor;
    const bool finished = loadTextImages(text, options.images);

    // the layout fills the arrays the component keeps
    textLayout.charPositions.swap(text.charPositions);
    textLayout.charExtents.swap(text.charExtents);
    textLayout.build(*text.stbtext, options, textQuads);

    text.charPositions.swap(textLayout.charPositions);
    text.charExtents.swap(textLayout.charExtents);

    if (!text.fixedWidth)
        layout.width = textLayout.width;
    if (!text.fixedHeight)
        layout.height = textLayout.height;

    syncFontAtlas(text, ui);

    float baselineOffsetY = ui.flipY ? (layout.height - textLayout.ascent) : textLayout.ascent;
    float offsetX = text.pivotCentered ? -(layout.width / 2.0f) : 0.0f;
    float offsetY = text.pivotBaseline ? 0.0f : baselineOffsetY;

    // a size not resolved yet would clip every glyph away
    bool clipWidth = text.fixedWidth && layout.width > 0;
    bool clipHeight = text.fixedHeight && layout.height > 0;
    // the layout rect follows the same pivot offset applied to the glyphs
    const Rect clip(offsetX, offsetY - baselineOffsetY, layout.width, layout.height);
    float outlineMargin = text.outlineSize;
    for (const TextStyle& style : textLayout.text.styles){
        outlineMargin = std::max(outlineMargin, style.outlineSize);
    }

    for (TextQuad& quad : textQuads){
        if (ui.flipY){
            std::swap(quad.t0, quad.t1);
            std::swap(quad.y0, quad.y1);
            quad.y0 = -quad.y0;
            quad.y1 = -quad.y1;
        }

        quad.x0 += offsetX;
        quad.x1 += offsetX;
        quad.y0 += offsetY;
        quad.y1 += offsetY;

        if (clipWidth || clipHeight){
            // an edge letter keeps its outline and shadow
            Vector2 margin(0.0f, 0.0f);
            if (quad.layer == TextLayer::OUTLINE || quad.layer == TextLayer::SHADOW)
                margin = Vector2(outlineMargin, outlineMargin);
            if (quad.layer == TextLayer::SHADOW)
                margin += Vector2(std::abs(text.shadowOffset.x), std::abs(text.shadowOffset.y));

            clipTextQuad(quad, Rect(clip.getX() - margin.x, clip.getY() - margin.y, clip.getWidth() + margin.x * 2.0f, clip.getHeight() + margin.y * 2.0f), clipWidth, clipHeight);
        }
    }

    // nothing to draw still needs a buffer
    if (textQuads.empty())
        textQuads.emplace_back();

    writeTextBuffers(text, ui);

    return finished;
}

void UISystem::createButtonObjects(Entity entity, ButtonComponent& button){
    if (button.label != NULL_ENTITY && !scene->findComponent<TextComponent>(button.label)){
        button.label = NULL_ENTITY;
    }

    if (button.label == NULL_ENTITY){
        button.label = scene->createEntity();

        scene->addComponent<Transform>(button.label);
        scene->addComponent<UILayoutComponent>(button.label);
        scene->addComponent<UIComponent>(button.label);
        scene->addComponent<TextComponent>(button.label);

        scene->addEntityChild(entity, button.label, false);

        UIComponent& labelui = scene->getComponent<UIComponent>(button.label);
        UILayoutComponent& labellayout = scene->getComponent<UILayoutComponent>(button.label);

        labelui.color = Vector4(0.0, 0.0, 0.0, 1.0);
        labellayout.ignoreEvents = true;
        labellayout.anchorPreset = AnchorPreset::CENTER;
        labellayout.usingAnchors = true;
    }
}

void UISystem::createPanelObjects(Entity entity, PanelComponent& panel){
    if (panel.headerimage != NULL_ENTITY && !scene->findComponent<ImageComponent>(panel.headerimage)){
        panel.headerimage = NULL_ENTITY;
    }
    if (panel.headercontainer != NULL_ENTITY && !scene->findComponent<UIContainerComponent>(panel.headercontainer)){
        panel.headercontainer = NULL_ENTITY;
    }
    if (panel.headertext != NULL_ENTITY && !scene->findComponent<TextComponent>(panel.headertext)){
        panel.headertext = NULL_ENTITY;
    }
    if (panel.headerimage == NULL_ENTITY){
        panel.headercontainer = NULL_ENTITY;
        panel.headertext = NULL_ENTITY;
    }else if (panel.headercontainer == NULL_ENTITY){
        panel.headertext = NULL_ENTITY;
    }

    if (panel.headerimage == NULL_ENTITY){
        panel.headerimage = scene->createEntity();

        scene->addComponent<Transform>(panel.headerimage);
        scene->addComponent<UILayoutComponent>(panel.headerimage);
        scene->addComponent<UIComponent>(panel.headerimage);
        scene->addComponent<ImageComponent>(panel.headerimage);

        scene->addEntityChild(entity, panel.headerimage, false);

        UIComponent& headerui = scene->getComponent<UIComponent>(panel.headerimage);
        UILayoutComponent& headerimagelayout = scene->getComponent<UILayoutComponent>(panel.headerimage);

        headerui.color = Vector4(0, 0, 0, 0);
        headerimagelayout.ignoreEvents = true;
        headerimagelayout.ignoreScissor = true;
        headerimagelayout.usingAnchors = true;
        // same of TOP_WIDE
        headerimagelayout.anchorPointLeft = 0;
        headerimagelayout.anchorPointTop = 0;
        headerimagelayout.anchorPointRight = 1;
        headerimagelayout.anchorPointBottom = 0;
    }
    if (panel.headercontainer == NULL_ENTITY){
        panel.headercontainer = scene->createEntity();

        scene->addComponent<Transform>(panel.headercontainer);
        scene->addComponent<UILayoutComponent>(panel.headercontainer);
        scene->addComponent<UIContainerComponent>(panel.headercontainer);

        scene->addEntityChild(panel.headerimage, panel.headercontainer, false);

        UIContainerComponent& containerui = scene->getComponent<UIContainerComponent>(panel.headercontainer);
        UILayoutComponent& containerlayout = scene->getComponent<UILayoutComponent>(panel.headercontainer);

        containerlayout.ignoreEvents = true;
        containerlayout.anchorPreset = AnchorPreset::FULL_LAYOUT;
        containerlayout.ignoreScissor = true;
        containerlayout.usingAnchors = true;
        containerui.type = ContainerType::HORIZONTAL;
    }
    if (panel.headertext == NULL_ENTITY){
        panel.headertext = scene->createEntity();

        scene->addComponent<Transform>(panel.headertext);
        scene->addComponent<UILayoutComponent>(panel.headertext);
        scene->addComponent<UIComponent>(panel.headertext);
        scene->addComponent<TextComponent>(panel.headertext);

        scene->addEntityChild(panel.headercontainer, panel.headertext, false);

        UIComponent& titleui = scene->getComponent<UIComponent>(panel.headertext);
        UILayoutComponent& titlelayout = scene->getComponent<UILayoutComponent>(panel.headertext);

        titleui.color = Vector4(0.0, 0.0, 0.0, 1.0);
        titlelayout.ignoreEvents = true;
        titlelayout.anchorPreset = panel.titleAnchorPreset;
        //titlelayout.ignoreScissor = true; // to hide header text in small panels
        titlelayout.usingAnchors = true;
    }
}

void UISystem::createScrollbarObjects(Entity entity, ScrollbarComponent& scrollbar){
    if (scrollbar.bar != NULL_ENTITY && !scene->findComponent<ImageComponent>(scrollbar.bar)){
        scrollbar.bar = NULL_ENTITY;
    }

    if (scrollbar.bar == NULL_ENTITY){
        scrollbar.bar = scene->createEntity();

        scene->addComponent<Transform>(scrollbar.bar);
        scene->addComponent<UILayoutComponent>(scrollbar.bar);
        scene->addComponent<UIComponent>(scrollbar.bar);
        scene->addComponent<ImageComponent>(scrollbar.bar);

        scene->addEntityChild(entity, scrollbar.bar, false);

        UILayoutComponent& barlayout = scene->getComponent<UILayoutComponent>(scrollbar.bar);

        barlayout.ignoreEvents = true;
    }
}

void UISystem::createScrollViewObjects(Entity entity, ScrollViewComponent& view){
    for (ScrollbarType type : {ScrollbarType::VERTICAL, ScrollbarType::HORIZONTAL}){
        Entity& bar = (type == ScrollbarType::VERTICAL) ? view.verticalBar : view.horizontalBar;
        if (bar != NULL_ENTITY && !scene->findComponent<ScrollbarComponent>(bar)){
            bar = NULL_ENTITY;
        }
        if (bar == NULL_ENTITY){
            bar = scene->createEntity();

            scene->addComponent<Transform>(bar);
            scene->addComponent<UILayoutComponent>(bar);
            scene->addComponent<UIComponent>(bar);
            scene->addComponent<ImageComponent>(bar);
            scene->addComponent<ScrollbarComponent>(bar);

            scene->addEntityChild(entity, bar, false);

            ScrollbarComponent& scrollbar = scene->getComponent<ScrollbarComponent>(bar);
            scrollbar.type = type;
            createScrollbarObjects(bar, scrollbar);

            UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(bar);
            layout.width = 10;
            layout.height = 10;
            layout.anchorPreset = (type == ScrollbarType::VERTICAL) ? AnchorPreset::RIGHT_WIDE : AnchorPreset::BOTTOM_WIDE;
            layout.usingAnchors = true;

            scene->getComponent<UIComponent>(bar).color = Vector4(0.0f, 0.0f, 0.0f, 0.25f);
            scene->getComponent<UIComponent>(scrollbar.bar).color = Vector4(0.45f, 0.45f, 0.5f, 1.0f);
        }
    }
}

void UISystem::createProgressbarObjects(Entity entity, ProgressbarComponent& progressbar){
    if (progressbar.fill != NULL_ENTITY && !scene->findComponent<ImageComponent>(progressbar.fill)){
        progressbar.fill = NULL_ENTITY;
    }

    if (progressbar.fill == NULL_ENTITY){
        progressbar.fill = scene->createEntity();

        scene->addComponent<Transform>(progressbar.fill);
        scene->addComponent<UILayoutComponent>(progressbar.fill);
        scene->addComponent<UIComponent>(progressbar.fill);
        scene->addComponent<ImageComponent>(progressbar.fill);

        scene->addEntityChild(entity, progressbar.fill, false);

        UILayoutComponent& filllayout = scene->getComponent<UILayoutComponent>(progressbar.fill);

        filllayout.ignoreEvents = true;
    }
}

void UISystem::createTextEditObjects(Entity entity, TextEditComponent& textedit){
    if (textedit.text != NULL_ENTITY && !scene->findComponent<TextComponent>(textedit.text)){
        textedit.text = NULL_ENTITY;
    }
    if (textedit.selection != NULL_ENTITY && !scene->findComponent<PolygonComponent>(textedit.selection)){
        textedit.selection = NULL_ENTITY;
    }
    if (textedit.cursor != NULL_ENTITY && !scene->findComponent<PolygonComponent>(textedit.cursor)){
        textedit.cursor = NULL_ENTITY;
    }

    if (textedit.text == NULL_ENTITY){
        textedit.text = scene->createEntity();

        scene->addComponent<Transform>(textedit.text);
        scene->addComponent<UILayoutComponent>(textedit.text);
        scene->addComponent<UIComponent>(textedit.text);
        scene->addComponent<TextComponent>(textedit.text);

        scene->addEntityChild(entity, textedit.text, false);

        UILayoutComponent& textlayout = scene->getComponent<UILayoutComponent>(textedit.text);
        UIComponent& textui = scene->getComponent<UIComponent>(textedit.text);
        textui.color = Vector4(0.0, 0.0, 0.0, 1.0);
        textlayout.ignoreEvents = true;
    }

    if (textedit.selection == NULL_ENTITY){
        textedit.selection = scene->createEntity();

        scene->addComponent<Transform>(textedit.selection);
        scene->addComponent<UILayoutComponent>(textedit.selection);
        scene->addComponent<UIComponent>(textedit.selection);
        scene->addComponent<PolygonComponent>(textedit.selection);

        scene->addEntityChild(entity, textedit.selection, false);

        UILayoutComponent& selectionlayout = scene->getComponent<UILayoutComponent>(textedit.selection);
        selectionlayout.ignoreEvents = true;
    }

    if (textedit.cursor == NULL_ENTITY){
        textedit.cursor = scene->createEntity();

        scene->addComponent<Transform>(textedit.cursor);
        scene->addComponent<UILayoutComponent>(textedit.cursor);
        scene->addComponent<UIComponent>(textedit.cursor);
        scene->addComponent<PolygonComponent>(textedit.cursor);

        scene->addEntityChild(entity, textedit.cursor, false);

        UILayoutComponent& cursorlayout = scene->getComponent<UILayoutComponent>(textedit.cursor);

        cursorlayout.ignoreEvents = true;
    }
}

static bool hasButtonTexture(const Texture& texture){
    return !texture.empty() && (!texture.getId().empty() || texture.isFramebuffer());
}

// keyboard and gamepad focus looks like a hover
bool UISystem::isButtonHighlighted(const ButtonComponent& button, const UIComponent& ui) const{
    return navigating ? (ui.focused && button.focusable) : button.hovered;
}

// a state without its own texture keeps the normal one
std::pair<const Texture&, const SpriteFrameData&> UISystem::getButtonLook(const ButtonComponent& button, const UIComponent& ui) const{
    static const SpriteFrameData none = SpriteFrameData::none();
    const auto look = [&](const Texture& texture, const SpriteFrameData& frame) -> std::pair<const Texture&, const SpriteFrameData&>{
        return {hasButtonTexture(texture) ? texture : button.textureNormal, frame};
    };

    if (button.disabled) return look(button.textureDisabled, button.frameDisabled);
    if (button.pressed) return look(button.texturePressed, button.framePressed);
    if (isButtonHighlighted(button, ui)) return look(button.textureHovered, button.frameHovered);
    return {button.textureNormal, none};
}

SpriteFrameData UISystem::getShownFrame(Entity entity, const ImageComponent& img, const UIComponent& ui) const{
    if (const ButtonComponent* button = scene->findComponent<ButtonComponent>(entity)){
        const auto [texture, frame] = getButtonLook(*button, ui);
        if (!frame.rect.isZero()) return frame;
        // a frame of the normal sheet is no part of another texture
        if (!img.frame.name.empty() && texture != button->textureNormal) return ImageComponent().frame;
    }
    return img.frame;
}

void UISystem::applyButtonVisual(Entity entity, ButtonComponent& button, UIComponent& ui, bool transition){
    const Texture& texture = getButtonLook(button, ui).first;
    if (ui.texture != texture){
        ui.texture = texture;
        ui.needUpdateTexture = true;
    }
    // the frame too; updateButton() comes after the patches of this frame
    if (ImageComponent* img = scene->findComponent<ImageComponent>(entity)) img->needUpdatePatches = true;

    // the color and scale ease in update() when it is a transition
    button.transitionLeft = transition ? button.transitionTime : 0.0f;
    updateButtonTransition(0, entity, button, ui);
}

// a button still waiting for updateButton gets its look there
void UISystem::refreshButtonVisual(Entity entity){
    ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
    UIComponent* ui = scene->findComponent<UIComponent>(entity);
    if (button && ui && !button->needUpdateButton){
        applyButtonVisual(entity, *button, *ui, true);
    }
}

void UISystem::updateButtonTransition(double dt, Entity entity, ButtonComponent& button, UIComponent& ui){
    Vector4 targetColor = button.colorNormal;
    float targetScale = 1.0f;

    if (button.disabled){
        targetColor = button.colorDisabled;
    }else if (button.pressed){
        targetColor = button.colorPressed;
        targetScale = button.scalePressed;
    }else if (isButtonHighlighted(button, ui)){
        targetColor = button.colorHovered;
        targetScale = button.scaleHovered;
    }

    // a dt / timeLeft step each frame is linear in time
    float t = (button.transitionLeft > dt) ? (float)(dt / button.transitionLeft) : 1.0f;
    button.transitionLeft = std::max(0.0f, button.transitionLeft - (float)dt);

    ui.color = (t < 1.0f) ? ui.color + (targetColor - ui.color) * t : targetColor;
    float scale = (t < 1.0f) ? button.scale + (targetScale - button.scale) * t : targetScale;

    Transform* transform = scene->findComponent<Transform>(entity);
    if (transform && scale != button.scale){
        if (button.scale == 1.0f){
            button.restScale = transform->scale;
        }
        transform->scale = button.restScale * scale;
        transform->needUpdate = true;
        button.scale = scale;
    }
}

void UISystem::updateButton(Entity entity, ButtonComponent& button, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout){
    if (!ui.loaded){
        // resolved here so that the copies swapped into ui.texture already match it
        button.textureNormal.setAlphaBorderAuto(true);
        button.textureHovered.setAlphaBorderAuto(true);
        button.texturePressed.setAlphaBorderAuto(true);
        button.textureDisabled.setAlphaBorderAuto(true);

        // load() is false while it loads asynchronously
        if (button.textureNormal.empty()){
            button.textureNormal = ui.texture;
        }
        Vector4 oldColorNormal = button.colorNormal;
        if (button.colorNormal == Vector4(1.0, 1.0, 1.0, 1.0)){
            button.colorNormal = ui.color;
        }
        if (button.colorHovered == oldColorNormal){
            button.colorHovered = button.colorNormal;
        }
        button.textureNormal.load();
        button.textureHovered.load();
        button.texturePressed.load();
        button.textureDisabled.load();
    }

    if (button.label == NULL_ENTITY || !scene->findComponent<TextComponent>(button.label)){
        applyButtonVisual(entity, button, ui, false);
        return;
    }

    TextComponent& labeltext = scene->getComponent<TextComponent>(button.label);
    UIComponent& labelui = scene->getComponent<UIComponent>(button.label);
    UILayoutComponent& labellayout = scene->getComponent<UILayoutComponent>(button.label);

    labeltext.needUpdateText = true;
    createOrUpdateText(labeltext, labelui, labellayout);

    applyButtonVisual(entity, button, ui, false);
}

void UISystem::updatePanel(Entity entity, PanelComponent& panel, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout){
    const PatchBorder border = img.getPatchBorder();

    if (panel.headerimage != NULL_ENTITY && scene->findComponent<UILayoutComponent>(panel.headerimage)){
        UILayoutComponent& headerimagelayout = scene->getComponent<UILayoutComponent>(panel.headerimage);

        if (panel.defaultHeaderMargin){
            panel.headerMarginLeft = border.left;
            panel.headerMarginRight = border.right;
            panel.headerMarginTop = border.bottom;
            panel.headerMarginBottom = border.bottom;
        }

        headerimagelayout.anchorOffsetLeft = panel.headerMarginLeft;
        headerimagelayout.anchorOffsetTop = panel.headerMarginTop;
        headerimagelayout.anchorOffsetRight = -panel.headerMarginRight;
        headerimagelayout.anchorOffsetBottom = border.top - panel.headerMarginBottom;
    }

    if (panel.headertext != NULL_ENTITY && scene->findComponent<TextComponent>(panel.headertext)){
        UILayoutComponent& titlelayout = scene->getComponent<UILayoutComponent>(panel.headertext);
        UIComponent& titleui = scene->getComponent<UIComponent>(panel.headertext);
        TextComponent& headertext = scene->getComponent<TextComponent>(panel.headertext);

        titlelayout.anchorPreset = panel.titleAnchorPreset;
        headertext.needUpdateText = true;
        createOrUpdateText(headertext, titleui, titlelayout);
    }
}

void UISystem::updateScrollbar(ScrollbarComponent& scrollbar, UILayoutComponent& layout){
    float barSize = scrollbar.barSize;
    float step = scrollbar.step;

    if (barSize > 1){
        barSize = 1;
        step = 0;
    }else if (barSize < 0){
        barSize = 0;
    }

    if (step > 1){
        step = 1;
    }else if (step < 0){
        step = 0;
    }

    bool changed = (step != scrollbar.step);
    scrollbar.barSize = barSize;
    scrollbar.step = step;

    if (scrollbar.bar != NULL_ENTITY && scene->findComponent<UILayoutComponent>(scrollbar.bar)){
        UILayoutComponent& barlayout = scene->getComponent<UILayoutComponent>(scrollbar.bar);

        float innerHeight = std::max(0.0f, (float)layout.height - scrollbar.barMarginTop - scrollbar.barMarginBottom);
        float innerWidth = std::max(0.0f, (float)layout.width - scrollbar.barMarginLeft - scrollbar.barMarginRight);

        float barSizePixel = 0;
        float trackStartNorm = 0;
        float trackEndNorm = 1;
        float halfBarParent = 0;
        unsigned int oldBarWidth = barlayout.width;
        unsigned int oldBarHeight = barlayout.height;

        if (scrollbar.type == ScrollbarType::VERTICAL){
            barSizePixel = innerHeight * scrollbar.barSize;
            barlayout.width = innerWidth;
            barlayout.height = barSizePixel;
            trackStartNorm = layout.height > 0 ? scrollbar.barMarginTop / (float)layout.height : 0;
            trackEndNorm = layout.height > 0 ? 1.0f - scrollbar.barMarginBottom / (float)layout.height : 1;
            halfBarParent = layout.height > 0 ? (barSizePixel / 2.0f) / layout.height : 0;
        }else if (scrollbar.type == ScrollbarType::HORIZONTAL){
            barSizePixel = innerWidth * scrollbar.barSize;
            barlayout.width = barSizePixel;
            barlayout.height = innerHeight;
            trackStartNorm = layout.width > 0 ? scrollbar.barMarginLeft / (float)layout.width : 0;
            trackEndNorm = layout.width > 0 ? 1.0f - scrollbar.barMarginRight / (float)layout.width : 1;
            halfBarParent = layout.width > 0 ? (barSizePixel / 2.0f) / layout.width : 0;
        }

        if (barlayout.width != oldBarWidth || barlayout.height != oldBarHeight){
            barlayout.needUpdateSizes = true;
        }

        float movableStart = trackStartNorm + halfBarParent;
        float movableEnd = trackEndNorm - halfBarParent;
        float pos = movableStart;
        if (movableEnd > movableStart){
            pos = movableStart + scrollbar.step * (movableEnd - movableStart);
        }

        if (scrollbar.type == ScrollbarType::VERTICAL){
            barlayout.anchorPointLeft = 0;
            barlayout.anchorPointTop = pos;
            barlayout.anchorPointRight = 1;
            barlayout.anchorPointBottom = pos;
            barlayout.anchorOffsetLeft = scrollbar.barMarginLeft;
            barlayout.anchorOffsetTop = -floor(barlayout.height / 2.0);
            barlayout.anchorOffsetRight = -scrollbar.barMarginRight;
            barlayout.anchorOffsetBottom = ceil(barlayout.height / 2.0);
        }else if (scrollbar.type == ScrollbarType::HORIZONTAL){
            barlayout.anchorPointLeft = pos;
            barlayout.anchorPointTop = 0;
            barlayout.anchorPointRight = pos;
            barlayout.anchorPointBottom = 1;
            barlayout.anchorOffsetLeft = -floor(barlayout.width / 2.0);
            barlayout.anchorOffsetTop = scrollbar.barMarginTop;
            barlayout.anchorOffsetRight = ceil(barlayout.width / 2.0);
            barlayout.anchorOffsetBottom = -scrollbar.barMarginBottom;
        }
        barlayout.anchorPreset = AnchorPreset::NONE;
        barlayout.usingAnchors = true;
    }

    if (changed)
        scrollbar.onChange.call(step);
}

Vector2 UISystem::getScrollBarsSize(const ScrollViewComponent& view) const{
    const Transform* vertical = scene->findComponent<Transform>(view.verticalBar);
    const Transform* horizontal = scene->findComponent<Transform>(view.horizontalBar);

    Vector2 size(0, 0);
    if (vertical && vertical->visible)
        size.x = scene->getComponent<UILayoutComponent>(view.verticalBar).width;
    if (horizontal && horizontal->visible)
        size.y = scene->getComponent<UILayoutComponent>(view.horizontalBar).height;

    return size;
}

Rect UISystem::getScrollArea(Entity entity){
    const UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
    const PatchBorder border = getImage(scene, entity).getPatchBorder();
    const Vector2 bars = getScrollBarsSize(scene->getComponent<ScrollViewComponent>(entity));

    float width = (float)layout.width - border.left - border.right - bars.x;
    float height = (float)layout.height - border.top - border.bottom - bars.y;

    return Rect(border.left, border.top, std::max(width, 0.0f), std::max(height, 0.0f));
}

// the fewest bars that agree, as each can call the other
void UISystem::fitScrollBars(Entity entity, const ScrollViewComponent& view, Vector2 contentSize){
    Transform* vertical = scene->findComponent<Transform>(view.verticalBar);
    Transform* horizontal = scene->findComponent<Transform>(view.horizontalBar);
    const UILayoutComponent* verticalLayout = scene->findComponent<UILayoutComponent>(view.verticalBar);
    const UILayoutComponent* horizontalLayout = scene->findComponent<UILayoutComponent>(view.horizontalBar);
    const UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
    const PatchBorder border = getImage(scene, entity).getPatchBorder();

    const float width = (float)layout.width - border.left - border.right;
    const float height = (float)layout.height - border.top - border.bottom;
    const float barWidth = verticalLayout ? (float)verticalLayout->width : 0.0f;
    const float barHeight = horizontalLayout ? (float)horizontalLayout->height : 0.0f;

    bool showVertical = view.scrollVertical && !view.autoHideBars;
    bool showHorizontal = view.scrollHorizontal && !view.autoHideBars;
    // from none, a bar only adds the other
    for (int i = 0; i < 3 && view.autoHideBars; i++){
        const bool needVertical = view.scrollVertical && contentSize.y > height - (showHorizontal ? barHeight : 0.0f) + 0.001f;
        const bool needHorizontal = view.scrollHorizontal && contentSize.x > width - (showVertical ? barWidth : 0.0f) + 0.001f;
        if (needVertical == showVertical && needHorizontal == showHorizontal)
            break;
        showVertical = needVertical;
        showHorizontal = needHorizontal;
    }

    if (vertical)
        vertical->visible = showVertical;
    if (horizontal)
        horizontal->visible = showHorizontal;
}

void UISystem::updateScrollViewBar(const ScrollViewComponent& view, Entity bar, float areaSize, float contentSize, float scroll, float maxScroll){
    ScrollbarComponent* scrollbar = scene->findComponent<ScrollbarComponent>(bar);
    if (!scrollbar)
        return;

    float barSize = 1.0f;
    if (maxScroll > 0)
        barSize = std::clamp(areaSize / contentSize, std::min(UI_SCROLL_MIN_BAR / std::max(areaSize, 1.0f), 1.0f), 1.0f);
    float step = (maxScroll > 0) ? scroll / maxScroll : 0.0f;

    if (scrollbar->barSize != barSize || scrollbar->step != step){
        scrollbar->barSize = barSize;
        scrollbar->step = step;
        scrollbar->needUpdateScrollbar = true;
    }
}

void UISystem::updateScrollView(double dt, Entity entity){
    ScrollViewComponent& view = scene->getComponent<ScrollViewComponent>(entity);
    const UILayoutComponent* content = scene->findComponent<UILayoutComponent>(view.content);
    Transform* transform = scene->findComponent<Transform>(view.content);

    Vector2 contentSize(0, 0);
    if (content && transform)
        contentSize = Vector2(content->width * transform->scale.x, content->height * transform->scale.y);

    fitScrollBars(entity, view, contentSize);
    const Rect area = getScrollArea(entity);

    const Vector2 lastMax = view.maxScroll;
    view.maxScroll.x = view.scrollHorizontal ? std::max(contentSize.x - area.getWidth(), 0.0f) : 0.0f;
    view.maxScroll.y = view.scrollVertical ? std::max(contentSize.y - area.getHeight(), 0.0f) : 0.0f;

    if (view.followEnd && view.scroll.x >= lastMax.x && view.maxScroll.x > lastMax.x)
        view.scroll.x = view.maxScroll.x;
    if (view.followEnd && view.scroll.y >= lastMax.y && view.maxScroll.y > lastMax.y)
        view.scroll.y = view.maxScroll.y;

    if (getViewPointer(entity)){
        // smoothed, the pointer moves between two updates or not
        if (dt > 0)
            view.velocity += ((view.scroll - view.lastScroll) / (float)dt - view.velocity) * std::min((float)dt * UI_SCROLL_SPEED_RATE, 1.0f);
    }else if (view.velocity != Vector2(0, 0)){
        view.scroll += view.velocity * (float)dt;
        view.velocity = view.velocity * std::pow(UI_SCROLL_DECELERATION, (float)dt);
        if (view.velocity.length() < UI_SCROLL_MIN_SPEED)
            view.velocity = Vector2(0, 0);
    }

    // a bar in hand leads, at any other time it follows
    const ScrollbarComponent* vertical = scene->findComponent<ScrollbarComponent>(view.verticalBar);
    const ScrollbarComponent* horizontal = scene->findComponent<ScrollbarComponent>(view.horizontalBar);
    if (vertical && vertical->barPointerDown)
        view.scroll.y = vertical->step * view.maxScroll.y;
    if (horizontal && horizontal->barPointerDown)
        view.scroll.x = horizontal->step * view.maxScroll.x;

    const Vector2 scroll(std::clamp(view.scroll.x, 0.0f, view.maxScroll.x), std::clamp(view.scroll.y, 0.0f, view.maxScroll.y));
    if (scroll.x != view.scroll.x)
        view.velocity.x = 0;
    if (scroll.y != view.scroll.y)
        view.velocity.y = 0;
    view.scroll = scroll;

    // the layout moved it by the last limits
    if (transform && transform->parent == entity && view.appliedScroll != scroll){
        transform->position -= Vector3(scroll.x - view.appliedScroll.x, scroll.y - view.appliedScroll.y, 0);
        transform->needUpdate = true;
        view.appliedScroll = scroll;
    }

    updateScrollViewBar(view, view.verticalBar, area.getHeight(), contentSize.y, scroll.y, view.maxScroll.y);
    updateScrollViewBar(view, view.horizontalBar, area.getWidth(), contentSize.x, scroll.x, view.maxScroll.x);

    if (view.lastScroll != scroll){
        view.lastScroll = scroll;
        view.onScroll.call(scroll.x, scroll.y);
    }
}

Entity UISystem::getScrollView(Entity entity) const{
    while (entity != NULL_ENTITY && !scene->findComponent<ScrollViewComponent>(entity)){
        const Transform* transform = scene->findComponent<Transform>(entity);
        entity = transform ? transform->parent : NULL_ENTITY;
    }

    return entity;
}

Entity UISystem::findScrollView(Entity entity, Vector2 offset) const{
    auto moves = [](float offset, float scroll, float maxScroll){
        return (offset < 0 && scroll > 0) || (offset > 0 && scroll < maxScroll);
    };

    while (entity != NULL_ENTITY){
        const ScrollViewComponent* view = scene->findComponent<ScrollViewComponent>(entity);
        if (view && (moves(offset.x, view->scroll.x, view->maxScroll.x) || moves(offset.y, view->scroll.y, view->maxScroll.y)))
            return entity;

        const Transform* transform = scene->findComponent<Transform>(entity);
        entity = transform ? transform->parent : NULL_ENTITY;
    }

    return NULL_ENTITY;
}

bool UISystem::startScrollDrag(Pointer& pointer, Vector2 offset){
    const Entity entity = pointer.pressed;
    // these have a use for the drag, and a finger selects nothing
    UIComponent* ui = scene->findComponent<UIComponent>(entity);
    const bool selects = entity == selectedText && Input::numTouches() == 0;
    if (selects || scene->findComponent<TextEditComponent>(entity) || (ui && (!ui->onDragStart.empty() || !ui->onDrag.empty())))
        return false;

    if (const Transform* transform = scene->findComponent<Transform>(getScrollView(entity)))
        offset = toLocalVector(transform->modelMatrix, offset);
    // along one axis, so a list inside another takes only its own
    const Vector2 along = (std::abs(offset.x) > std::abs(offset.y)) ? Vector2(offset.x, 0) : Vector2(0, offset.y);
    Entity view = findScrollView(entity, along);
    // one at its end can still go back
    if (view == NULL_ENTITY)
        view = findScrollView(entity, along * -1.0f);
    if (view == NULL_ENTITY || !scene->getComponent<ScrollViewComponent>(view).dragScroll)
        return false;

    pointer.draggedView = view;
    pointer.internalGesture = true;

    // what was pressed is let go without a click
    ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
    if (button && ui && button->pressed && !isPressedByOther(entity, pointer)){
        button->pressed = false;
        applyButtonVisual(entity, *button, *ui, true);
        button->onRelease.call();
    }

    return true;
}

const UISystem::Pointer* UISystem::getViewPointer(Entity view) const{
    for (const auto& [id, pointer] : pointers){
        if (pointer.draggedView == view)
            return &pointer;
    }

    return NULL;
}

void UISystem::scrollDrag(const Pointer& pointer, Vector2 pointerDiff){
    // two fingers on a view would move it twice
    if (getViewPointer(pointer.draggedView) != &pointer)
        return;

    ScrollViewComponent* view = scene->findComponent<ScrollViewComponent>(pointer.draggedView);
    const Transform* transform = scene->findComponent<Transform>(pointer.draggedView);
    if (!view || !transform)
        return;

    const Vector2 path = toLocalVector(transform->modelMatrix, pointerDiff);
    view->scroll.x = std::clamp(view->scroll.x - path.x, 0.0f, view->maxScroll.x);
    view->scroll.y = std::clamp(view->scroll.y - path.y, 0.0f, view->maxScroll.y);
}

void UISystem::scrollIntoView(Entity entity){
    const UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
    const Transform* transform = scene->findComponent<Transform>(entity);
    if (!layout || !transform)
        return;

    Rect bounds = transformRectToWorldAxisAligned(Rect(0, 0, layout->width, layout->height), transform->modelMatrix);

    // the start wins for what is larger than the area
    auto getOffset = [](float start, float size, float areaStart, float areaSize){
        const float offset = std::max(start + size - areaStart - areaSize, 0.0f);
        return std::min(offset, start - areaStart);
    };

    for (Entity parent = transform->parent; parent != NULL_ENTITY; parent = scene->getComponent<Transform>(parent).parent){
        const Transform* parentTransform = scene->findComponent<Transform>(parent);
        if (!parentTransform)
            return;
        ScrollViewComponent* view = scene->findComponent<ScrollViewComponent>(parent);
        if (!view || !scene->findComponent<UILayoutComponent>(parent))
            continue;

        const Rect area = transformRectToWorldAxisAligned(getScrollArea(parent), parentTransform->modelMatrix);
        const Vector2 offset(getOffset(bounds.getX(), bounds.getWidth(), area.getX(), area.getWidth()), getOffset(bounds.getY(), bounds.getHeight(), area.getY(), area.getHeight()));

        // a scroll to the end waits for the update that knows where that is
        const Vector2 lastScroll(std::clamp(view->scroll.x, 0.0f, view->maxScroll.x), std::clamp(view->scroll.y, 0.0f, view->maxScroll.y));
        view->scroll.x = std::clamp(lastScroll.x + removeScale(offset.x, parentTransform->worldScale.x), 0.0f, view->maxScroll.x);
        view->scroll.y = std::clamp(lastScroll.y + removeScale(offset.y, parentTransform->worldScale.y), 0.0f, view->maxScroll.y);
        view->velocity = Vector2(0, 0);

        // where it is for the next view out
        bounds.setX(bounds.getX() - (view->scroll.x - lastScroll.x) * parentTransform->worldScale.x);
        bounds.setY(bounds.getY() - (view->scroll.y - lastScroll.y) * parentTransform->worldScale.y);
    }
}

bool UISystem::isInsideScrollViews(Entity entity, float x, float y){
    if (scene->getComponentArray<ScrollViewComponent>()->size() == 0)
        return true;

    Entity child = entity;
    const Transform* transform = scene->findComponent<Transform>(child);
    while (transform && transform->parent != NULL_ENTITY){
        const Entity parent = transform->parent;
        transform = scene->findComponent<Transform>(parent);

        const ScrollViewComponent* view = scene->findComponent<ScrollViewComponent>(parent);
        if (view && transform && scene->findComponent<UILayoutComponent>(parent)){
            const bool bar = child == view->verticalBar || child == view->horizontalBar;
            const Rect area = bar ? getImageClipRect(parent, getImage(scene, parent)) : transformRectToWorldAxisAligned(getScrollArea(parent), transform->modelMatrix);
            if (!containsPoint(area, Vector2(x, y)))
                return false;
        }

        child = parent;
    }

    return true;
}

void UISystem::updateProgressbar(Entity entity, ProgressbarComponent& progressbar, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout){
    if (progressbar.value > 1){
        progressbar.value = 1;
    }else if (progressbar.value < 0){
        progressbar.value = 0;
    }

    if (progressbar.fill == NULL_ENTITY || !scene->findComponent<UILayoutComponent>(progressbar.fill)){
        return;
    }

    UILayoutComponent& filllayout = scene->getComponent<UILayoutComponent>(progressbar.fill);

    // a cropped fill keeps its size and is cut at the value
    bool crop = progressbar.fillMode == ProgressbarFillMode::CROP;
    float size = crop ? 1.0f : progressbar.value;

    if (progressbar.type == ProgressbarType::HORIZONTAL){
        filllayout.anchorPointLeft = 0;
        filllayout.anchorPointTop = 0;
        filllayout.anchorPointRight = size;
        filllayout.anchorPointBottom = 1;
        filllayout.anchorOffsetLeft = progressbar.fillMarginLeft;
        filllayout.anchorOffsetTop = progressbar.fillMarginTop;
        filllayout.anchorOffsetRight = size >= 1.0f ? -progressbar.fillMarginRight : 0;
        filllayout.anchorOffsetBottom = -progressbar.fillMarginBottom;
    }else if (progressbar.type == ProgressbarType::VERTICAL){
        filllayout.anchorPointLeft = 0;
        filllayout.anchorPointTop = 1 - size;
        filllayout.anchorPointRight = 1;
        filllayout.anchorPointBottom = 1;
        filllayout.anchorOffsetLeft = progressbar.fillMarginLeft;
        filllayout.anchorOffsetTop = size >= 1.0f ? progressbar.fillMarginTop : 0;
        filllayout.anchorOffsetRight = -progressbar.fillMarginRight;
        filllayout.anchorOffsetBottom = -progressbar.fillMarginBottom;
    }
    filllayout.anchorPreset = AnchorPreset::NONE;
    filllayout.usingAnchors = true;

    if (ImageComponent* fillimg = scene->findComponent<ImageComponent>(progressbar.fill)){
        // stretched, the fill image keeps the defaults until it is empty
        float amount = crop || progressbar.value == 0.0f ? progressbar.value : 1.0f;
        ImageFillDirection direction = crop && progressbar.type == ProgressbarType::VERTICAL ? ImageFillDirection::BOTTOM_TO_TOP : ImageFillDirection::LEFT_TO_RIGHT;
        if (fillimg->fillAmount != amount || fillimg->fillDirection != direction){
            fillimg->fillAmount = amount;
            fillimg->fillDirection = direction;
            fillimg->needUpdatePatches = true;
        }
    }
}

bool UISystem::textEditHasSelection(const TextEditComponent& textedit) const{
    return textedit.selectionAnchor != textedit.cursorIndex;
}

int UISystem::textEditSelectionStart(const TextEditComponent& textedit) const{
    return std::min(textedit.selectionAnchor, textedit.cursorIndex);
}

int UISystem::textEditSelectionEnd(const TextEditComponent& textedit) const{
    return std::max(textedit.selectionAnchor, textedit.cursorIndex);
}

void UISystem::textEditClampCursor(TextEditComponent& textedit, size_t numCodepoints) const{
    int maxIndex = static_cast<int>(numCodepoints);
    textedit.cursorIndex = std::clamp(textedit.cursorIndex, 0, maxIndex);
    if (!textEditHasSelection(textedit)){
        textedit.selectionAnchor = textedit.cursorIndex;
    }else{
        textedit.selectionAnchor = std::clamp(textedit.selectionAnchor, 0, maxIndex);
    }
}

int UISystem::textEditVisualStep(const TextComponent& text, int cursorIndex, int direction) const{
    size_t numChars = text.charExtents.size();
    if (numChars == 0){
        return cursorIndex + direction;
    }

    //arrows follow the screen, like the click that places the caret. Where the
    //direction changes two stops land on the same pixel and both must stay reachable,
    //so the logical index breaks the tie and keeps the order total
    std::vector<std::pair<float, int>> stops;
    stops.reserve(numChars + 1);

    for (int i = 0; i <= (int)numChars; i++){
        stops.push_back({textEditCursorPixelX(text, i), i});
    }

    std::sort(stops.begin(), stops.end());

    for (size_t i = 0; i < stops.size(); i++){
        if (stops[i].second != cursorIndex)
            continue;

        if (direction < 0){
            return (i > 0) ? stops[i - 1].second : cursorIndex;
        }
        return (i + 1 < stops.size()) ? stops[i + 1].second : cursorIndex;
    }

    return cursorIndex + direction;
}

float UISystem::textEditCursorPixelX(const TextComponent& text, int cursorIndex) const{
    size_t numChars = text.charExtents.size();
    if (numChars == 0){
        return 0;
    }

    //the caret sits after the previous codepoint, which in an RTL run is its left side
    if (cursorIndex > 0){
        const CharExtent& previous = text.charExtents[std::min((size_t)cursorIndex, numChars) - 1];
        return previous.rtl ? previous.left : previous.right;
    }

    const CharExtent& first = text.charExtents[0];
    return first.rtl ? first.right : first.left;
}

int UISystem::textEditFindCursorIndexFromX(const TextComponent& text, float x) const{
    size_t numChars = text.charExtents.size();
    if (numChars == 0){
        return 0;
    }

    //visual order does not follow logical order, the codepoint under the pointer has
    //to be searched for instead of accumulated
    size_t nearest = 0;
    float nearestDistance = std::numeric_limits<float>::max();

    for (size_t i = 0; i < numChars; i++){
        const CharExtent& extent = text.charExtents[i];

        float distance = 0.0f;
        if (x < extent.left){
            distance = extent.left - x;
        }else if (x > extent.right){
            distance = x - extent.right;
        }

        if (distance < nearestDistance){
            nearestDistance = distance;
            nearest = i;
            if (distance == 0.0f)
                break;
        }
    }

    const CharExtent& extent = text.charExtents[nearest];
    float middle = (extent.left + extent.right) * 0.5f;
    bool afterChar = extent.rtl ? (x < middle) : (x > middle);

    return static_cast<int>(afterChar ? nearest + 1 : nearest);
}

void UISystem::textEditSelectionRects(const TextComponent& text, int start, int end, std::vector<Rect>& rects) const{
    rects.clear();

    size_t numChars = text.charExtents.size();
    if (start >= end || numChars == 0){
        return;
    }

    size_t from = std::min((size_t)std::max(start, 0), numChars);
    size_t to = std::min((size_t)std::max(end, 0), numChars);

    //contiguous in logical order can still be several pieces on screen, so the spans
    //are merged by position
    std::vector<Rect> spans;
    for (size_t i = from; i < to; i++){
        const CharExtent& extent = text.charExtents[i];
        if (extent.right <= extent.left)
            continue;

        spans.push_back(Rect(extent.left, extent.y, extent.right - extent.left, 0));
    }

    if (spans.empty()){
        return;
    }

    std::sort(spans.begin(), spans.end(), [](const Rect& a, const Rect& b){
        return a.getX() < b.getX();
    });

    Rect current = spans[0];
    for (size_t i = 1; i < spans.size(); i++){
        float currentRight = current.getX() + current.getWidth();
        if (spans[i].getX() <= currentRight + 0.5f){
            float right = std::max(currentRight, spans[i].getX() + spans[i].getWidth());
            current.setWidth(right - current.getX());
        }else{
            rects.push_back(current);
            current = spans[i];
        }
    }
    rects.push_back(current);
}

std::string UISystem::textEditMaskText(const std::string& text, char maskChar) const{
    return std::string(StringUtils::countCodepoints(text), maskChar);
}

void UISystem::textEditDeleteSelection(TextEditComponent& textedit, TextComponent& text){
    if (!textEditHasSelection(textedit)){
        return;
    }

    StringUtils::eraseCodepointsUtf8(text.text,
        static_cast<size_t>(textEditSelectionStart(textedit)),
        static_cast<size_t>(textEditSelectionEnd(textedit)));
    textedit.cursorIndex = textEditSelectionStart(textedit);
    textedit.selectionAnchor = textedit.cursorIndex;
}

bool UISystem::textEditInsert(TextEditComponent& textedit, TextComponent& text, std::string inserted){
    const size_t selected = static_cast<size_t>(textEditSelectionEnd(textedit) - textEditSelectionStart(textedit));
    const size_t kept = StringUtils::countCodepoints(text.text) - selected;

    size_t count = StringUtils::countCodepoints(inserted);
    const size_t room = (text.maxTextSize > 0) ? std::max((size_t)text.maxTextSize, kept) - kept : count;
    if (count > room){
        StringUtils::eraseCodepointsUtf8(inserted, room, count);
        count = room;
    }
    if (count == 0)
        return false;

    textEditDeleteSelection(textedit, text);
    StringUtils::insertUtf8AtCodepoint(text.text, static_cast<size_t>(textedit.cursorIndex), inserted);
    textedit.cursorIndex += static_cast<int>(count);
    textedit.selectionAnchor = textedit.cursorIndex;

    return true;
}

void UISystem::textEditCopySelection(const TextEditComponent& textedit, const TextComponent& text) const{
    // a password stays in its field
    if (textedit.password || !textEditHasSelection(textedit))
        return;

    std::string copied = text.text;
    StringUtils::eraseCodepointsUtf8(copied, static_cast<size_t>(textEditSelectionEnd(textedit)), StringUtils::countCodepoints(copied));
    StringUtils::eraseCodepointsUtf8(copied, 0, static_cast<size_t>(textEditSelectionStart(textedit)));
    System::instance().setClipboardText(copied);
}

void UISystem::textEditResetBlink(TextEditComponent& textedit) const{
    textedit.cursorBlinkTimer = 0;
    if (Transform* cursortransform = scene->findComponent<Transform>(textedit.cursor)){
        cursortransform->visible = true;
    }
}

TextEditComponent* UISystem::findTextEditForTextChild(Entity textEntity) const{
    Transform* transform = scene->findComponent<Transform>(textEntity);
    if (!transform || transform->parent == NULL_ENTITY){
        return nullptr;
    }

    TextEditComponent* textedit = scene->findComponent<TextEditComponent>(transform->parent);
    if (!textedit || textedit->text != textEntity){
        return nullptr;
    }

    return textedit;
}

void UISystem::updateTextEdit(Entity entity, TextEditComponent& textedit, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout){
    if (textedit.text == NULL_ENTITY || !scene->findComponent<TextComponent>(textedit.text)){
        return;
    }

    Transform& texttransform = scene->getComponent<Transform>(textedit.text);
    UILayoutComponent& textlayout = scene->getComponent<UILayoutComponent>(textedit.text);
    UIComponent& textui = scene->getComponent<UIComponent>(textedit.text);
    TextComponent& text = scene->getComponent<TextComponent>(textedit.text);

    textEditClampCursor(textedit, StringUtils::countCodepoints(text.text));

    std::string storedText = text.text;
    const unsigned int storedMaxSize = text.maxTextSize;
    bool showingPlaceholder = storedText.empty() && !textedit.placeholder.empty() && !ui.focused;
    bool showingPassword = textedit.password && !storedText.empty();

    if (showingPlaceholder){
        text.text = textedit.placeholder;
    }else if (showingPassword){
        text.text = textEditMaskText(storedText, textedit.passwordChar);
    }

    text.multiline = false;
    text.richText = false;
    text.needUpdateText = true;
    createOrUpdateText(text, textui, textlayout);

    text.text = storedText;
    if (showingPlaceholder){
        text.layout->placeholderColor = textedit.placeholderColor;
        // a long placeholder leaves the limit as it was
        text.maxTextSize = storedMaxSize;
    }

    const PatchBorder border = img.getPatchBorder();
    if (layout.height == 0){
        layout.height = textlayout.height + border.top + border.bottom;
        layout.needUpdateSizes = true;
    }

    int heightArea = layout.height - border.top - border.bottom;
    int widthArea = layout.width - border.right - border.left - textedit.cursorWidth;

    float cursorPixelX = textEditCursorPixelX(text, textedit.cursorIndex);
    if (cursorPixelX - textedit.scrollOffset > widthArea){
        textedit.scrollOffset = cursorPixelX - widthArea;
    }
    if (cursorPixelX - textedit.scrollOffset < 0){
        textedit.scrollOffset = cursorPixelX;
    }
    // a text that fits shows its start
    textedit.scrollOffset = std::clamp(textedit.scrollOffset, 0.0f, std::max((float)textlayout.width - widthArea, 0.0f));

    float textX = border.left - textedit.scrollOffset;
    float textY = border.top + (heightArea / 2.0f) - (textlayout.height / 2.0f);

    Vector3 textPosition = Vector3(textX, textY, 0);
    if (texttransform.position != textPosition){
        texttransform.position = textPosition;
        texttransform.needUpdate = true;
    }

    if (textedit.selection != NULL_ENTITY && scene->findComponent<PolygonComponent>(textedit.selection)){
        Transform& selectiontransform = scene->getComponent<Transform>(textedit.selection);
        UILayoutComponent& selectionlayout = scene->getComponent<UILayoutComponent>(textedit.selection);
        UIComponent& selectionui = scene->getComponent<UIComponent>(textedit.selection);
        PolygonComponent& selection = scene->getComponent<PolygonComponent>(textedit.selection);

        bool hasSelection = ui.focused && !textedit.disabled && textEditHasSelection(textedit) && !showingPlaceholder;

        std::vector<Rect> selectionRects;
        if (hasSelection){
            textEditSelectionRects(text, textEditSelectionStart(textedit), textEditSelectionEnd(textedit), selectionRects);
            hasSelection = !selectionRects.empty();
        }

        selectiontransform.visible = hasSelection;

        if (hasSelection){
            createOrUpdatePolygon(selection, selectionui, selectionlayout);

            float selectionHeight = static_cast<float>(textlayout.height);
            Vector4 white = Vector4(1.0, 1.0, 1.0, 1.0);

            selection.points.clear();
            for (const Rect& rect : selectionRects){
                float left = rect.getX();
                float right = left + rect.getWidth();

                //a repeated vertex on each side of a gap keeps the bridging triangles
                //degenerate, so one strip can hold several rectangles
                if (!selection.points.empty()){
                    selection.points.push_back(selection.points.back());
                    selection.points.push_back({Vector3(left, 0, 0), white});
                }

                selection.points.push_back({Vector3(left, 0, 0), white});
                selection.points.push_back({Vector3(right, 0, 0), white});
                selection.points.push_back({Vector3(left, selectionHeight, 0), white});
                selection.points.push_back({Vector3(right, selectionHeight, 0), white});
            }

            selectionui.color = textedit.selectionColor;
            selectiontransform.position = Vector3(textX, textY, 0.0);
            selectiontransform.needUpdate = true;
            selection.needUpdatePolygon = true;
        }
    }

    if (textedit.cursor != NULL_ENTITY && scene->findComponent<PolygonComponent>(textedit.cursor)){
        Transform& cursortransform = scene->getComponent<Transform>(textedit.cursor);
        UILayoutComponent& cursorlayout = scene->getComponent<UILayoutComponent>(textedit.cursor);
        UIComponent& cursorui = scene->getComponent<UIComponent>(textedit.cursor);
        PolygonComponent& cursor = scene->getComponent<PolygonComponent>(textedit.cursor);

        bool showCursor = ui.focused && !textedit.disabled && !showingPlaceholder;
        if (!showCursor){
            cursortransform.visible = false;
        }

        if (showCursor){
            createOrUpdatePolygon(cursor, cursorui, cursorlayout);

            float cursorHeight = static_cast<float>(textlayout.height);

            cursor.points.clear();
            cursor.points.push_back({Vector3(0, 0, 0), Vector4(1.0, 1.0, 1.0, 1.0)});
            cursor.points.push_back({Vector3(textedit.cursorWidth, 0, 0), Vector4(1.0, 1.0, 1.0, 1.0)});
            cursor.points.push_back({Vector3(0, cursorHeight, 0), Vector4(1.0, 1.0, 1.0, 1.0)});
            cursor.points.push_back({Vector3(textedit.cursorWidth, cursorHeight, 0), Vector4(1.0, 1.0, 1.0, 1.0)});

            float cursorX = textX + cursorPixelX;
            float cursorY = border.top + (heightArea / 2.0f) - (cursorHeight / 2.0f);

            cursorui.color = textedit.cursorColor;
            cursortransform.position = Vector3(cursorX, cursorY, 0.0);
            cursortransform.needUpdate = true;
            cursor.needUpdatePolygon = true;
        }
    }
}

void UISystem::blinkCursorTextEdit(double dt, TextEditComponent& textedit, UIComponent& ui){
    if (textedit.cursor == NULL_ENTITY || !scene->findComponent<Transform>(textedit.cursor)){
        return;
    }

    Transform& cursortransform = scene->getComponent<Transform>(textedit.cursor);

    if (!ui.focused || textedit.disabled){
        cursortransform.visible = false;
        textedit.cursorBlinkTimer = 0;
        return;
    }

    float period = textedit.cursorBlink;
    if (period <= 0.0f){
        cursortransform.visible = true;
        textedit.cursorBlinkTimer = 0;
        return;
    }

    textedit.cursorBlinkTimer += static_cast<float>(dt);
    float cycle = period * 2.0f;
    if (textedit.cursorBlinkTimer >= cycle){
        textedit.cursorBlinkTimer = std::fmod(textedit.cursorBlinkTimer, cycle);
    }

    cursortransform.visible = textedit.cursorBlinkTimer < period;
}

void UISystem::setTextEditCursorFromLocalX(TextEditComponent& textedit, TextComponent& text, ImageComponent& img, float localX, bool extendSelection){
    float clickTextX = localX - img.getPatchBorder().left + textedit.scrollOffset;
    textedit.cursorIndex = textEditFindCursorIndexFromX(text, clickTextX);
    if (!extendSelection){
        textedit.selectionAnchor = textedit.cursorIndex;
    }
    textEditResetBlink(textedit);
    textedit.needUpdateTextEdit = true;
}

bool UISystem::handleTextEditCharInput(TextEditComponent& textedit, TextComponent& text, UIComponent& ui, uint32_t codepoint){
    if (textedit.disabled){
        return false;
    }

    if (codepoint == '\x1b'){
        ui.focused = false;
        hideVirtualKeyboard();
        ui.onLostFocus.call();
        textedit.needUpdateTextEdit = true;
        return true;
    }

    if (codepoint == '\r' || codepoint == '\n'){
        textedit.onSubmit.call();
        return true;
    }

    if (codepoint == '\b'){
        if (textEditHasSelection(textedit)){
            textEditDeleteSelection(textedit, text);
        }else if (textedit.cursorIndex > 0){
            StringUtils::eraseCodepointsUtf8(text.text,
                static_cast<size_t>(textedit.cursorIndex - 1),
                static_cast<size_t>(textedit.cursorIndex));
            textedit.cursorIndex--;
            textedit.selectionAnchor = textedit.cursorIndex;
        }
    }else if (codepoint >= 32 || codepoint == '\t'){
        if (!textEditInsert(textedit, text, StringUtils::toUTF8(codepoint))){
            return true;
        }
    }else{
        return false;
    }

    text.needUpdateText = true;
    textEditResetBlink(textedit);
    textedit.needUpdateTextEdit = true;
    textedit.onChange.call();
    return true;
}

bool UISystem::handleTextEditKeyDown(TextEditComponent& textedit, TextComponent& text, UIComponent& ui, int key, bool repeat, int mods){
    if (textedit.disabled){
        return false;
    }

    bool shift = (mods & D_MODIFIER_SHIFT) != 0;
    // Command on a Mac; AltGr, which types a character, comes as Control and Alt
    bool control = (mods & (D_MODIFIER_CONTROL | D_MODIFIER_SUPER)) != 0 && (mods & D_MODIFIER_ALT) == 0;
    size_t numCodepoints = StringUtils::countCodepoints(text.text);
    bool changed = false;

    if (control && (key == D_KEY_C || key == D_KEY_INSERT)){
        textEditCopySelection(textedit, text);
        return true;
    }

    if (control && key == D_KEY_A){
        textedit.selectionAnchor = 0;
        textedit.cursorIndex = static_cast<int>(numCodepoints);
        textEditResetBlink(textedit);
        textedit.needUpdateTextEdit = true;
        return true;
    }

    auto moveCursor = [&](int newIndex){
        textedit.cursorIndex = std::clamp(newIndex, 0, static_cast<int>(numCodepoints));
        if (!shift){
            textedit.selectionAnchor = textedit.cursorIndex;
        }
        textEditResetBlink(textedit);
        textedit.needUpdateTextEdit = true;
        return true;
    };

    if (key == D_KEY_LEFT){
        return moveCursor(textEditVisualStep(text, textedit.cursorIndex, -1));
    }else if (key == D_KEY_RIGHT){
        return moveCursor(textEditVisualStep(text, textedit.cursorIndex, 1));
    }else if (key == D_KEY_HOME){
        return moveCursor(0);
    }else if (key == D_KEY_END){
        return moveCursor(static_cast<int>(numCodepoints));
    }else if ((control && key == D_KEY_X) || (shift && key == D_KEY_DELETE && textEditHasSelection(textedit))){
        if (textEditHasSelection(textedit) && !textedit.password){
            textEditCopySelection(textedit, text);
            textEditDeleteSelection(textedit, text);
            changed = true;
        }
    }else if ((control && key == D_KEY_V) || (shift && key == D_KEY_INSERT)){
        // it has a single line
        std::string pasted;
        for (char c : System::instance().getClipboardText()){
            if (c != '\r') pasted += (c == '\n') ? ' ' : c;
        }
        changed = textEditInsert(textedit, text, pasted);
    }else if (key == D_KEY_DELETE){
        if (textEditHasSelection(textedit)){
            textEditDeleteSelection(textedit, text);
            changed = true;
        }else if (textedit.cursorIndex < static_cast<int>(numCodepoints)){
            StringUtils::eraseCodepointsUtf8(text.text,
                static_cast<size_t>(textedit.cursorIndex),
                static_cast<size_t>(textedit.cursorIndex + 1));
            changed = true;
        }
    }else{
        return false;
    }

    if (changed){
        text.needUpdateText = true;
        textEditResetBlink(textedit);
        textedit.needUpdateTextEdit = true;
        textedit.onChange.call();
    }

    return true;
}

void UISystem::createUIPolygon(PolygonComponent& polygon, UIComponent& ui, UILayoutComponent& layout){

    ui.primitiveType = PrimitiveType::TRIANGLE_STRIP;

    ui.buffer.clear();
    ui.buffer.addAttribute(AttributeType::POSITION, 3);
    ui.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    ui.buffer.addAttribute(AttributeType::COLOR, 4);
    ui.buffer.setUsage(BufferUsage::DYNAMIC);

    ui.indices.clear();

    for (int i = 0; i < polygon.points.size(); i++){
        ui.buffer.addVector3(AttributeType::POSITION, polygon.points[i].position);
        ui.buffer.addVector3(AttributeType::NORMAL, Vector3(0.0f, 0.0f, 1.0f));
        ui.buffer.addVector4(AttributeType::COLOR, polygon.points[i].color);
    }

    // Generation texcoords
    // lowest(), not min(): min() is the smallest positive float, so points all below
    // zero on an axis would keep a max of about zero
    float min_X = std::numeric_limits<float>::max();
    float max_X = std::numeric_limits<float>::lowest();
    float min_Y = std::numeric_limits<float>::max();
    float max_Y = std::numeric_limits<float>::lowest();

    Attribute* attVertex = ui.buffer.getAttribute(AttributeType::POSITION);

    for (unsigned int i = 0; i < ui.buffer.getCount(); i++){
        min_X = fmin(min_X, ui.buffer.getFloat(attVertex, i, 0));
        min_Y = fmin(min_Y, ui.buffer.getFloat(attVertex, i, 1));
        max_X = fmax(max_X, ui.buffer.getFloat(attVertex, i, 0));
        max_Y = fmax(max_Y, ui.buffer.getFloat(attVertex, i, 1));
    }

    double k_X = 1/(max_X - min_X);
    double k_Y = 1/(max_Y - min_Y);

    float u = 0;
    float v = 0;

    for ( unsigned int i = 0; i < ui.buffer.getCount(); i++){
        u = (ui.buffer.getFloat(attVertex, i, 0) - min_X) * k_X;
        v = (ui.buffer.getFloat(attVertex, i, 1) - min_Y) * k_Y;

        if (ui.flipY)
            v = 1.0 - v;
        ui.buffer.addVector2(AttributeType::TEXCOORD1, Vector2(u, v));
    }

    layout.width = static_cast<unsigned int>(max_X - min_X);
    layout.height = static_cast<unsigned int>(max_Y - min_Y);

    calculateUIAABB(ui);

    if (ui.loaded)
        ui.needUpdateBuffer = true;
}

bool UISystem::createOrUpdatePolygon(PolygonComponent& polygon, UIComponent& ui, UILayoutComponent& layout){
    if (polygon.needUpdatePolygon){
        if (ui.automaticFlipY){
            CameraComponent& camera = scene->getComponent<CameraComponent>(scene->getCamera());
            changeFlipY(ui, camera);
        }

        createUIPolygon(polygon, ui, layout);

        polygon.needUpdatePolygon = false;
    }

    return true;
}

bool UISystem::createOrUpdateImage(Entity entity, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout){
    if (img.needUpdatePatches){
        if (ui.automaticFlipY){
            CameraComponent& camera = scene->getComponent<CameraComponent>(scene->getCamera());
            changeFlipY(ui, camera);
        }

        if (createImagePatches(entity, img, ui, layout)){
            img.needUpdatePatches = false;
        }else{
            return false;
        }
    }

    return true;
}

Vector2 UISystem::getTextMinSize(TextComponent& text){
    int minHeight = 0;
    float minWidth = 0;

    if (text.stbtext){
        minHeight = text.stbtext->getLineHeight();
        minWidth = text.stbtext->getCharWidth('W');
    }

    return Vector2(minWidth, minHeight);
}

bool UISystem::createOrUpdateText(TextComponent& text, UIComponent& ui, UILayoutComponent& layout){
    if (text.loaded && text.needReloadAtlas){
        destroyText(text);
    }

    if (isFontAtlasStale(text) || (text.richText && text.stylesVersion != TextStyles::getVersion())){
        text.needUpdateText = true;
    }

    if (text.needUpdateText){
        if (ui.automaticFlipY){
            CameraComponent& camera = scene->getComponent<CameraComponent>(scene->getCamera());
            changeFlipY(ui, camera);
        }

        if (!text.loaded){
            loadFontAtlas(text, ui, layout);
        }
        // again when its images arrive
        text.needUpdateText = !createText(text, ui, layout);
    }

    return !text.needUpdateText;
}

// --- Layout / anchor ---

Entity UISystem::findNearestLayoutParent(Entity startParent) const{
    Entity ancestor = startParent;
    while (ancestor != NULL_ENTITY) {
        if (scene->findComponent<UILayoutComponent>(ancestor)) {
            return ancestor;
        }
        Transform* ancestorTransform = scene->findComponent<Transform>(ancestor);
        ancestor = ancestorTransform ? ancestorTransform->parent : NULL_ENTITY;
    }
    return NULL_ENTITY;
}

Rect UISystem::transformRectToWorldAxisAligned(const Rect& rect, const Matrix4& matrix){
    const Vector3 corners[4] = {
        matrix * Vector3(rect.getX(), rect.getY(), 0.0f),
        matrix * Vector3(rect.getX() + rect.getWidth(), rect.getY(), 0.0f),
        matrix * Vector3(rect.getX(), rect.getY() + rect.getHeight(), 0.0f),
        matrix * Vector3(rect.getX() + rect.getWidth(), rect.getY() + rect.getHeight(), 0.0f),
    };

    float minX = corners[0].x;
    float maxX = corners[0].x;
    float minY = corners[0].y;
    float maxY = corners[0].y;

    for (int i = 1; i < 4; ++i) {
        minX = std::min(minX, corners[i].x);
        maxX = std::max(maxX, corners[i].x);
        minY = std::min(minY, corners[i].y);
        maxY = std::max(maxY, corners[i].y);
    }

    return Rect(minX, minY, maxX - minX, maxY - minY);
}

Vector3 UISystem::mapLayoutPointToParentLocalSpace(float posX, float posY, Entity layoutParent, Entity targetParent) const{
    if (layoutParent == NULL_ENTITY || targetParent == NULL_ENTITY || layoutParent == targetParent) {
        return Vector3(posX, posY, 0.0f);
    }

    const Transform& layoutTransform = scene->getComponent<Transform>(layoutParent);
    const Transform& targetTransform = scene->getComponent<Transform>(targetParent);

    Vector3 worldPoint = layoutTransform.modelMatrix * Vector3(posX, posY, 0.0f);
    Matrix4 targetToLayout = targetTransform.modelMatrix.inverse();
    if (!targetToLayout.isValid()) {
        return Vector3(posX, posY, 0.0f);
    }

    return targetToLayout * worldPoint;
}

Vector3 UISystem::mapParentLocalPointToLayoutSpace(float posX, float posY, Entity layoutParent, Entity sourceParent) const{
    if (layoutParent == NULL_ENTITY || sourceParent == NULL_ENTITY || layoutParent == sourceParent) {
        return Vector3(posX, posY, 0.0f);
    }

    const Transform& layoutTransform = scene->getComponent<Transform>(layoutParent);
    const Transform& sourceTransform = scene->getComponent<Transform>(sourceParent);

    Vector3 worldPoint = sourceTransform.modelMatrix * Vector3(posX, posY, 0.0f);
    Matrix4 layoutToWorld = layoutTransform.modelMatrix.inverse();
    if (!layoutToWorld.isValid()) {
        return Vector3(posX, posY, 0.0f);
    }

    return layoutToWorld * worldPoint;
}

Vector2 UISystem::parentToLayoutSpace(Entity entity, const Vector2& point) const{
    float x = point.x;
    float y = point.y;
    Transform* transform = scene->findComponent<Transform>(entity);
    if (transform && transform->parent != NULL_ENTITY){
        convertLocalParentSpaceToLayoutSpace(transform->parent, findNearestLayoutParent(transform->parent), x, y);
    }
    return Vector2(x, y);
}

Vector2 UISystem::layoutToParentSpace(Entity entity, const Vector2& point) const{
    float x = point.x;
    float y = point.y;
    Transform* transform = scene->findComponent<Transform>(entity);
    if (transform && transform->parent != NULL_ENTITY){
        convertLayoutSpaceToLocalParentSpace(transform->parent, findNearestLayoutParent(transform->parent), x, y);
    }
    return Vector2(x, y);
}

void UISystem::convertLayoutSpaceToLocalParentSpace(Entity transformParent, Entity layoutParent, float& posX, float& posY) const{
    Vector3 localPoint = mapLayoutPointToParentLocalSpace(posX, posY, layoutParent, transformParent);
    posX = localPoint.x;
    posY = localPoint.y;
}

void UISystem::convertLocalParentSpaceToLayoutSpace(Entity transformParent, Entity layoutParent, float& posX, float& posY) const{
    Vector3 layoutPoint = mapParentLocalPointToLayoutSpace(posX, posY, layoutParent, transformParent);
    posX = layoutPoint.x;
    posY = layoutPoint.y;
}

Rect UISystem::getAnchorReferenceRect(const UILayoutComponent& layout, const Transform& transform, bool worldPosition){
    auto canvasRect = [&]() {
        if (layout.safeArea && anchorReferenceWidth == 0 && anchorReferenceHeight == 0)
            return Engine::getSafeArea();

        int finalCanvasWidth = Engine::getCanvasWidth();
        if (anchorReferenceWidth != 0)
            finalCanvasWidth = anchorReferenceWidth;

        int finalCanvasHeight = Engine::getCanvasHeight();
        if (anchorReferenceHeight != 0)
            finalCanvasHeight = anchorReferenceHeight;

        return Rect(0, 0, finalCanvasWidth, finalCanvasHeight);
    };

    if (transform.parent == NULL_ENTITY){
        return canvasRect();
    }

    // Bundle roots and other non-UI parents have no UILayout; walk up to the nearest layout parent.
    Entity layoutParent = findNearestLayoutParent(transform.parent);

    if (layoutParent == NULL_ENTITY){
        Rect boxRect = canvasRect();
        if (worldPosition && transform.parent != NULL_ENTITY) {
            const Transform* parentTransform = scene->findComponent<Transform>(transform.parent);
            if (parentTransform){
                boxRect = transformRectToWorldAxisAligned(boxRect, parentTransform->modelMatrix);
            }
        }
        return boxRect;
    }

    UILayoutComponent* parentlayout = scene->findComponent<UILayoutComponent>(layoutParent);
    Rect boxRect = Rect(0, 0, parentlayout->width, parentlayout->height);

    UIContainerComponent* parentcontainer = scene->findComponent<UIContainerComponent>(layoutParent);
    // the index is of the last update, the parent may be another by now
    if (parentcontainer && layout.containerBoxIndex >= 0 && layout.containerBoxIndex < (int)parentcontainer->boxes.size()){
        boxRect = parentcontainer->boxes[layout.containerBoxIndex].rect;
    }

    ImageComponent* parentimage = scene->findComponent<ImageComponent>(layoutParent);
    if (parentimage && !layout.ignoreScissor){
        const PatchBorder border = parentimage->getPatchBorder();
        boxRect.setX(boxRect.getX() + border.left);
        boxRect.setWidth(boxRect.getWidth() - border.right - border.left);
        boxRect.setY(boxRect.getY() + border.top);
        boxRect.setHeight(boxRect.getHeight() - border.bottom - border.top);
    }

    if (const ScrollViewComponent* parentview = scene->findComponent<ScrollViewComponent>(layoutParent)){
        // each bar leaves the corner to the other
        const Vector2 bars = getScrollBarsSize(*parentview);
        if (scene->findComponent<UILayoutComponent>(parentview->content) == &layout){
            boxRect = getScrollArea(layoutParent);
            // a bar that comes and goes keeps its room, or the text
            // would wrap again each time and call it back
            const UILayoutComponent* bar = scene->findComponent<UILayoutComponent>(parentview->verticalBar);
            if (bar && bars.x == 0 && parentview->autoHideBars && parentview->scrollVertical && !parentview->scrollHorizontal)
                boxRect.setWidth(std::max(boxRect.getWidth() - bar->width, 0.0f));
        }else if (scene->findComponent<UILayoutComponent>(parentview->verticalBar) == &layout){
            boxRect.setHeight(boxRect.getHeight() - bars.y);
        }else if (scene->findComponent<UILayoutComponent>(parentview->horizontalBar) == &layout){
            boxRect.setWidth(boxRect.getWidth() - bars.x);
        }
    }

    if (worldPosition){
        const Transform& layoutTransform = scene->getComponent<Transform>(layoutParent);
        boxRect = transformRectToWorldAxisAligned(boxRect, layoutTransform.modelMatrix);
    }

    return boxRect;
}

void UISystem::setAnchorReferenceSize(int width, int height){
    this->anchorReferenceWidth = width;
    this->anchorReferenceHeight = height;
}

void UISystem::clearAnchorReferenceSize(){
    this->anchorReferenceWidth = 0;
    this->anchorReferenceHeight = 0;
}

int UISystem::getAnchorReferenceWidth() const{
    return anchorReferenceWidth;
}

int UISystem::getAnchorReferenceHeight() const{
    return anchorReferenceHeight;
}

AnchorPreset UISystem::getAnchorPreset(Entity entity, const UILayoutComponent& layout, const Transform& transform) const{
    if (layout.anchorPreset != AnchorPreset::AUTO){
        return layout.anchorPreset;
    }

    // fills its share along the axis, centered across it
    const UIContainerComponent* container = scene->findComponent<UIContainerComponent>(findNearestLayoutParent(transform.parent));
    if (container && container->fitChildren && layout.containerBoxIndex >= 0 && layout.containerBoxIndex < (int)container->numBoxes){
        const bool vertical = (container->type == ContainerType::VERTICAL);
        if (vertical || container->type == ContainerType::HORIZONTAL){
            // a text that sizes itself keeps its size
            const TextComponent* text = scene->findComponent<TextComponent>(entity);
            const bool sized = text && !(vertical ? text->fixedHeight : text->fixedWidth);
            const bool fill = container->boxes[layout.containerBoxIndex].expand && layout.expand && !sized;
            if (vertical){
                return fill ? AnchorPreset::VERTICAL_CENTER_WIDE : AnchorPreset::CENTER_TOP;
            }
            return fill ? AnchorPreset::HORIZONTAL_CENTER_WIDE : AnchorPreset::CENTER_LEFT;
        }
    }

    return AnchorPreset::TOP_LEFT;
}

// by its anchors, or a preset not applied yet
bool UISystem::isStretched(Entity entity, const UILayoutComponent& layout, bool horizontal){
    if (!layout.usingAnchors){
        return false;
    }

    UILayoutComponent anchors = layout;
    const Transform* transform = scene->findComponent<Transform>(entity);
    if (transform && layout.anchorPreset != AnchorPreset::NONE){
        applyAnchorPreset(anchors, getAnchorPreset(entity, layout, *transform));
    }

    return horizontal ? anchors.anchorPointLeft < anchors.anchorPointRight : anchors.anchorPointTop < anchors.anchorPointBottom;
}

void UISystem::applyAnchorPreset(UILayoutComponent& layout, AnchorPreset preset){
    if (preset == AnchorPreset::TOP_LEFT){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 0;
        layout.anchorPointBottom = 0;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = layout.width;
        layout.anchorOffsetBottom = layout.height;
    }else if (preset == AnchorPreset::TOP_RIGHT){
        layout.anchorPointLeft = 1;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 0;
        layout.anchorOffsetLeft = -layout.width;
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = layout.height;
    }else if (preset == AnchorPreset::BOTTOM_RIGHT){
        layout.anchorPointLeft = 1;
        layout.anchorPointTop = 1;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = -layout.width;
        layout.anchorOffsetTop = -layout.height;
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = 0;
    }else if (preset == AnchorPreset::BOTTOM_LEFT){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 1;
        layout.anchorPointRight = 0;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = -layout.height;
        layout.anchorOffsetRight = layout.width;
        layout.anchorOffsetBottom = 0;
    }else if (preset == AnchorPreset::CENTER_LEFT){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 0.5;
        layout.anchorPointRight = 0;
        layout.anchorPointBottom = 0.5;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = -floor(layout.height / 2.0);
        layout.anchorOffsetRight = layout.width;
        layout.anchorOffsetBottom = ceil(layout.height / 2.0);
    }else if (preset == AnchorPreset::CENTER_TOP){
        layout.anchorPointLeft = 0.5;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 0.5;
        layout.anchorPointBottom = 0;
        layout.anchorOffsetLeft = -floor(layout.width / 2.0);
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = ceil(layout.width / 2.0);
        layout.anchorOffsetBottom = layout.height;
    }else if (preset == AnchorPreset::CENTER_RIGHT){
        layout.anchorPointLeft = 1;
        layout.anchorPointTop = 0.5;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 0.5;
        layout.anchorOffsetLeft = -layout.width;
        layout.anchorOffsetTop = -floor(layout.height / 2.0);
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = ceil(layout.height / 2.0);
    }else if (preset == AnchorPreset::CENTER_BOTTOM){
        layout.anchorPointLeft = 0.5;
        layout.anchorPointTop = 1;
        layout.anchorPointRight = 0.5;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = -floor(layout.width / 2.0);
        layout.anchorOffsetTop = -layout.height;
        layout.anchorOffsetRight = ceil(layout.width / 2.0);
        layout.anchorOffsetBottom = 0;
    }else if (preset == AnchorPreset::CENTER){
        layout.anchorPointLeft = 0.5;
        layout.anchorPointTop = 0.5;
        layout.anchorPointRight = 0.5;
        layout.anchorPointBottom = 0.5;
        layout.anchorOffsetLeft = -floor(layout.width / 2.0);
        layout.anchorOffsetTop = -floor(layout.height / 2.0);
        layout.anchorOffsetRight = ceil(layout.width / 2.0);
        layout.anchorOffsetBottom = ceil(layout.height / 2.0);
    }else if (preset == AnchorPreset::LEFT_WIDE){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 0;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = layout.width;
        layout.anchorOffsetBottom = 0;
    }else if (preset == AnchorPreset::TOP_WIDE){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 0;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = layout.height;
    }else if (preset == AnchorPreset::RIGHT_WIDE){
        layout.anchorPointLeft = 1;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = -layout.width;
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = 0;
    }else if (preset == AnchorPreset::BOTTOM_WIDE){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 1;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = -layout.height;
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = 0;
    }else if (preset == AnchorPreset::VERTICAL_CENTER_WIDE){
        layout.anchorPointLeft = 0.5;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 0.5;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = -floor(layout.width / 2.0);
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = ceil(layout.width / 2.0);
        layout.anchorOffsetBottom = 0;
    }else if (preset == AnchorPreset::HORIZONTAL_CENTER_WIDE){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 0.5;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 0.5;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = -floor(layout.height / 2.0);
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = ceil(layout.height / 2.0);
    }else if (preset == AnchorPreset::FULL_LAYOUT){
        layout.anchorPointLeft = 0;
        layout.anchorPointTop = 0;
        layout.anchorPointRight = 1;
        layout.anchorPointBottom = 1;
        layout.anchorOffsetLeft = 0;
        layout.anchorOffsetTop = 0;
        layout.anchorOffsetRight = 0;
        layout.anchorOffsetBottom = 0;
    }
}

void UISystem::changeFlipY(UIComponent& ui, CameraComponent& camera){
    // framebuffer textures need no special case: offscreen passes render with a
    // Y-flipped projection on GL, so they are top-left origin on every backend
    ui.flipY = false;
    if (camera.type != CameraType::CAMERA_UI){
        ui.flipY = !ui.flipY;
    }
}

void UISystem::destroyText(TextComponent& text){
    text.loaded = false;
    text.needReloadAtlas = false;

    text.needUpdateText = true;

    text.atlasVersion = 0;

    if (text.stbtext){
        text.stbtext.reset();
    }
    // its glyphs are of that font
    text.layout.reset();
}

void UISystem::destroyButton(ButtonComponent& button){
    button.textureNormal.destroy();
    button.textureHovered.destroy();
    button.texturePressed.destroy();
    button.textureDisabled.destroy();

    button.needUpdateButton = true;
}

bool UISystem::isEntityChild(Entity child, Entity parent) const{
    if (child == NULL_ENTITY || parent == NULL_ENTITY){
        return false;
    }

    Transform* transform = scene->findComponent<Transform>(child);
    return transform && transform->parent == parent;
}

void UISystem::load(){
    update(0);
}

void UISystem::destroy(){
    auto layouts = scene->getComponentArray<UILayoutComponent>();
    for (int i = 0; i < layouts->size(); i++) {
        UILayoutComponent& layout = layouts->getComponentFromIndex(i);
        Entity entity = layouts->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<TextComponent>())) {
            TextComponent &text = scene->getComponent<TextComponent>(entity);

            destroyText(text);
        }
        if (signature.test(scene->getComponentId<ButtonComponent>())) {
            ButtonComponent &button = scene->getComponent<ButtonComponent>(entity);

            if (Engine::isViewLoaded()){
                destroyButton(button);
            }else{
                // Keep in-memory state textures available after view recreation.
                button.needUpdateButton = true;
            }
        }
    }
}

void UISystem::draw(){
}

void UISystem::createOrUpdateUiComponent(UILayoutComponent& layout, Entity entity, Signature signature){
    if (signature.test(scene->getComponentId<UIComponent>())){
        UIComponent& ui = scene->getComponent<UIComponent>(entity);
        const CameraComponent* camera = scene->findComponent<CameraComponent>(scene->getCamera());
        // replaced or deserialized without its geometry (not saved for images, texts or polygons),
        // or built for a camera with the other Y direction
        const bool outdated = !ui.buffer.getAttribute(AttributeType::POSITION) ||
                (camera && ui.automaticFlipY && ui.flipY != (camera->type != CameraType::CAMERA_UI));

        // Texts
        if (signature.test(scene->getComponentId<TextComponent>())){
            TextComponent& text = scene->getComponent<TextComponent>(entity);

            if (outdated) text.needUpdateText = true;
            // the atlas is not saved either, so it is published again
            if (ui.texture.empty() && ui.texture.getId().empty()) text.atlasVersion = 0;

            if (TextEditComponent* ownerEdit = findTextEditForTextChild(entity)){
                if (text.needUpdateText || text.needReloadAtlas || isFontAtlasStale(text)){
                    ownerEdit->needUpdateTextEdit = true;
                }
            }else if (!createOrUpdateText(text, ui, layout)){
                pendingImages = true;
                unloadedImages = unloadedImages || !ui.loaded;
            }
        }

        // UI Polygons
        if (signature.test(scene->getComponentId<PolygonComponent>())){
            PolygonComponent& polygon = scene->getComponent<PolygonComponent>(entity);

            if (outdated) polygon.needUpdatePolygon = true;

            createOrUpdatePolygon(polygon, ui, layout);
        }

        // Images
        if (signature.test(scene->getComponentId<ImageComponent>())){
            ImageComponent& img = scene->getComponent<ImageComponent>(entity);

            // the borders depend on the size of the texture
            if (outdated || ui.needUpdateTexture) img.needUpdatePatches = true;

            if (!createOrUpdateImage(entity, img, ui, layout)){
                pendingImages = true;
                unloadedImages = unloadedImages || !ui.loaded;
            }

            // Buttons
            if (signature.test(scene->getComponentId<ButtonComponent>())){
                ButtonComponent& button = scene->getComponent<ButtonComponent>(entity);

                if (button.needUpdateButton){
                    updateButton(entity, button, img, ui, layout);

                    button.needUpdateButton = false;
                }
            }

            // Panels
            if (signature.test(scene->getComponentId<PanelComponent>())){
                PanelComponent& panel = scene->getComponent<PanelComponent>(entity);

                if (panel.needUpdatePanel){
                    updatePanel(entity, panel, img, ui, layout);

                    panel.needUpdatePanel = false;
                }
            }

            // Scrollbar
            if (signature.test(scene->getComponentId<ScrollbarComponent>())){
                ScrollbarComponent& scrollbar = scene->getComponent<ScrollbarComponent>(entity);

                if (scrollbar.needUpdateScrollbar){
                    scrollbar.needUpdateScrollbar = false;
                    // onChange can invalidate img, ui and layout: leave the remaining
                    // updates for the next frame, their flags are still set
                    updateScrollbar(scrollbar, layout);
                    return;
                }
            }

            // Progressbar
            if (signature.test(scene->getComponentId<ProgressbarComponent>())){
                ProgressbarComponent& progressbar = scene->getComponent<ProgressbarComponent>(entity);

                if (progressbar.needUpdateProgressbar){
                    updateProgressbar(entity, progressbar, img, ui, layout);

                    progressbar.needUpdateProgressbar = false;
                }
            }

            // Textedits
            if (signature.test(scene->getComponentId<TextEditComponent>())){
                TextEditComponent& textedit = scene->getComponent<TextEditComponent>(entity);

                if (textedit.needUpdateTextEdit){
                    updateTextEdit(entity, textedit, img, ui, layout);

                    textedit.needUpdateTextEdit = false;
                }
            }
        }
    }
}

PanelEdge UISystem::getPanelEdge(const PanelComponent& panel, const UILayoutComponent& layout, const Vector2& point) const{
    if (!panel.canResize)
        return PanelEdge::NONE;

    const UILayoutComponent* header = scene->findComponent<UILayoutComponent>(panel.headercontainer);
    const bool left = point.x <= panel.resizeMargin;
    const bool right = point.x >= (float)layout.width - panel.resizeMargin;

    if (point.y >= (float)layout.height - panel.resizeMargin)
        return right ? PanelEdge::RIGHT_BOTTOM : (left ? PanelEdge::LEFT_BOTTOM : PanelEdge::BOTTOM);
    if (header && point.y < header->height)
        return PanelEdge::NONE;
    return right ? PanelEdge::RIGHT : (left ? PanelEdge::LEFT : PanelEdge::NONE);
}

void UISystem::calculateUIAABB(UIComponent& ui){
    ui.aabb = AABB::ZERO;
    Attribute* vertexAttr = ui.buffer.getAttribute(AttributeType::POSITION);
    for (int i = 0; i < ui.buffer.getCount(); i++){
        Vector3 vertice = ui.buffer.getVector3(vertexAttr, i);

        ui.aabb.merge(vertice);
    }

    ui.needUpdateAABB = true;
}

void UISystem::update(double dt){
    pendingImages = false;
    unloadedImages = false;

    if (paused) {
        return;
    }

    // shown again by the next key or gamepad press, like in a removed scene
    if (navigating && !hasNavigationFocus()){
        setNavigating(false);
    }

    if (hoverUpdates > 0 && --hoverUpdates == 0){
        CursorType cursor = CursorType::ARROW;
        updatePointerHover(pointers[MOUSE_POINTER], hoverPos.x, hoverPos.y, cursor);
        Engine::setMouseCursor(cursor);
    }

    // the text can move, close or change under a still pointer
    if (hintText != NULL_ENTITY && (!isLiveUIEntity(hintText) || !isVisibleToCamera(scene->getComponent<Transform>(hintText)) || getHintAt(hintText, hoverPos.x, hoverPos.y) != hoveredHint)){
        setHoveredHint(NULL_ENTITY, -1);
    }
    if (hintTime > 0 && (hintTime -= dt) <= 0){
        showHint();
    }

    scrollSelection(dt);

    // need to be ordered by Transform
    auto layouts = scene->getComponentArray<UILayoutComponent>();

    for (int i = 0; i < layouts->size(); i++){
        UILayoutComponent& layout = layouts->getComponentFromIndex(i);
        Entity entity = layouts->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<UIContainerComponent>())){
            UIContainerComponent& container = scene->getComponent<UIContainerComponent>(entity);
            // reseting all container boxes
            for (int b = 0; b < container.numBoxes; b++){
                container.boxes[b].layout = NULL_ENTITY;
            }
            container.numBoxes = 0;
        }

        if (signature.test(scene->getComponentId<ScrollViewComponent>())){
            scene->getComponent<ScrollViewComponent>(entity).content = NULL_ENTITY;
        }

        if (signature.test(scene->getComponentId<Transform>())){
            Transform& transform = scene->getComponent<Transform>(entity);
            // a hidden child gets no box, and its index from an earlier update may be a sibling's now
            layout.containerBoxIndex = -1;
            Entity layoutParentEntity = findNearestLayoutParent(transform.parent);
            if (layoutParentEntity != NULL_ENTITY){
                UILayoutComponent* parentlayout = scene->findComponent<UILayoutComponent>(layoutParentEntity);
                UIContainerComponent* parentcontainer = scene->findComponent<UIContainerComponent>(layoutParentEntity);
                // a game has MAX_CONTAINER_BOXES of them, set by the project
                if (parentcontainer && isVisibleInHierarchy(transform) && parentcontainer->boxes.validIndex((int)parentcontainer->numBoxes)){
                    layout.containerBoxIndex = parentcontainer->numBoxes;
                    if (!layout.usingAnchors){
                        layout.anchorPreset = AnchorPreset::AUTO;
                        layout.usingAnchors = true;
                    }
                    parentcontainer->getBox(layout.containerBoxIndex).layout = entity;

                    parentcontainer->numBoxes = parentcontainer->numBoxes + 1;
                }

                ScrollViewComponent* parentview = scene->findComponent<ScrollViewComponent>(layoutParentEntity);
                if (parentview && parentview->content == NULL_ENTITY && transform.visible && entity != parentview->verticalBar && entity != parentview->horizontalBar){
                    parentview->content = entity;
                    if (!layout.usingAnchors){
                        // a text or a container fills a view that only goes down
                        TextComponent* text = scene->findComponent<TextComponent>(entity);
                        const bool wide = !parentview->scrollHorizontal && (text || signature.test(scene->getComponentId<UIContainerComponent>()));
                        if (wide && text){
                            text->fixedWidth = true;
                            text->needUpdateText = true;
                        }
                        layout.anchorPreset = wide ? AnchorPreset::TOP_WIDE : AnchorPreset::TOP_LEFT;
                        layout.usingAnchors = true;
                    }
                }

                PanelComponent* parentpanel = scene->findComponent<PanelComponent>(layoutParentEntity);
                if (parentpanel){
                    layout.panel = layoutParentEntity;
                }

                if (parentlayout->panel != NULL_ENTITY){
                    layout.panel = parentlayout->panel;
                }
            }
        }
    }

    // reverse Transform order to get sizes
    // iterating over a snapshot because createOrUpdateUiComponent can run user callbacks
    // that add or remove UI entities, reordering the component array
    std::vector<Entity> layoutEntities;
    layoutEntities.reserve(layouts->size());
    for (int i = layouts->size()-1; i >= 0; i--){
        layoutEntities.push_back(layouts->getEntity(i));
    }

    for (Entity entity : layoutEntities){
        UILayoutComponent* layoutPtr = scene->findComponent<UILayoutComponent>(entity);
        if (!layoutPtr){
            continue;
        }

        const unsigned int oldWidth = layoutPtr->width;
        const unsigned int oldHeight = layoutPtr->height;
        createOrUpdateUiComponent(*layoutPtr, entity, scene->getSignature(entity));

        layoutPtr = scene->findComponent<UILayoutComponent>(entity);
        if (!layoutPtr){
            continue;
        }

        UILayoutComponent& layout = *layoutPtr;
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<UIContainerComponent>())){
            UIContainerComponent& container = scene->getComponent<UIContainerComponent>(entity);

            // the content of a scroll view is as long as its boxes
            const Transform* transform = scene->findComponent<Transform>(entity);
            const ScrollViewComponent* view = transform ? scene->findComponent<ScrollViewComponent>(findNearestLayoutParent(transform->parent)) : nullptr;
            if (view && view->content == entity){
                if (view->scrollHorizontal) layout.width = 0;
                if (view->scrollVertical) layout.height = 0;
            }

            // reset cached intrinsic minimums for this frame
            container.contentMinWidth = 0;
            container.contentMinHeight = 0;

            // configuring all container boxes
            if (container.numBoxes > 0){

                container.fixedWidth = 0;
                container.fixedHeight = 0;
                container.numBoxExpand = 0;
                container.maxWidth = 0;
                container.maxHeight = 0;
                int totalWidth = 0;
                int totalHeight = 0;
                // Content-min totals exclude children whose size is derived from parent via anchors
                // to avoid a circular dependency that prevents the container from shrinking
                int contentMinTotalWidth = 0;
                int contentMinTotalHeight = 0;
                unsigned int contentMinMaxWidth = 0;
                unsigned int contentMinMaxHeight = 0;
                const bool fitWidth = container.fitChildren && container.type == ContainerType::HORIZONTAL;
                const bool fitHeight = container.fitChildren && container.type == ContainerType::VERTICAL;
                for (int b = 0; b < container.numBoxes; b++){
                    if (container.boxes[b].layout != NULL_ENTITY){
                        UILayoutComponent* childLayout = scene->findComponent<UILayoutComponent>(container.boxes[b].layout);
                        const bool expand = container.boxes[b].expand && childLayout && childLayout->expand;
                        if (expand){
                            container.numBoxExpand++;
                        }else{
                            container.fixedWidth += container.boxes[b].rect.getWidth();
                            container.fixedHeight += container.boxes[b].rect.getHeight();
                        }
                        totalWidth += container.boxes[b].rect.getWidth();
                        totalHeight += container.boxes[b].rect.getHeight();
                        container.maxHeight = std::max(container.maxHeight, (unsigned int)container.boxes[b].rect.getHeight());
                        container.maxWidth = std::max(container.maxWidth, (unsigned int)container.boxes[b].rect.getWidth());

                        // Check if child size is anchor-derived from parent in each dimension
                        bool widthFromParent = childLayout && isStretched(container.boxes[b].layout, *childLayout, true);
                        bool heightFromParent = childLayout && isStretched(container.boxes[b].layout, *childLayout, false);

                        // If child is anchor-derived but is itself a Container, use its intrinsic
                        // content minimum so the parent cannot shrink below the child's needs
                        UIContainerComponent* childContainer = scene->findComponent<UIContainerComponent>(container.boxes[b].layout);

                        // the share of a fitted child is not its own size
                        const bool shareWidth = fitWidth && expand;
                        const bool shareHeight = fitHeight && expand;

                        if (!widthFromParent && !shareWidth){
                            contentMinTotalWidth += container.boxes[b].rect.getWidth();
                            contentMinMaxWidth = std::max(contentMinMaxWidth, (unsigned int)container.boxes[b].rect.getWidth());
                        } else if (childContainer) {
                            contentMinTotalWidth += childContainer->contentMinWidth;
                            contentMinMaxWidth = std::max(contentMinMaxWidth, childContainer->contentMinWidth);
                        }
                        if (!heightFromParent && !shareHeight){
                            contentMinTotalHeight += container.boxes[b].rect.getHeight();
                            contentMinMaxHeight = std::max(contentMinMaxHeight, (unsigned int)container.boxes[b].rect.getHeight());
                        } else if (childContainer) {
                            contentMinTotalHeight += childContainer->contentMinHeight;
                            contentMinMaxHeight = std::max(contentMinMaxHeight, childContainer->contentMinHeight);
                        }
                    }
                }

                const unsigned int paddingWidth = container.paddingLeft + container.paddingRight;
                const unsigned int paddingHeight = container.paddingTop + container.paddingBottom;
                const int gaps = container.spacing * (container.numBoxes - 1);
                contentMinTotalWidth += gaps + (int)paddingWidth;
                contentMinTotalHeight += gaps + (int)paddingHeight;
                contentMinMaxWidth += paddingWidth;
                contentMinMaxHeight += paddingHeight;

                if (container.type == ContainerType::HORIZONTAL){
                    layout.width = (layout.width > contentMinTotalWidth)? layout.width : contentMinTotalWidth;
                    layout.height = (layout.height > contentMinMaxHeight)? layout.height : contentMinMaxHeight;
                }else if (container.type == ContainerType::VERTICAL){
                    layout.width = (layout.width > contentMinMaxWidth)? layout.width : contentMinMaxWidth;
                    layout.height = (layout.height > contentMinTotalHeight)? layout.height : contentMinTotalHeight;
                }else if (container.type == ContainerType::HORIZONTAL_WRAP){
                    layout.width = std::max(layout.width, container.maxWidth + paddingWidth);
                    unsigned int effCellW = (container.wrapCellWidth > 0) ? container.wrapCellWidth : container.maxWidth;
                    unsigned int effCellH = (container.wrapCellHeight > 0) ? container.wrapCellHeight : container.maxHeight;
                    if (effCellW > 0 && effCellH > 0){
                        int itemsPerRow = (layout.width - paddingWidth + container.spacing) / (effCellW + container.spacing);
                        if (itemsPerRow < 1) itemsPerRow = 1;
                        int numRows = (container.numBoxes + itemsPerRow - 1) / itemsPerRow;
                        unsigned int minHeight = numRows * effCellH + (numRows - 1) * container.lineSpacing + paddingHeight;
                        layout.height = (layout.height > minHeight)? layout.height : minHeight;
                        // its lines, unless the parent sets its width
                        if (!isStretched(entity, layout, true)){
                            contentMinMaxHeight = std::max(contentMinMaxHeight, minHeight);
                        }
                    }else{
                        layout.height = std::max(layout.height, container.maxHeight + paddingHeight);
                    }
                }else if (container.type == ContainerType::VERTICAL_WRAP){
                    layout.height = std::max(layout.height, container.maxHeight + paddingHeight);
                    unsigned int effCellW = (container.wrapCellWidth > 0) ? container.wrapCellWidth : container.maxWidth;
                    unsigned int effCellH = (container.wrapCellHeight > 0) ? container.wrapCellHeight : container.maxHeight;
                    if (effCellH > 0 && effCellW > 0){
                        int itemsPerCol = (layout.height - paddingHeight + container.spacing) / (effCellH + container.spacing);
                        if (itemsPerCol < 1) itemsPerCol = 1;
                        int numCols = (container.numBoxes + itemsPerCol - 1) / itemsPerCol;
                        unsigned int minWidth = numCols * effCellW + (numCols - 1) * container.lineSpacing + paddingWidth;
                        layout.width = (layout.width > minWidth)? layout.width : minWidth;
                        if (!isStretched(entity, layout, false)){
                            contentMinMaxWidth = std::max(contentMinMaxWidth, minWidth);
                        }
                    }else{
                        layout.width = std::max(layout.width, container.maxWidth + paddingWidth);
                    }
                }

                if (layout.width < 1) layout.width = 1;
                if (layout.height < 1) layout.height = 1;

                // Store the intrinsic content minimum for parent containers to use
                if (container.type == ContainerType::HORIZONTAL){
                    container.contentMinWidth = contentMinTotalWidth;
                    container.contentMinHeight = contentMinMaxHeight;
                } else if (container.type == ContainerType::VERTICAL){
                    container.contentMinWidth = contentMinMaxWidth;
                    container.contentMinHeight = contentMinTotalHeight;
                } else if (container.type == ContainerType::HORIZONTAL_WRAP){
                    container.contentMinWidth = contentMinMaxWidth;
                    container.contentMinHeight = contentMinMaxHeight;
                } else if (container.type == ContainerType::VERTICAL_WRAP){
                    container.contentMinWidth = contentMinMaxWidth;
                    container.contentMinHeight = contentMinMaxHeight;
                }
            }
        }

        if (signature.test(scene->getComponentId<Transform>())){
            Transform& transform = scene->getComponent<Transform>(entity);
            // the pivot is a share of the size, which a text or the content may change
            if (layout.pivot != Vector2(0, 0) && (layout.width != oldWidth || layout.height != oldHeight)){
                transform.needUpdate = true;
            }

            Entity layoutParentEntity = findNearestLayoutParent(transform.parent);
            UIContainerComponent* parentcontainer = layoutParentEntity != NULL_ENTITY
                ? scene->findComponent<UIContainerComponent>(layoutParentEntity)
                : nullptr;
            if (parentcontainer && layout.containerBoxIndex >= 0 && layout.containerBoxIndex < (int)parentcontainer->boxes.size()){
                parentcontainer->boxes[layout.containerBoxIndex].rect = Rect(0, 0, layout.width, layout.height);
            }
        }
    }

    for (int i = 0; i < layouts->size(); i++){
        UILayoutComponent& layout = layouts->getComponentFromIndex(i);
        Entity entity = layouts->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<Transform>())){
            Transform& transform = scene->getComponent<Transform>(entity);

            if (layout.usingAnchors){
                if (layout.anchorPointRight < layout.anchorPointLeft)
                    layout.anchorPointRight = layout.anchorPointLeft;
                if (layout.anchorPointBottom < layout.anchorPointTop)
                    layout.anchorPointBottom = layout.anchorPointTop;

                applyAnchorPreset(layout, getAnchorPreset(entity, layout, transform));
            }

            Rect anchorRefRect = getAnchorReferenceRect(layout, transform, false);
            float abAnchorLeft = (anchorRefRect.getWidth() * layout.anchorPointLeft) + anchorRefRect.getX();
            float abAnchorRight = (anchorRefRect.getWidth() * layout.anchorPointRight) + anchorRefRect.getX();
            float abAnchorTop = (anchorRefRect.getHeight() * layout.anchorPointTop) + anchorRefRect.getY();
            float abAnchorBottom = (anchorRefRect.getHeight() * layout.anchorPointBottom) + anchorRefRect.getY();

            if (layout.usingAnchors){
                ScrollViewComponent* view = scene->findComponent<ScrollViewComponent>(findNearestLayoutParent(transform.parent));
                if (view && view->content != entity)
                    view = nullptr;

                if (layout.needUpdateAnchorOffsets){
                    float rawPosX = transform.position.x;
                    float rawPosY = transform.position.y;

                    if (transform.parent != NULL_ENTITY){
                        Entity layoutParentEntity = findNearestLayoutParent(transform.parent);
                        convertLocalParentSpaceToLayoutSpace(transform.parent, layoutParentEntity, rawPosX, rawPosY);
                    }
                    if (view){
                        rawPosX += view->appliedScroll.x;
                        rawPosY += view->appliedScroll.y;
                    }

                    if (layout.anchorPreset == AnchorPreset::NONE){
                        // Convert current manual transform/size back into anchor offsets
                        rawPosX -= layout.positionOffset.x;
                        rawPosY -= layout.positionOffset.y;

                        layout.anchorOffsetLeft = rawPosX - abAnchorLeft;
                        layout.anchorOffsetTop = rawPosY - abAnchorTop;

                        layout.anchorOffsetRight = layout.width - (abAnchorRight - abAnchorLeft) + layout.anchorOffsetLeft;
                        layout.anchorOffsetBottom = layout.height - (abAnchorBottom - abAnchorTop) + layout.anchorOffsetTop;
                    }else if (!layout.needUpdateSizes){
                        // a preset owns its offsets, so a moved element takes a position offset
                        layout.positionOffset.x = rawPosX - (abAnchorLeft + layout.anchorOffsetLeft);
                        layout.positionOffset.y = rawPosY - (abAnchorTop + layout.anchorOffsetTop);
                    }
                }

                layout.needUpdateAnchorOffsets = false;

                float posX = abAnchorLeft + layout.anchorOffsetLeft;
                float posY = abAnchorTop + layout.anchorOffsetTop;

                float computedWidth = abAnchorRight - posX + layout.anchorOffsetRight;
                float computedHeight = abAnchorBottom - posY + layout.anchorOffsetBottom;

                if (computedWidth < 1.0f) computedWidth = 1.0f;
                if (computedHeight < 1.0f) computedHeight = 1.0f;
                // float noise above a whole size is not one more pixel
                unsigned int width = static_cast<unsigned int>(std::ceil(computedWidth - 0.01f));
                unsigned int height = static_cast<unsigned int>(std::ceil(computedHeight - 0.01f));
                // a text keeps the size it gives itself and its minimum, or it would be built again each frame
                if (TextComponent* text = scene->findComponent<TextComponent>(entity)){
                    const Vector2 minSize = getTextMinSize(*text);
                    width = text->fixedWidth ? std::max(width, (unsigned int)minSize.x) : layout.width;
                    height = text->fixedHeight ? std::max(height, (unsigned int)minSize.y) : layout.height;
                }

                if (width != layout.width || height != layout.height){
                    layout.width = width;
                    layout.height = height;
                    layout.needUpdateSizes = true;
                }

                posX += layout.positionOffset.x;
                posY += layout.positionOffset.y;
                if (view){
                    // in the last limits, updateScrollView moves the rest
                    view->appliedScroll = Vector2(std::clamp(view->scroll.x, 0.0f, view->maxScroll.x), std::clamp(view->scroll.y, 0.0f, view->maxScroll.y));
                    posX -= view->appliedScroll.x;
                    posY -= view->appliedScroll.y;
                }

                if (transform.parent != NULL_ENTITY){
                    Entity layoutParentEntity = findNearestLayoutParent(transform.parent);
                    convertLayoutSpaceToLocalParentSpace(transform.parent, layoutParentEntity, posX, posY);
                }

                if (posX != transform.position.x || posY != transform.position.y){
                    transform.position.x = posX;
                    transform.position.y = posY;
                    transform.needUpdate = true;
                }

            }else{
                float layoutPosX = transform.position.x;
                float layoutPosY = transform.position.y;

                if (transform.parent != NULL_ENTITY){
                    Entity layoutParentEntity = findNearestLayoutParent(transform.parent);
                    convertLocalParentSpaceToLayoutSpace(transform.parent, layoutParentEntity, layoutPosX, layoutPosY);
                }

                layout.anchorOffsetLeft = layoutPosX - abAnchorLeft;
                layout.anchorOffsetTop = layoutPosY - abAnchorTop;
                layout.anchorOffsetRight = layout.width + layoutPosX - abAnchorRight;
                layout.anchorOffsetBottom = layout.height + layoutPosY - abAnchorBottom;
            }
        }

        if (signature.test(scene->getComponentId<UIContainerComponent>())){
            UIContainerComponent& container = scene->getComponent<UIContainerComponent>(entity);
            const int paddingLeft = container.paddingLeft;
            const int paddingTop = container.paddingTop;
            const int spacing = container.spacing;
            const int lineSpacing = container.lineSpacing;
            const int innerWidth = std::max(0, (int)layout.width - paddingLeft - (int)container.paddingRight);
            const int innerHeight = std::max(0, (int)layout.height - paddingTop - (int)container.paddingBottom);
            const int cellWidth = (container.wrapCellWidth > 0) ? container.wrapCellWidth : container.maxWidth;
            const int cellHeight = (container.wrapCellHeight > 0) ? container.wrapCellHeight : container.maxHeight;

            int numObjInLine = 1;
            if (container.type == ContainerType::HORIZONTAL_WRAP && cellWidth > 0){
                numObjInLine = std::max(1, (innerWidth + spacing) / (cellWidth + spacing));
            }else if (container.type == ContainerType::VERTICAL_WRAP && cellHeight > 0){
                numObjInLine = std::max(1, (innerHeight + spacing) / (cellHeight + spacing));
            }

            // configuring all container boxes
            if (container.numBoxes > 0){
                const int numBoxes = container.numBoxes;

                // negative for a box with no share
                boxStretches.assign(numBoxes, -1.0f);
                double stretch = 0;
                for (int b = 0; b < numBoxes; b++){
                    const UILayoutComponent* child = scene->findComponent<UILayoutComponent>(container.boxes[b].layout);
                    if (child && child->expand && container.boxes[b].expand){
                        boxStretches[b] = (std::isfinite(child->stretch) && child->stretch > 0) ? child->stretch : 0.0f;
                        stretch += boxStretches[b];
                    }
                }

                // Pre-compute sizes for expand boxes in HORIZONTAL/VERTICAL using
                // freeze-and-redistribute: non-reducible boxes (images) that exceed
                // their share are frozen at their natural size; the remaining
                // space is distributed by stretch among the rest.
                boxSizes.assign(numBoxes, -1);
                if (container.type == ContainerType::HORIZONTAL || container.type == ContainerType::VERTICAL){
                    bool horiz = (container.type == ContainerType::HORIZONTAL);
                    int available = horiz
                        ? innerWidth  - static_cast<int>(container.fixedWidth)
                        : innerHeight - static_cast<int>(container.fixedHeight);
                    available -= spacing * (numBoxes - 1);
                    int frozenTotal = 0;
                    bool changed = true;
                    while (changed && (available > 0 || container.fitChildren)){
                        changed = false;
                        // it only gets smaller, so one pass takes all that exceed it
                        double unit = (stretch > 0) ? (available - frozenTotal) / stretch : 0;
                        for (int b = 0; b < numBoxes; b++){
                            if (boxStretches[b] >= 0){
                                const UIContainerComponent* nested = scene->findComponent<UIContainerComponent>(container.boxes[b].layout);
                                int nat = -1;
                                if (container.fitChildren){
                                    // a container keeps the room of its children
                                    if (nested) nat = horiz ? nested->contentMinWidth : nested->contentMinHeight;
                                }else if (!nested || boxStretches[b] == 0){
                                    nat = horiz ? (int)container.boxes[b].rect.getWidth() : (int)container.boxes[b].rect.getHeight();
                                }
                                if (nat >= 0 && nat > (int)(unit * boxStretches[b])){
                                    boxSizes[b] = nat; frozenTotal += nat; changed = true;
                                    boxStretches[b] = -1.0f;
                                }
                            }
                        }
                        if (changed){
                            stretch = 0;
                            for (int b = 0; b < numBoxes; b++){
                                if (boxStretches[b] >= 0) stretch += boxStretches[b];
                            }
                        }
                    }

                    int rem = (stretch > 0) ? std::max(0, available - frozenTotal) : 0;
                    int leftover = rem;
                    for (int b = 0; b < numBoxes; b++){
                        if (boxStretches[b] >= 0){
                            boxSizes[b] = (rem > 0) ? (int)((double)rem * boxStretches[b] / stretch) : 0;
                            leftover -= boxSizes[b];
                        }
                    }
                    for (int b = 0; b < numBoxes; b++){
                        if (boxStretches[b] >= 0){
                            if (leftover > 0 && boxStretches[b] > 0){
                                boxSizes[b]++;
                                leftover--;
                            }
                            if (!container.fitChildren) boxSizes[b] = std::max(1, boxSizes[b]);
                        }
                    }
                }

                for (int b = 0; b < numBoxes; b++){
                    Rect& rect = container.boxes[b].rect;
                    if (container.boxes[b].layout != NULL_ENTITY){
                        if (container.type == ContainerType::HORIZONTAL){
                            if (b > 0){
                                rect.setX(container.boxes[b-1].rect.getX() + container.boxes[b-1].rect.getWidth() + spacing);
                            }else{
                                rect.setX(paddingLeft);
                            }
                            rect.setY(paddingTop);

                            if (boxSizes[b] >= 0){
                                rect.setWidth(boxSizes[b]);
                            }
                            rect.setHeight(innerHeight);
                        }else if (container.type == ContainerType::VERTICAL){
                            if (b > 0){
                                rect.setY(container.boxes[b-1].rect.getY() + container.boxes[b-1].rect.getHeight() + spacing);
                            }else{
                                rect.setY(paddingTop);
                            }
                            rect.setX(paddingLeft);

                            if (boxSizes[b] >= 0){
                                rect.setHeight(boxSizes[b]);
                            }
                            rect.setWidth(innerWidth);
                        }else if (container.type == ContainerType::HORIZONTAL_WRAP){
                            if (container.useAllWrapSpace){
                                int line = b / numObjInLine;
                                int lineIndex = b % numObjInLine;
                                int firstInLine = line * numObjInLine;
                                int itemsInLine = std::min(numObjInLine, numBoxes - firstInLine);

                                if (itemsInLine > 0){
                                    int lineWidth = std::max(0, innerWidth - spacing * (itemsInLine - 1));
                                    int baseWidth = lineWidth / itemsInLine;
                                    int remainder = lineWidth % itemsInLine;

                                    int lineX = paddingLeft;
                                    for (int item = 0; item < lineIndex; item++){
                                        lineX += baseWidth + ((item < remainder) ? 1 : 0) + spacing;
                                    }

                                    int itemWidth = baseWidth + ((lineIndex < remainder) ? 1 : 0);

                                    rect.setX(lineX);
                                    rect.setY(paddingTop + line * (cellHeight + lineSpacing));
                                    rect.setWidth(itemWidth);
                                }
                            }else{
                                int boxWidth = static_cast<int>(rect.getWidth());

                                if (boxStretches[b] >= 0 && cellWidth > 0){
                                    int diff = innerWidth - (numObjInLine * cellWidth + (numObjInLine - 1) * spacing);
                                    boxWidth = cellWidth + diff / numObjInLine;
                                }
                                boxWidth = std::clamp(boxWidth, 1, std::max(1, innerWidth));

                                rect.setWidth(boxWidth);

                                if (b == 0){
                                    rect.setX(paddingLeft);
                                    rect.setY(paddingTop);
                                }else{
                                    int nextX = static_cast<int>(container.boxes[b-1].rect.getX() + container.boxes[b-1].rect.getWidth()) + spacing;
                                    int nextY = static_cast<int>(container.boxes[b-1].rect.getY());

                                    if (nextX + boxWidth > paddingLeft + innerWidth){
                                        nextX = paddingLeft;
                                        nextY += cellHeight + lineSpacing;
                                    }

                                    rect.setX(nextX);
                                    rect.setY(nextY);
                                }
                            }
                            rect.setHeight(cellHeight);
                        }else if (container.type == ContainerType::VERTICAL_WRAP){
                            if (container.useAllWrapSpace){
                                int column = b / numObjInLine;
                                int columnIndex = b % numObjInLine;
                                int firstInColumn = column * numObjInLine;
                                int itemsInColumn = std::min(numObjInLine, numBoxes - firstInColumn);

                                if (itemsInColumn > 0){
                                    int columnHeight = std::max(0, innerHeight - spacing * (itemsInColumn - 1));
                                    int baseHeight = columnHeight / itemsInColumn;
                                    int remainder = columnHeight % itemsInColumn;

                                    int columnY = paddingTop;
                                    for (int item = 0; item < columnIndex; item++){
                                        columnY += baseHeight + ((item < remainder) ? 1 : 0) + spacing;
                                    }

                                    int itemHeight = baseHeight + ((columnIndex < remainder) ? 1 : 0);

                                    rect.setX(paddingLeft + column * (cellWidth + lineSpacing));
                                    rect.setY(columnY);
                                    rect.setHeight(itemHeight);
                                }
                            }else{
                                int boxHeight = static_cast<int>(rect.getHeight());

                                if (boxStretches[b] >= 0 && cellHeight > 0){
                                    int diff = innerHeight - (numObjInLine * cellHeight + (numObjInLine - 1) * spacing);
                                    boxHeight = cellHeight + diff / numObjInLine;
                                }
                                boxHeight = std::clamp(boxHeight, 1, std::max(1, innerHeight));

                                rect.setHeight(boxHeight);

                                if (b == 0){
                                    rect.setX(paddingLeft);
                                    rect.setY(paddingTop);
                                }else{
                                    int nextX = static_cast<int>(container.boxes[b-1].rect.getX());
                                    int nextY = static_cast<int>(container.boxes[b-1].rect.getY() + container.boxes[b-1].rect.getHeight()) + spacing;

                                    if (nextY + boxHeight > paddingTop + innerHeight){
                                        nextX += cellWidth + lineSpacing;
                                        nextY = paddingTop;
                                    }

                                    rect.setX(nextX);
                                    rect.setY(nextY);
                                }
                            }
                            rect.setWidth(cellWidth);
                        }
                    }
                }
            }
        }

        bool resized = layout.needUpdateSizes;
        unsigned int oldWidth = layout.width;
        unsigned int oldHeight = layout.height;

        if (layout.needUpdateSizes){
            if (signature.test(scene->getComponentId<ImageComponent>())){
                ImageComponent& img = scene->getComponent<ImageComponent>(entity);

                img.needUpdatePatches = true;
            }

            if (signature.test(scene->getComponentId<TextComponent>())){
                TextComponent& text = scene->getComponent<TextComponent>(entity);

                Vector2 minSize = getTextMinSize(text);
                if (layout.width < minSize.x) layout.width = minSize.x;
                if (layout.height < minSize.y) layout.height = minSize.y;

                if (TextEditComponent* ownerEdit = findTextEditForTextChild(entity)){
                    ownerEdit->needUpdateTextEdit = true;
                }else{
                    text.needUpdateText = true;
                }
            }

            if (signature.test(scene->getComponentId<ScrollbarComponent>())){
                ScrollbarComponent& scrollbar = scene->getComponent<ScrollbarComponent>(entity);

                scrollbar.needUpdateScrollbar = true;
            }

            if (signature.test(scene->getComponentId<ProgressbarComponent>())){
                ProgressbarComponent& progressbar = scene->getComponent<ProgressbarComponent>(entity);

                progressbar.needUpdateProgressbar = true;
            }

            layout.needUpdateSizes = false;
        }

        createOrUpdateUiComponent(layout, entity, signature);

        // the pivot is a share of the size, which a text may also have changed
        resized = resized || layout.width != oldWidth || layout.height != oldHeight;
        if (resized && layout.pivot != Vector2(0, 0) && signature.test(scene->getComponentId<Transform>())){
            scene->getComponent<Transform>(entity).needUpdate = true;
        }
        
    }

    // after every size, with a callback that can change the views
    std::vector<Entity> scrollViews;
    auto views = scene->getComponentArray<ScrollViewComponent>();
    for (int i = 0; i < views->size(); i++){
        scrollViews.push_back(views->getEntity(i));
    }
    for (Entity entity : scrollViews){
        if (scene->findComponent<ScrollViewComponent>(entity) && scene->findComponent<UILayoutComponent>(entity)){
            updateScrollView(dt, entity);
        }
    }

    auto textedits = scene->getComponentArray<TextEditComponent>();
    for (int i = 0; i < textedits->size(); i++){
        Entity entity = textedits->getEntity(i);
        UIComponent* ui = scene->findComponent<UIComponent>(entity);
        if (ui){
            blinkCursorTextEdit(dt, textedits->getComponentFromIndex(i), *ui);
        }
    }

    auto buttons = scene->getComponentArray<ButtonComponent>();
    for (int i = 0; i < buttons->size(); i++){
        ButtonComponent& button = buttons->getComponentFromIndex(i);
        Entity entity = buttons->getEntity(i);
        UIComponent* ui = scene->findComponent<UIComponent>(entity);
        if (ui && button.transitionLeft > 0){
            updateButtonTransition(dt, entity, button, *ui);
        }
    }

}

bool UISystem::hasPendingImages() const{
    return pendingImages;
}

bool UISystem::hasUnloadedImages() const{
    return unloadedImages;
}

bool UISystem::isTextEditFocused(){
    auto textedits = scene->getComponentArray<TextEditComponent>();
    for (int i = 0; i < textedits->size(); i++){
        Entity entity = textedits->getEntity(i);
        Signature signature = scene->getSignature(entity);
        if (signature.test(scene->getComponentId<UIComponent>())){
            UIComponent& ui = scene->getComponent<UIComponent>(entity);
            if (ui.focused){
                return true;
            }
        }
    }
    return false;
}

// presses only, a focus set before the scene runs stays
void UISystem::resetButtonStates() {
    submitButton = NULL_ENTITY;

    auto buttons = scene->getComponentArray<ButtonComponent>();
    for (int i = 0; i < buttons->size(); i++) {
        ButtonComponent& button = buttons->getComponentFromIndex(i);
        if (!button.pressed) continue;

        Entity entity = buttons->getEntity(i);
        Signature signature = scene->getSignature(entity);
        button.pressed = false;
        if (signature.test(scene->getComponentId<UIComponent>())) {
            UIComponent& ui = scene->getComponent<UIComponent>(entity);
            applyButtonVisual(entity, button, ui, false);
        }
    }
}

Entity UISystem::getTypingTextEdit(){
    auto textedits = scene->getComponentArray<TextEditComponent>();
    for (int i = 0; i < textedits->size(); i++){
        Entity entity = textedits->getEntity(i);
        UIComponent* ui = scene->findComponent<UIComponent>(entity);
        Transform* transform = scene->findComponent<Transform>(entity);
        if (ui && ui->focused && transform && isVisibleToCamera(*transform) && !textedits->getComponentFromIndex(i).disabled){
            return entity;
        }
    }
    return NULL_ENTITY;
}

bool UISystem::isTextEditTyping(){
    return getTypingTextEdit() != NULL_ENTITY;
}

Entity UISystem::getTypedText(std::wstring& typed){
    const Entity entity = getTypingTextEdit();
    if (entity == NULL_ENTITY)
        return NULL_ENTITY;

    const TextEditComponent& textedit = scene->getComponent<TextEditComponent>(entity);
    TextComponent* text = scene->findComponent<TextComponent>(textedit.text);
    if (!text)
        return NULL_ENTITY;

    bool hadInvalid = false;
    typed = StringUtils::utf8ToWString(text->text, hadInvalid).substr(0, textedit.cursorIndex);
    return entity;
}

void UISystem::setNavigating(bool navigating){
    if (this->navigating == navigating)
        return;

    this->navigating = navigating;

    // the focused and the hovered buttons swap looks
    auto buttons = scene->getComponentArray<ButtonComponent>();
    for (int i = 0; i < buttons->size(); i++){
        Entity entity = buttons->getEntity(i);
        UIComponent* ui = scene->findComponent<UIComponent>(entity);
        if (ui && (ui->focused || buttons->getComponentFromIndex(i).hovered)){
            refreshButtonVisual(entity);
        }
    }
}

// runs user callbacks, which can invalidate component references
void UISystem::changeFocus(Entity entity, bool focused){
    UIComponent* ui = scene->findComponent<UIComponent>(entity);
    if (!ui || ui->focused == focused)
        return;

    ui->focused = focused;
    refreshButtonVisual(entity);
    if (TextEditComponent* textedit = scene->findComponent<TextEditComponent>(entity)){
        textedit->needUpdateTextEdit = true;
    }

    if (focused){
        ui->onGetFocus.call();
    }else{
        ui->onLostFocus.call();
    }
}

// a field being typed in, in any scene, keeps it
void UISystem::hideVirtualKeyboard(){
    if (!Engine::isTypingInUI())
        System::instance().hideVirtualKeyboard();
}

void UISystem::setFocus(Entity entity){
    unsigned int request = ++focusRequest;

    // keys and gamepads come back from a TextEdit to the button they left
    if (!scene->findComponent<TextEditComponent>(entity)){
        navigationFocus = isLiveUIEntity(entity) ? entity : NULL_ENTITY;
        // before the callbacks, which can show it again
        if (isTextEditTyping() && !Engine::isTypingInUI(scene))
            System::instance().hideVirtualKeyboard();
    }

    std::vector<Entity> focusedEntities;
    auto uis = scene->getComponentArray<UIComponent>();
    for (int i = 0; i < uis->size(); i++){
        Entity other = uis->getEntity(i);
        if (other != entity && uis->getComponentFromIndex(i).focused){
            focusedEntities.push_back(other);
        }
    }

    // a focus callback that moves the focus itself wins
    for (Entity other : focusedEntities){
        changeFocus(other, false);
        if (request != focusRequest)
            return;
    }

    if (isLiveUIEntity(entity)){
        scrollIntoView(entity);
        changeFocus(entity, true);
        if (request != focusRequest)
            return;
    }

    setNavigating(navigationFocus != NULL_ENTITY && navigationFocus == entity);
}

void UISystem::hideFocus(){
    setNavigating(false);
}

// an image clips its children inside its patch margins, to the bounds RenderSystem's scissor gets
Rect UISystem::getImageClipRect(Entity image, const ImageComponent& img){
    const UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(image);
    const PatchBorder border = img.getPatchBorder();
    float width = std::max(0.0f, (float)layout.width - border.left - border.right);
    float height = std::max(0.0f, (float)layout.height - border.top - border.bottom);

    Rect inner(border.left, border.top, width, height);
    return transformRectToWorldAxisAligned(inner, scene->getComponent<Transform>(image).modelMatrix);
}

// the part of an enabled, visible button its parents don't clip, empty when none
Rect UISystem::getButtonVisibleRect(Entity entity){
    ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
    if (!button || !layout || button->disabled || layout->ignoreEvents || !isLiveUIEntity(entity))
        return Rect(0, 0, 0, 0);

    if (!isVisibleToCamera(scene->getComponent<Transform>(entity)))
        return Rect(0, 0, 0, 0);

    return getVisibleRect(entity);
}

Rect UISystem::getVisibleRect(Entity entity){
    const UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);

    // bounds of the drawn corners, so rotation and pivot count as in RenderSystem
    Rect bounds = transformRectToWorldAxisAligned(Rect(0, 0, layout.width, layout.height), scene->getComponent<Transform>(entity).modelMatrix);
    float left = bounds.getX();
    float top = bounds.getY();
    float right = left + bounds.getWidth();
    float bottom = top + bounds.getHeight();

    // the scissor RenderSystem gives it: every image above it clips, up to an ignoreScissor
    Entity current = entity;
    while (!scene->getComponent<UILayoutComponent>(current).ignoreScissor){
        Entity parent = scene->getComponent<Transform>(current).parent;
        if (!scene->findComponent<UILayoutComponent>(parent) || !scene->findComponent<Transform>(parent))
            break;

        // the focus scrolls to it, wherever it is in the content
        if (scene->findComponent<ScrollViewComponent>(parent))
            return (right > left && bottom > top && getVisibleRect(parent).getWidth() > 0) ? Rect(left, top, right - left, bottom - top) : Rect(0, 0, 0, 0);

        ImageComponent* img = scene->findComponent<ImageComponent>(parent);
        if (img && !scene->findComponent<ButtonComponent>(parent)){
            Rect clip = getImageClipRect(parent, *img);
            left = std::max(left, clip.getX());
            top = std::max(top, clip.getY());
            right = std::min(right, clip.getX() + clip.getWidth());
            bottom = std::min(bottom, clip.getY() + clip.getHeight());
        }

        current = parent;
    }

    if (right <= left || bottom <= top)
        return Rect(0, 0, 0, 0);

    return Rect(left, top, right - left, bottom - top);
}

bool UISystem::isNavigationTarget(Entity entity){
    ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
    return button && button->focusable && getButtonVisibleRect(entity).getWidth() > 0;
}

// focusable buttons by the centers of their visible parts, in reading order
std::vector<std::pair<Entity, Vector2>> UISystem::getNavigationTargets(){
    std::vector<std::pair<Entity, Vector2>> targets;

    auto buttons = scene->getComponentArray<ButtonComponent>();
    for (int i = 0; i < buttons->size(); i++){
        Entity entity = buttons->getEntity(i);
        Rect rect = getButtonVisibleRect(entity);

        if (buttons->getComponentFromIndex(i).focusable && rect.getWidth() > 0){
            targets.push_back({entity, Vector2(rect.getX() + rect.getWidth() / 2, rect.getY() + rect.getHeight() / 2)});
        }
    }

    std::sort(targets.begin(), targets.end(), [](const auto& a, const auto& b){
        return (a.second.y != b.second.y) ? (a.second.y < b.second.y) : (a.second.x < b.second.x);
    });

    return targets;
}

bool UISystem::hasNavigationTargets(){
    auto buttons = scene->getComponentArray<ButtonComponent>();
    for (int i = 0; i < buttons->size(); i++){
        if (isNavigationTarget(buttons->getEntity(i)))
            return true;
    }
    return false;
}

// on a button that shows, even if disabled or clipped for now
bool UISystem::hasNavigationFocus() const {
    const ButtonComponent* button = scene->findComponent<ButtonComponent>(navigationFocus);
    const Transform* transform = scene->findComponent<Transform>(navigationFocus);
    return button && button->focusable && transform && isVisibleToCamera(*transform);
}

bool UISystem::eventOnCharInput(wchar_t input){
    // Windows, macOS and iOS send a character past U+FFFF as two UTF-16 halves
    uint32_t codepoint = static_cast<uint32_t>(input);
    if (codepoint >= 0xD800 && codepoint <= 0xDBFF){
        pendingHighSurrogate = codepoint;
        return false;
    }
    if (codepoint >= 0xDC00 && codepoint <= 0xDFFF && pendingHighSurrogate != 0){
        codepoint = 0x10000 + ((pendingHighSurrogate - 0xD800) << 10) + (codepoint - 0xDC00);
    }
    pendingHighSurrogate = 0;

    auto layouts = scene->getComponentArray<UILayoutComponent>();
    for (int i = 0; i < layouts->size(); i++){
        Entity entity = layouts->getEntity(i);
        Signature signature = scene->getSignature(entity);
        if (signature.test(scene->getComponentId<TextEditComponent>()) && signature.test(scene->getComponentId<UIComponent>())){
            TextEditComponent& textedit = scene->getComponent<TextEditComponent>(entity);
            UIComponent& ui = scene->getComponent<UIComponent>(entity);

            Transform* transform = scene->findComponent<Transform>(entity);
            if (ui.focused && transform && isVisibleToCamera(*transform)){
                TextComponent* text = scene->findComponent<TextComponent>(textedit.text);
                if (text && handleTextEditCharInput(textedit, *text, ui, codepoint)){
                    return true;
                }
            }
        }
    }

    return false;
}

bool UISystem::eventOnKeyDown(int key, bool repeat, int mods){
    auto layouts = scene->getComponentArray<UILayoutComponent>();
    for (int i = 0; i < layouts->size(); i++){
        Entity entity = layouts->getEntity(i);
        Signature signature = scene->getSignature(entity);
        if (signature.test(scene->getComponentId<TextEditComponent>()) && signature.test(scene->getComponentId<UIComponent>())){
            TextEditComponent& textedit = scene->getComponent<TextEditComponent>(entity);
            UIComponent& ui = scene->getComponent<UIComponent>(entity);

            Transform* transform = scene->findComponent<Transform>(entity);
            if (ui.focused && transform && isVisibleToCamera(*transform)){
                TextComponent* text = scene->findComponent<TextComponent>(textedit.text);
                if (text && handleTextEditKeyDown(textedit, *text, ui, key, repeat, mods)){
                    return true;
                }
            }
        }
    }

    const Transform* transform = scene->findComponent<Transform>(selectedText);
    const TextComponent* text = scene->findComponent<TextComponent>(selectedText);
    if ((mods & (D_MODIFIER_CONTROL | D_MODIFIER_SUPER)) && !(mods & D_MODIFIER_ALT) && text && transform && isVisibleToCamera(*transform)){
        if (key == D_KEY_C || key == D_KEY_INSERT){
            return copySelection();
        }else if (key == D_KEY_A && text->selectable && text->layout){
            selectText(selectedText, 0, (int)getRevealedEnd(*text));
            return true;
        }
    }

    return false;
}

bool UISystem::eventOnNavigate(NavigationDirection direction){
    if (isTextEditTyping())
        return false;

    // the input stays with gameplay without a focus
    if (!hasNavigationFocus())
        return false;

    std::vector<std::pair<Entity, Vector2>> targets = getNavigationTargets();
    if (targets.empty())
        return false;

    auto current = std::find_if(targets.begin(), targets.end(), [this](const auto& target){
        return target.first == navigationFocus;
    });

    // the first press only shows where the focus is
    if (!navigating || current == targets.end()){
        setFocus((current != targets.end()) ? current->first : targets.front().first);
        return true;
    }

    Entity next = NULL_ENTITY;
    if (direction == NavigationDirection::NEXT || direction == NavigationDirection::PREVIOUS){
        size_t index = current - targets.begin();
        size_t step = (direction == NavigationDirection::NEXT) ? 1 : targets.size() - 1;
        next = targets[(index + step) % targets.size()].first;
    }else{
        // closer and better aligned buttons score higher
        Vector2 axis = getNavigationAxis(direction);
        float bestScore = 0;
        for (const auto& target : targets){
            Vector2 offset = target.second - current->second;
            float along = offset.dotProduct(axis);
            float score = (along > 0) ? along / offset.squaredLength() : 0;
            if (score > bestScore){
                bestScore = score;
                next = target.first;
            }
        }
    }

    if (next != NULL_ENTITY){
        setFocus(next);
    }

    return true;
}

bool UISystem::eventOnSubmitDown(){
    // a press whose release never got here, like one held through a scene switch
    releaseSubmit(false);

    if (!navigating || isTextEditTyping() || !isNavigationTarget(navigationFocus))
        return false;

    ButtonComponent& button = scene->getComponent<ButtonComponent>(navigationFocus);
    UIComponent& ui = scene->getComponent<UIComponent>(navigationFocus);
    submitButton = navigationFocus;
    button.pressed = true;
    applyButtonVisual(navigationFocus, button, ui, true);
    button.onPress.call();
    return true;
}

bool UISystem::eventOnSubmitUp(){
    return releaseSubmit(true);
}

bool UISystem::eventOnSubmitCancel(){
    return releaseSubmit(false);
}

bool UISystem::releaseSubmit(bool click){
    Entity entity = submitButton;
    if (entity == NULL_ENTITY)
        return false;

    submitButton = NULL_ENTITY;

    ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
    UIComponent* ui = scene->findComponent<UIComponent>(entity);
    if (!button || !ui || !button->pressed)
        return true;

    button->pressed = false;
    applyButtonVisual(entity, *button, *ui, true);
    button->onRelease.call();

    // it may be hidden, disabled or gone by now, onRelease included
    ui = scene->findComponent<UIComponent>(entity);
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
    if (click && ui && layout && getButtonVisibleRect(entity).getWidth() > 0){
        ui->onClick.call(layout->width / 2.0f, layout->height / 2.0f);
    }

    return true;
}

bool UISystem::isLiveUIEntity(Entity entity) const {
    if (entity == NULL_ENTITY || !scene->isEntityCreated(entity))
        return false;
    return isLiveUIEntity(entity, scene->getSignature(entity));
}

bool UISystem::isLiveUIEntity(Entity entity, Signature signature) const {
    return entity != NULL_ENTITY
        && scene->isEntityCreated(entity)
        && signature.test(scene->getComponentId<Transform>())
        && signature.test(scene->getComponentId<UIComponent>());
}

bool UISystem::isVisibleInHierarchy(const Transform& transform) const {
    const Transform* current = &transform;
    while (current){
        if (!current->visible)
            return false;
        current = (current->parent != NULL_ENTITY) ? scene->findComponent<Transform>(current->parent) : nullptr;
    }
    return true;
}

bool UISystem::isVisibleToCamera(const Transform& transform) const {
    uint32_t layers = 0;
    const Transform* current = &transform;
    while (current){
        if (!current->visible)
            return false;
        if (!layers)
            layers = current->layers;
        current = (current->parent != NULL_ENTITY) ? scene->findComponent<Transform>(current->parent) : nullptr;
    }
    const CameraComponent* camera = scene->findComponent<CameraComponent>(scene->getRenderCamera());

    return !camera || ((layers ? layers : 1) & camera->cullMask);
}

// Entity must be a live UI entity. Every user callback here can create or destroy
// entities, which invalidates the component references
void UISystem::pointerDownOnUI(Pointer& pointer, Entity entity, float x, float y, unsigned int request){
    Signature signature = scene->getSignature(entity);
    UIComponent* ui = scene->findComponent<UIComponent>(entity);
    ui->pointerMoved = false;

    if (signature.test(scene->getComponentId<ButtonComponent>())){
        ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
        if (button && !button->disabled && !button->pressed){
            button->pressed = true;
            applyButtonVisual(entity, *button, *ui, true);
            button->onPress.call();

            ui = scene->findComponent<UIComponent>(entity);
            if (!ui)
                return;
            signature = scene->getSignature(entity);
        }
    }

    Transform* transform = scene->findComponent<Transform>(entity);
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
    if (!transform || !layout)
        return;

    if (signature.test(scene->getComponentId<TextEditComponent>())){
        TextEditComponent& textedit = scene->getComponent<TextEditComponent>(entity);
        if (!textedit.disabled){
            TextComponent* text = scene->findComponent<TextComponent>(textedit.text);
            ImageComponent* img = scene->findComponent<ImageComponent>(entity);
            if (text && img){
                const float localX = toLocalPoint(*transform, x, y).x;
                bool extendSelection = (Input::getModifiers() & D_MODIFIER_SHIFT) != 0;
                if (text->text.empty()){
                    textedit.cursorIndex = 0;
                    if (!extendSelection){
                        textedit.selectionAnchor = 0;
                    }
                    textEditResetBlink(textedit);
                    textedit.needUpdateTextEdit = true;
                }else{
                    setTextEditCursorFromLocalX(textedit, *text, *img, localX, extendSelection);
                }
                textEditSelecting = entity;

                // up to the caret, where the keyboard writes
                bool hadInvalid = false;
                System::instance().showVirtualKeyboard(StringUtils::utf8ToWString(text->text, hadInvalid).substr(0, textedit.cursorIndex));
            }
        }
    }else{
        hideVirtualKeyboard();
    }

    if (isOverSelectable(entity, x, y)){
        const bool extend = (Input::getModifiers() & D_MODIFIER_SHIFT) && entity == selectedText;
        const int caret = getCaretAt(entity, x, y);
        selectText(entity, extend ? scene->getComponent<TextComponent>(entity).selectionAnchor : caret, caret);
    }

    // the first finger keeps the bar
    if (signature.test(scene->getComponentId<ScrollbarComponent>()) && !isPressedByOther(entity, pointer)){
        ScrollbarComponent& scrollbar = scene->getComponent<ScrollbarComponent>(entity);
        if (scrollbar.bar != NULL_ENTITY &&
            scene->findComponent<Transform>(scrollbar.bar) &&
            scene->findComponent<UILayoutComponent>(scrollbar.bar)){
            Transform& bartransform = scene->getComponent<Transform>(scrollbar.bar);
            UILayoutComponent& barlayout = scene->getComponent<UILayoutComponent>(scrollbar.bar);

            const Vector2 barPoint = toLocalPoint(bartransform, x, y);
            if (containsPoint(Rect(0, 0, barlayout.width, barlayout.height), barPoint)){
                scrollbar.barPointerDown = true;
                pointer.internalGesture = true;
                scrollbar.barPointerPos = (scrollbar.type == ScrollbarType::VERTICAL) ? barPoint.y : barPoint.x;
            }else if (scrollbar.barSize < 1.0){
                scrollbar.barPointerDown = true;
                pointer.internalGesture = true;
                if (scrollbar.type == ScrollbarType::VERTICAL){
                    float innerHeight = std::max(0.0f, (float)layout->height - scrollbar.barMarginTop - scrollbar.barMarginBottom);
                    scrollbar.barPointerPos = innerHeight * scrollbar.barSize / 2.0f;
                }else if (scrollbar.type == ScrollbarType::HORIZONTAL){
                    float innerWidth = std::max(0.0f, (float)layout->width - scrollbar.barMarginLeft - scrollbar.barMarginRight);
                    scrollbar.barPointerPos = innerWidth * scrollbar.barSize / 2.0f;
                }
                applyScrollbarPointerPosition(entity, x, y);
            }
        }
    }

    if (!scene->isEntityCreated(entity))
        return;
    signature = scene->getSignature(entity);
    if (!signature.test(scene->getComponentId<Transform>()) ||
        !signature.test(scene->getComponentId<UILayoutComponent>()) ||
        !signature.test(scene->getComponentId<UIComponent>()))
        return;
    transform = &scene->getComponent<Transform>(entity);
    layout = &scene->getComponent<UILayoutComponent>(entity);
    ui = &scene->getComponent<UIComponent>(entity);

    if (signature.test(scene->getComponentId<PanelComponent>())){
        PanelComponent& panel = scene->getComponent<PanelComponent>(entity);
        panel.edgePointerDown = getPanelEdge(panel, *layout, toLocalPoint(*transform, x, y));
        if (panel.edgePointerDown != PanelEdge::NONE){
            pointer.internalGesture = true;
        }

        if (panel.canMove && panel.headercontainer != NULL_ENTITY){
            Transform* headertransform = scene->findComponent<Transform>(panel.headercontainer);
            UILayoutComponent* headerlayoutPtr = scene->findComponent<UILayoutComponent>(panel.headercontainer);
            if (headertransform && headerlayoutPtr && containsPoint(Rect(0, 0, headerlayoutPtr->width, headerlayoutPtr->height), toLocalPoint(*headertransform, x, y))){
                panel.headerPointerDown = true;
                pointer.internalGesture = true;
            }
        }
    }

    ui->onPointerDown(x - transform->worldPosition.x, y - transform->worldPosition.y);

    ui = scene->findComponent<UIComponent>(entity);
    if (!ui)
        return;

    // a focus callback that moves the focus itself wins, ending the typing if it took it away
    if (request != focusRequest){
        if (!ui->focused && textEditSelecting == entity){
            textEditSelecting = NULL_ENTITY;
            hideVirtualKeyboard();
        }
        return;
    }

    if (!ui->focused){
        ui->focused = true;
        ui->onGetFocus.call();
        ui = scene->findComponent<UIComponent>(entity);
        if (!ui)
            return;
    }

    if (scene->findComponent<TextEditComponent>(entity))
        scene->getComponent<TextEditComponent>(entity).needUpdateTextEdit = true;
}

Vector2 UISystem::getTextPoint(Entity entity, const TextComponent& text, float x, float y) const{
    const UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);

    Vector2 point = toLocalPoint(scene->getComponent<Transform>(entity), x, y);
    point.x += text.pivotCentered ? layout.width / 2.0f : 0.0f;
    // as the quads were placed, flipped or not
    const UIComponent* ui = scene->findComponent<UIComponent>(entity);
    if (ui && ui->flipY){
        point.y = (text.pivotBaseline ? 0.0f : layout.height - text.layout->ascent) - point.y;
    }else{
        point.y -= text.pivotBaseline ? 0.0f : text.layout->ascent;
    }

    return point;
}

size_t UISystem::getRevealedEnd(const TextComponent& text) const{
    const size_t size = text.layout ? text.layout->text.codepoints.size() : 0;

    return (text.visibleCharacters >= 0) ? std::min(size, (size_t)text.visibleCharacters) : size;
}

int UISystem::getTextAreaAt(Entity entity, const std::vector<TextArea> TextLayout::* areas, float x, float y){
    const TextComponent* text = scene->findComponent<TextComponent>(entity);
    if (!text || !text->layout || ((*text->layout).*areas).empty())
        return -1;
    const TextLayout& layout = *text->layout;

    // a fixed size cuts off what it doesn't draw
    const Vector2 point = getTextPoint(entity, *text, x, y);
    const UILayoutComponent& box = scene->getComponent<UILayoutComponent>(entity);
    if (text->fixedWidth && box.width > 0 && (point.x < 0.0f || point.x > box.width))
        return -1;
    if (text->fixedHeight && box.height > 0 && (point.y < -layout.ascent || point.y > box.height - layout.ascent))
        return -1;

    for (const TextArea& area : layout.*areas){
        if (!Rect(area.rect).contains(point))
            continue;
        if (text->visibleCharacters < 0)
            return area.index;
        // only the letters shown yet, the one under the pointer
        const int character = layout.getCharacterAt(point, text->charExtents);
        if (character < 0 || (size_t)character >= getRevealedEnd(*text))
            continue;
        const TextStyle& style = layout.text.styles[layout.text.styleIndices[character]];
        if ((areas == &TextLayout::links ? style.link : style.hint) == area.index)
            return area.index;
    }

    return -1;
}

int UISystem::getLinkAt(Entity entity, float x, float y){
    return getTextAreaAt(entity, &TextLayout::links, x, y);
}

bool UISystem::isOverSelectable(Entity entity, float x, float y){
    const TextComponent* text = scene->findComponent<TextComponent>(entity);
    if (!text || !text->selectable || !text->layout)
        return false;

    const UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);

    return Rect(0, -text->layout->ascent, layout.width, layout.height).contains(getTextPoint(entity, *text, x, y));
}

int UISystem::getCaretAt(Entity entity, float x, float y){
    const TextComponent& text = scene->getComponent<TextComponent>(entity);
    // not laid out yet, or the view is being destroyed
    if (!text.layout)
        return 0;
    const int caret = (int)text.layout->getCaretAt(getTextPoint(entity, text, x, y), text.charExtents);

    return (text.visibleCharacters >= 0) ? std::min(caret, text.visibleCharacters) : caret;
}

void UISystem::selectText(Entity entity, int anchor, int end){
    auto setRange = [this](Entity entity, int anchor, int end){
        TextComponent* text = scene->findComponent<TextComponent>(entity);
        if (text && (text->selectionAnchor != anchor || text->selectionEnd != end)){
            text->selectionAnchor = anchor;
            text->selectionEnd = end;
            text->needUpdateText = true;
        }
    };

    if (!scene->findComponent<TextComponent>(entity))
        entity = NULL_ENTITY;

    // one selection in the scene
    if (entity != selectedText)
        setRange(selectedText, 0, 0);
    selectedText = entity;
    setRange(entity, anchor, end);
}

std::string UISystem::getSelectedText(Entity entity) const{
    const TextComponent* text = scene->findComponent<TextComponent>(entity);
    if (!text || text->selectionAnchor == text->selectionEnd)
        return "";

    // it can have changed since the last update
    RichText content;
    if (text->richText){
        content.parse(text->text, text->align, (float)text->fontSize);
    }else{
        content.setPlain(text->text, text->align);
    }

    const int size = (int)content.codepoints.size();
    const int start = std::clamp(std::min(text->selectionAnchor, text->selectionEnd), 0, size);
    const int end = std::clamp(std::max(text->selectionAnchor, text->selectionEnd), 0, size);

    return content.getPlainText(start, end);
}

bool UISystem::copySelection(){
    // the keys copy what shows, a reveal can be behind
    if (TextComponent* shown = scene->findComponent<TextComponent>(selectedText)){
        if (shown->visibleCharacters >= 0 && std::max(shown->selectionAnchor, shown->selectionEnd) > shown->visibleCharacters)
            selectText(selectedText, std::min(shown->selectionAnchor, shown->visibleCharacters), std::min(shown->selectionEnd, shown->visibleCharacters));
    }
    const std::string text = getSelectedText(selectedText);
    if (!text.empty())
        System::instance().setClipboardText(text);

    return !text.empty();
}

void UISystem::scrollSelection(double dt){
    if (!scene->findComponent<Transform>(selectedText))
        return;

    auto it = std::find_if(pointers.begin(), pointers.end(), [this](const auto& held){
        return held.second.dragging && held.second.pressed == selectedText;
    });
    if (it == pointers.end())
        return;
    const Vector2 pos = it->second.lastPos;

    const Entity view = getScrollView(selectedText);
    if (view == NULL_ENTITY || !scene->findComponent<UILayoutComponent>(view))
        return;

    auto getBeyond = [](float value, float start, float size){
        return std::min(value - start, 0.0f) + std::max(value - start - size, 0.0f);
    };
    const Rect area = getScrollArea(view);
    const Vector2 point = toLocalPoint(scene->getComponent<Transform>(view), pos.x, pos.y);
    const Vector2 beyond(getBeyond(point.x, area.getX(), area.getWidth()), getBeyond(point.y, area.getY(), area.getHeight()));
    if (beyond == Vector2(0, 0))
        return;

    ScrollViewComponent& scrollview = scene->getComponent<ScrollViewComponent>(view);
    const float rate = UI_SCROLL_SELECTION_RATE * (float)dt;
    scrollview.scroll.x = std::clamp(scrollview.scroll.x + beyond.x * rate, 0.0f, scrollview.maxScroll.x);
    scrollview.scroll.y = std::clamp(scrollview.scroll.y + beyond.y * rate, 0.0f, scrollview.maxScroll.y);

    selectText(selectedText, scene->getComponent<TextComponent>(selectedText).selectionAnchor, getCaretAt(selectedText, pos.x, pos.y));
}

int UISystem::getHintAt(Entity entity, float x, float y){
    const int area = getTextAreaAt(entity, &TextLayout::hints, x, y);

    return (area >= 0 && isPointerInView(entity, x, y)) ? area : -1;
}

void UISystem::setHoveredHint(Entity entity, int index){
    // the event of a link can have changed or removed it
    const TextComponent* hinted = scene->findComponent<TextComponent>(entity);
    if (!hinted || !hinted->layout || index < 0 || index >= (int)hinted->layout->text.hints.size())
        index = -1;
    if (index < 0)
        entity = NULL_ENTITY;
    // a text set again can have another hint at the same place
    const std::string value = (index >= 0) ? hinted->layout->text.hints[index] : "";
    if (entity == hintText && index == hoveredHint && value == hint)
        return;

    const Entity lastEntity = hintText;
    const std::string lastHint = hint;
    hideHint();
    hintText = (index >= 0) ? entity : NULL_ENTITY;
    hoveredHint = index;
    hint = value;
    hintTime = (index >= 0) ? UI_HINT_DELAY : 0.0;

    if (TextComponent* text = scene->findComponent<TextComponent>(lastEntity))
        text->onHintLeave.call(lastHint);
    if (TextComponent* text = scene->findComponent<TextComponent>(index >= 0 ? entity : NULL_ENTITY))
        text->onHintEnter.call(value);
}

void UISystem::showHint(){
    const TextComponent* owner = scene->findComponent<TextComponent>(hintText);
    const Transform* ownerTransform = scene->findComponent<Transform>(hintText);
    // one with a handler shows its own
    if (!owner || !ownerTransform || !owner->onHintEnter.empty())
        return;

    TextComponent text;
    text.font = owner->font;
    // the fonts of its text, not its icons
    if (owner->rich.has()){
        TextRichData& rich = text.rich.edit();
        rich.boldFont = owner->rich->boldFont;
        rich.italicFont = owner->rich->italicFont;
        rich.boldItalicFont = owner->rich->boldItalicFont;
    }
    text.fontSize = std::max((unsigned int)(owner->fontSize * ownerTransform->worldScale.y * 0.85f), 10u);
    text.richText = true;
    text.text = "[table=1][cell bg=#101014f2 border=#ffffff40 padding=8,5,8,5]" + RichText::escape(hint) + "[/cell][/table]";

    uint32_t layers = ownerTransform->layers;
    for (Entity parent = ownerTransform->parent; !layers && parent != NULL_ENTITY; parent = scene->getComponent<Transform>(parent).parent){
        layers = scene->getComponent<Transform>(parent).layers;
    }

    // the last root draws over the others
    hintBox = scene->createSystemEntity();
    scene->addComponent<Transform>(hintBox);
    scene->addComponent<UILayoutComponent>(hintBox);
    scene->addComponent<UIComponent>(hintBox);
    scene->addComponent<TextComponent>(hintBox, text);

    Transform& transform = scene->getComponent<Transform>(hintBox);
    UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(hintBox);
    TextComponent& boxText = scene->getComponent<TextComponent>(hintBox);
    layout.ignoreEvents = true;
    createOrUpdateText(boxText, scene->getComponent<UIComponent>(hintBox), layout);

    const unsigned int maxWidth = (unsigned int)(UI_HINT_WIDTH * text.fontSize);
    if (layout.width > maxWidth){
        boxText.fixedWidth = true;
        boxText.needUpdateText = true;
        layout.width = maxWidth;
        createOrUpdateText(boxText, scene->getComponent<UIComponent>(hintBox), layout);
    }

    // below the pointer, or above it at the bottom of the canvas
    const Rect canvas = getAnchorReferenceRect(layout, transform, false);
    const float offset = text.fontSize * 0.75f;
    transform.layers = layers;
    transform.position.x = std::max(std::min(hoverPos.x + offset, canvas.getWidth() - layout.width), 0.0f);
    transform.position.y = hoverPos.y + offset;
    if (transform.position.y + layout.height > canvas.getHeight())
        transform.position.y = std::max(hoverPos.y - offset - layout.height, 0.0f);
    transform.needUpdate = true;
}

void UISystem::hideHint(){
    hintTime = 0.0;

    const Entity box = hintBox;
    hintBox = NULL_ENTITY;
    if (box != NULL_ENTITY && scene->isEntityCreated(box))
        scene->destroyEntity(box);
}

void UISystem::setHoveredLink(Entity entity, int link){
    auto getValue = [this](Entity textEntity, int index){
        const TextComponent* text = scene->findComponent<TextComponent>(textEntity);
        const bool known = text && text->layout && index >= 0 && index < (int)text->layout->text.links.size();
        return known ? text->layout->text.links[index] : TextLink();
    };
    // each callback can remove its text
    auto change = [this](Entity textEntity, const TextLink& link, FunctionSubscribe<void(std::string)> TextComponent::* event, int hovered){
        TextComponent* text = scene->findComponent<TextComponent>(textEntity);
        if (!text)
            return;

        if (text->hoveredLink != hovered && link.underline == TextUnderline::HOVER)
            text->needUpdateText = true;
        text->hoveredLink = hovered;
        (text->*event).call(link.value);
    };

    if (link < 0)
        entity = NULL_ENTITY;
    // a text set again has other links, the one left is the one entered
    const TextLink next = getValue(entity, link);
    const Entity lastEntity = hoveredLinkText;
    if (lastEntity == entity && (entity == NULL_ENTITY || (hoveredLink.value == next.value && scene->getComponent<TextComponent>(entity).hoveredLink == link)))
        return;

    const TextLink last = hoveredLink;
    hoveredLinkText = entity;
    hoveredLink = next;
    if (lastEntity != NULL_ENTITY)
        change(lastEntity, last, &TextComponent::onLinkLeave, -1);
    if (entity != NULL_ENTITY && hoveredLinkText == entity)
        change(entity, next, &TextComponent::onLinkEnter, link);
}

bool UISystem::isPointerInView(Entity entity, float x, float y){
    const Transform& transform = scene->getComponent<Transform>(entity);
    const UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
    if (layout.ignoreEvents || transform.worldScale.x == 0 || transform.worldScale.y == 0)
        return false;
    // where its panel shows it
    if (layout.panel != NULL_ENTITY && !containsPoint(getImageClipRect(layout.panel, getImage(scene, layout.panel)), Vector2(x, y)))
        return false;

    Rect uirect(0, 0, layout.width, layout.height);
    // a text starts at its pivot
    const TextComponent* text = scene->findComponent<TextComponent>(entity);
    if (text && text->pivotCentered)
        uirect.setX(-uirect.getWidth() / 2.0f);
    if (text && text->pivotBaseline && text->layout)
        uirect.setY(-text->layout->ascent);

    // the areas of a text are its own
    return ((text && layout.panel == NULL_ENTITY) || containsPoint(uirect, toLocalPoint(transform, x, y))) && isInsideScrollViews(entity, x, y);
}

bool UISystem::isPointerOver(Entity entity, Signature signature, float x, float y){
    if (signature.test(scene->getComponentId<TextComponent>())){
        if (getLinkAt(entity, x, y) < 0 && !isOverSelectable(entity, x, y))
            return false;
    }else if (!signature.test(scene->getComponentId<ImageComponent>())){
        return false;
    }

    return isPointerInView(entity, x, y);
}

bool UISystem::eventOnPointerDown(float x, float y, int pointerId){
    setNavigating(false);

    // a click moves the focus but doesn't start it, decided before any callback runs
    bool movesFocus = hasNavigationFocus();
    unsigned int request = focusRequest;

    // lifted fingers, the next ones can have other ids
    for (auto it = pointers.begin(); it != pointers.end();){
        const Pointer& other = it->second;
        const bool idle = other.hovered == NULL_ENTITY && other.pressed == NULL_ENTITY && other.draggedView == NULL_ENTITY;
        it = idle ? pointers.erase(it) : std::next(it);
    }

    Pointer& pointer = pointers[pointerId];
    pointer.letGo();
    pointer.downPos = Vector2(x, y);
    pointer.lastPos = Vector2(x, y);
    Entity pressedPanel = NULL_ENTITY;
    hideHint();

    auto layouts = scene->getComponentArray<UILayoutComponent>();

    std::vector<Entity> layoutEntities;
    layoutEntities.reserve(layouts->size());
    for (int i = 0; i < layouts->size(); i++){
        layoutEntities.push_back(layouts->getEntity(i));
    }

    for (Entity entity : layoutEntities){
        UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
        if (!layout){
            continue;
        }

        Signature signature = scene->getSignature(entity);
        if (signature.test(scene->getComponentId<Transform>())){
            Transform& transform = scene->getComponent<Transform>(entity);

            if (isVisibleToCamera(transform)){
                if (isPointerOver(entity, signature, x, y)){ //TODO: inside to polygon
                    pointer.pressed = entity;
                    pressedPanel = signature.test(scene->getComponentId<PanelComponent>()) ? entity : layout->panel;
                }

                if (signature.test(scene->getComponentId<UIComponent>())){
                    UIComponent& ui = scene->getComponent<UIComponent>(entity);
                    if (ui.focused && request == focusRequest){
                        ui.focused = false;
                        ui.onLostFocus.call();
                        if (scene->isEntityCreated(entity)){
                            signature = scene->getSignature(entity);
                            if (signature.test(scene->getComponentId<TextEditComponent>())){
                                TextEditComponent& textedit = scene->getComponent<TextEditComponent>(entity);
                                textedit.needUpdateTextEdit = true;
                            }
                        }
                    }
                }
            }
        }
    }

    // a button can use the selection, and a bar only moves it
    if (selectedText != NULL_ENTITY && selectedText != pointer.pressed && !scene->findComponent<ButtonComponent>(pointer.pressed) && !scene->findComponent<ScrollbarComponent>(pointer.pressed)){
        selectText(NULL_ENTITY, 0, 0);
    }

    if (isLiveUIEntity(pointer.pressed)){
        Entity entity = pointer.pressed;
        // holding a view that still moves stops it
        for (Entity parent = entity; parent != NULL_ENTITY; parent = scene->findComponent<Transform>(parent) ? scene->getComponent<Transform>(parent).parent : NULL_ENTITY){
            if (ScrollViewComponent* view = scene->findComponent<ScrollViewComponent>(parent))
                view->velocity = Vector2(0, 0);
        }
        const int link = getLinkAt(entity, x, y);
        pointer.pressedLink = link >= 0 ? scene->getComponent<TextComponent>(entity).layout->text.links[link].value : "";
        pointerDownOnUI(pointer, entity, x, y, request);

        if (movesFocus && request == focusRequest && isNavigationTarget(entity)){
            navigationFocus = entity;
        }
    }else{
        pointer.pressed = NULL_ENTITY;
        hideVirtualKeyboard();
    }

    if (PanelComponent* panel = scene->findComponent<PanelComponent>(pressedPanel)){
        if (panel->canBringToFront){
            scene->moveChildToTop(pressedPanel);
        }
    }

    if (!isLiveUIEntity(pointer.pressed)){
        pointer.pressed = NULL_ENTITY;
    }

    if (pointer.pressed != NULL_ENTITY)
        return true;

    return false;
}

bool UISystem::eventOnPointerUp(float x, float y, int pointerId){
    return releasePointer(pointers[pointerId], x, y, true);
}

void UISystem::eventOnPointerCancel(int pointerId){
    auto it = pointers.find(pointerId);
    if (it == pointers.end())
        return;

    const Vector2 pos = it->second.lastPos;
    releasePointer(it->second, pos.x, pos.y, false);
    eventOnPointerLeave(pointerId);
}

bool UISystem::isPressedByOther(Entity entity, const Pointer& pointer) const{
    for (const auto& [id, other] : pointers){
        // one that scrolls let it go
        if (&other != &pointer && other.pressed == entity && other.draggedView == NULL_ENTITY)
            return true;
    }

    return false;
}

bool UISystem::releasePointer(Pointer& pointer, float x, float y, bool click){
    pointer.lastPos = Vector2(-1, -1);
    pointer.draggedView = NULL_ENTITY;
    hoverPos = Vector2(x, y);

    auto layouts = scene->getComponentArray<UILayoutComponent>();
    Entity currentUIFromPointer = NULL_ENTITY;

    std::vector<Entity> layoutEntities;
    layoutEntities.reserve(layouts->size());
    for (int i = 0; i < layouts->size(); i++){
        layoutEntities.push_back(layouts->getEntity(i));
    }

    for (Entity entity : layoutEntities){
        UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
        if (!layout)
            continue;
        Signature signature = scene->getSignature(entity);
        if (!isLiveUIEntity(entity, signature))
            continue;

        Transform* transform = scene->findComponent<Transform>(entity);
        UIComponent* ui = scene->findComponent<UIComponent>(entity);

        if (isVisibleToCamera(*transform) && isPointerOver(entity, signature, x, y)){
            currentUIFromPointer = entity;
        }

        // let go when that finger lifts
        if (isPressedByOther(entity, pointer))
            continue;

        if (signature.test(scene->getComponentId<ButtonComponent>())){
            ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
            if (button && !button->disabled && button->pressed){
                button->pressed = false;
                applyButtonVisual(entity, *button, *ui, true);
                button->onRelease.call();

                transform = scene->findComponent<Transform>(entity);
                ui = scene->findComponent<UIComponent>(entity);
                if (!transform || !ui)
                    continue;
                signature = scene->getSignature(entity);
            }
        }

        if (signature.test(scene->getComponentId<ScrollbarComponent>())){
            scene->getComponent<ScrollbarComponent>(entity).barPointerDown = false;
        }

        if (signature.test(scene->getComponentId<PanelComponent>())){
            PanelComponent& panel = scene->getComponent<PanelComponent>(entity);

            panel.headerPointerDown = false;
            panel.edgePointerDown = PanelEdge::NONE;
        }

        if (click)
            ui->onPointerUp(x - transform->worldPosition.x, y - transform->worldPosition.y);
    }

    if (isLiveUIEntity(pointer.pressed)){
        Signature signature = scene->getSignature(pointer.pressed);
        Transform* transform = scene->findComponent<Transform>(pointer.pressed);
        UIComponent* ui = scene->findComponent<UIComponent>(pointer.pressed);
        if (transform && ui){
            if (pointer.dragging){
                ui->onDragEnd.call(x - transform->worldPosition.x, y - transform->worldPosition.y);
            }else if (click && !pointer.internalGesture && currentUIFromPointer == pointer.pressed && !isPressedByOther(pointer.pressed, pointer)){
                bool canClick = true;
                if (signature.test(scene->getComponentId<ButtonComponent>())){
                    ButtonComponent* button = scene->findComponent<ButtonComponent>(pointer.pressed);
                    canClick = button && !button->disabled;
                }

                if (canClick){
                    float localX = x - transform->worldPosition.x;
                    float localY = y - transform->worldPosition.y;
                    // before the callback changes the text
                    const int link = getLinkAt(pointer.pressed, x, y);
                    const std::string linkValue = link >= 0 ? scene->getComponent<TextComponent>(pointer.pressed).layout->text.links[link].value : "";
                    ui->onClick.call(localX, localY);

                    if (TextComponent* text = scene->findComponent<TextComponent>(pointer.pressed)){
                        if (link >= 0 && linkValue == pointer.pressedLink)
                            text->onLinkClick.call(linkValue);
                    }

                    transform = scene->findComponent<Transform>(pointer.pressed);
                    ui = scene->findComponent<UIComponent>(pointer.pressed);
                    if (transform && ui){
                        double clickTime = Engine::getSystemTime();
                        if (lastUIFromClick == pointer.pressed && clickTime - lastClickTime <= UI_DOUBLE_CLICK_TIME){
                            ui->onDoubleClick.call(x - transform->worldPosition.x, y - transform->worldPosition.y);
                            if (isLiveUIEntity(pointer.pressed) && isOverSelectable(pointer.pressed, x, y)){
                                size_t start, end;
                                const TextComponent& word = scene->getComponent<TextComponent>(pointer.pressed);
                                word.layout->getWordAt(getTextPoint(pointer.pressed, word, x, y), word.charExtents, start, end);
                                const size_t shown = getRevealedEnd(word);
                                selectText(pointer.pressed, (int)std::min(start, shown), (int)std::min(end, shown));
                            }
                            lastUIFromClick = NULL_ENTITY;
                            lastClickTime = -1.0;
                        }else{
                            lastUIFromClick = pointer.pressed;
                            lastClickTime = clickTime;
                        }
                    }
                }
            }
        }
    }

    if (!isPressedByOther(textEditSelecting, pointer))
        textEditSelecting = NULL_ENTITY;

    const bool held = pointer.pressed != NULL_ENTITY;
    pointer.letGo();
    if (held)
        Engine::setMouseCursor(CursorType::ARROW);

    return held;
}

void UISystem::applyScrollbarPointerPosition(Entity entity, float x, float y){
    Transform* transform = scene->findComponent<Transform>(entity);
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
    ScrollbarComponent* scrollbar = scene->findComponent<ScrollbarComponent>(entity);
    if (!transform || !layout || !scrollbar || !scrollbar->barPointerDown || scrollbar->barSize >= 1.0)
        return;
    if (!scene->findComponent<Transform>(scrollbar->bar) || !scene->findComponent<UILayoutComponent>(scrollbar->bar))
        return;

    Entity bar = scrollbar->bar;
    const Vector2 point = toLocalPoint(*transform, x, y);

    float innerHeight = std::max(0.0f, (float)layout->height - scrollbar->barMarginTop - scrollbar->barMarginBottom);
    float innerWidth = std::max(0.0f, (float)layout->width - scrollbar->barMarginLeft - scrollbar->barMarginRight);

    float trackStartNorm = 0;
    float trackEndNorm = 1;
    float halfBarParent = 0;
    float pos = 0;

    if (scrollbar->type == ScrollbarType::VERTICAL){
        float barSizePixel = innerHeight * scrollbar->barSize;
        float posAlongInner = innerHeight > 0 ? (point.y - scrollbar->barMarginTop + (barSizePixel / 2.0) - scrollbar->barPointerPos) / innerHeight : 0;
        trackStartNorm = layout->height > 0 ? scrollbar->barMarginTop / (float)layout->height : 0;
        trackEndNorm = layout->height > 0 ? 1.0f - scrollbar->barMarginBottom / (float)layout->height : 1;
        halfBarParent = layout->height > 0 ? (barSizePixel / 2.0f) / layout->height : 0;
        pos = trackStartNorm + posAlongInner * (trackEndNorm - trackStartNorm);
    }else if (scrollbar->type == ScrollbarType::HORIZONTAL){
        float barSizePixel = innerWidth * scrollbar->barSize;
        float posAlongInner = innerWidth > 0 ? (point.x - scrollbar->barMarginLeft + (barSizePixel / 2.0) - scrollbar->barPointerPos) / innerWidth : 0;
        trackStartNorm = layout->width > 0 ? scrollbar->barMarginLeft / (float)layout->width : 0;
        trackEndNorm = layout->width > 0 ? 1.0f - scrollbar->barMarginRight / (float)layout->width : 1;
        halfBarParent = layout->width > 0 ? (barSizePixel / 2.0f) / layout->width : 0;
        pos = trackStartNorm + posAlongInner * (trackEndNorm - trackStartNorm);
    }

    float movableStart = trackStartNorm + halfBarParent;
    float movableEnd = trackEndNorm - halfBarParent;
    if (pos < movableStart){
        pos = movableStart;
    }else if (pos > movableEnd){
        pos = movableEnd;
    }

    float newStep = movableEnd > movableStart ? (pos - movableStart) / (movableEnd - movableStart) : 0;

    if (newStep != scrollbar->step){
        scrollbar->step = newStep;
        scrollbar->onChange.call(newStep);
        scrollbar = scene->findComponent<ScrollbarComponent>(entity);
    }

    UILayoutComponent* barlayout = scene->findComponent<UILayoutComponent>(bar);
    if (scrollbar && barlayout){
        if (scrollbar->type == ScrollbarType::VERTICAL){
            barlayout->anchorPointTop = pos;
            barlayout->anchorPointBottom = pos;
        }else if (scrollbar->type == ScrollbarType::HORIZONTAL){
            barlayout->anchorPointLeft = pos;
            barlayout->anchorPointRight = pos;
        }
    }
}

// Every user callback here can create or destroy entities, which invalidates the
// component references, so they are fetched again after each call
void UISystem::pointerMoveOnUI(Pointer& pointer, Entity entity, float x, float y, Vector2 pointerDiff, CursorType& cursor){
    Transform* transform = scene->findComponent<Transform>(entity);
    UIComponent* ui = scene->findComponent<UIComponent>(entity);
    if (!transform || !ui)
        return;

    float localX = x - transform->worldPosition.x;
    float localY = y - transform->worldPosition.y;
    const float textX = toLocalPoint(*transform, x, y).x;

    ui->onPointerMove.call(localX, localY);
    ui = scene->findComponent<UIComponent>(entity);
    if (!ui)
        return;
    ui->pointerMoved = true;

    if (!pointer.internalGesture){
        if (!pointer.dragging && Vector2(x, y).squaredDistance(pointer.downPos) >= UI_DRAG_START_DISTANCE * UI_DRAG_START_DISTANCE){
            pointer.dragging = true;
            ui->onDragStart.call(localX, localY);
            ui = scene->findComponent<UIComponent>(entity);
            if (!ui)
                return;
        }

        if (pointer.dragging){
            ui->onDrag.call(localX, localY);
            ui = scene->findComponent<UIComponent>(entity);
            if (!ui)
                return;
        }

        if (pointer.dragging && selectedText == entity){
            selectText(entity, scene->getComponent<TextComponent>(entity).selectionAnchor, getCaretAt(entity, x, y));
        }

        if (textEditSelecting == entity){
            TextEditComponent* textedit = scene->findComponent<TextEditComponent>(entity);
            if (textedit && !textedit->disabled){
                TextComponent* text = scene->findComponent<TextComponent>(textedit->text);
                ImageComponent* img = scene->findComponent<ImageComponent>(entity);
                if (text && img){
                    setTextEditCursorFromLocalX(*textedit, *text, *img, textX, true);
                }
            }
        }
    }

    // the bar and the panel follow the finger that took them
    if (!pointer.internalGesture)
        return;

    applyScrollbarPointerPosition(entity, x, y);

    transform = scene->findComponent<Transform>(entity);
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
    PanelComponent* panel = scene->findComponent<PanelComponent>(entity);
    if (!transform || !layout || !panel)
        return;

    if (panel->headerPointerDown){
        const Transform* parent = scene->findComponent<Transform>(transform->parent);
        const Vector2 path = parent ? toLocalVector(parent->modelMatrix, pointerDiff) : pointerDiff;
        transform->position += Vector3(path.x, path.y, 0);
        transform->needUpdate = true;

        panel->onMove.call();
        transform = scene->findComponent<Transform>(entity);
        layout = scene->findComponent<UILayoutComponent>(entity);
        panel = scene->findComponent<PanelComponent>(entity);
        if (!transform || !layout || !panel)
            return;
    }

    const PanelEdge edge = panel->edgePointerDown;
    if (edge != PanelEdge::NONE){
        const bool left = edge == PanelEdge::LEFT || edge == PanelEdge::LEFT_BOTTOM;
        const bool right = edge == PanelEdge::RIGHT || edge == PanelEdge::RIGHT_BOTTOM;
        const bool bottom = edge != PanelEdge::LEFT && edge != PanelEdge::RIGHT;

        pointer.panelSizeAcc += toLocalVector(transform->modelMatrix, pointerDiff);
        const int changeX = left ? -(int)pointer.panelSizeAcc.x : (right ? (int)pointer.panelSizeAcc.x : 0);
        const int changeY = bottom ? (int)pointer.panelSizeAcc.y : 0;
        pointer.panelSizeAcc -= Vector2((int)pointer.panelSizeAcc.x, (int)pointer.panelSizeAcc.y);

        // signed, past zero the sizes would wrap. A panel under its minimum stays there
        const PatchBorder border = getImage(scene, entity).getPatchBorder();
        const int width = std::max({(int)layout->width + changeX, (int)std::min(panel->minWidth, layout->width), (int)(border.left + border.right) + 1});
        const int height = std::max({(int)layout->height + changeY, (int)std::min(panel->minHeight, layout->height), (int)(border.top + border.bottom) + 1});
        const Vector2 lost((int)layout->width - width, (int)layout->height - height);
        // the opposite side stays in its place
        transform->position += getUIPivotShift(layout->pivot, lost, transform->rotation, transform->scale) + transform->rotation * (transform->scale * Vector3(left ? lost.x : 0, 0, 0));
        transform->needUpdate = true;

        layout->width = width;
        layout->height = height;
        layout->needUpdateSizes = true;
        cursor = getEdgeCursor(edge);

        panel->onResize.call(layout->width, layout->height);
    }
}

void UISystem::setHovered(Pointer& pointer, Entity entity, float x, float y){
    if (entity != pointer.hovered){
        if (isLiveUIEntity(pointer.hovered)){
            Signature signature = scene->getSignature(pointer.hovered);
            Transform* transform = scene->findComponent<Transform>(pointer.hovered);
            UIComponent* ui = scene->findComponent<UIComponent>(pointer.hovered);
            if (transform && ui){
                if (signature.test(scene->getComponentId<ButtonComponent>())){
                    ButtonComponent* button = scene->findComponent<ButtonComponent>(pointer.hovered);
                    if (button){
                        button->hovered = std::any_of(pointers.begin(), pointers.end(), [&pointer](const auto& other){
                            return &other.second != &pointer && other.second.hovered == pointer.hovered;
                        });
                        applyButtonVisual(pointer.hovered, *button, *ui, true);
                    }
                }

                ui->onPointerLeave.call(x - transform->worldPosition.x, y - transform->worldPosition.y);
            }
        }

        if (isLiveUIEntity(entity)){
            Signature signature = scene->getSignature(entity);
            Transform* transform = scene->findComponent<Transform>(entity);
            UIComponent* ui = scene->findComponent<UIComponent>(entity);
            if (transform && ui){
                if (signature.test(scene->getComponentId<ButtonComponent>())){
                    ButtonComponent* button = scene->findComponent<ButtonComponent>(entity);
                    if (button){
                        button->hovered = true;
                        applyButtonVisual(entity, *button, *ui, true);
                    }
                }

                ui->onPointerEnter.call(x - transform->worldPosition.x, y - transform->worldPosition.y);
            }
        }

        pointer.hovered = entity;
    }
}

void UISystem::updatePointerHover(Pointer& pointer, float x, float y, CursorType& cursor){
    auto layouts = scene->getComponentArray<UILayoutComponent>();

    Entity currentUIFromPointerHover = NULL_ENTITY;
    Entity currentHintText = NULL_ENTITY;

    for (int i = 0; i < layouts->size(); i++){
        UILayoutComponent& layout = layouts->getComponentFromIndex(i);

        Entity entity = layouts->getEntity(i);
        Signature signature = scene->getSignature(entity);
        if (signature.test(scene->getComponentId<Transform>())){
            Transform& transform = scene->getComponent<Transform>(entity);

            if (!isVisibleToCamera(transform))
                continue;

            // a hint does not take the pointer, but what does can cover it
            const bool over = isPointerOver(entity, signature, x, y);
            const int hintAt = getHintAt(entity, x, y);
            if (over || hintAt >= 0)
                currentHintText = entity;

            if (over){
                currentUIFromPointerHover = entity;
                cursor = CursorType::ARROW;

                if (signature.test(scene->getComponentId<TextEditComponent>())){
                    cursor = CursorType::IBEAM;

                }else if (signature.test(scene->getComponentId<TextComponent>())){
                    cursor = getLinkAt(entity, x, y) >= 0 ? CursorType::POINTING_HAND : CursorType::IBEAM;

                }else if (signature.test(scene->getComponentId<PanelComponent>())){
                    cursor = getEdgeCursor(getPanelEdge(scene->getComponent<PanelComponent>(entity), layout, toLocalPoint(transform, x, y)));
                }
            }
        }
    }

    setHoveredLink(currentUIFromPointerHover, getLinkAt(currentUIFromPointerHover, x, y));
    // after the link events, which can change the text
    setHoveredHint(currentHintText, currentHintText != NULL_ENTITY ? getHintAt(currentHintText, x, y) : -1);
    setHovered(pointer, currentUIFromPointerHover, x, y);
}

void UISystem::eventOnPointerLeave(int pointerId){
    hoverUpdates = 0;
    setHoveredLink(NULL_ENTITY, -1);
    setHoveredHint(NULL_ENTITY, -1);
    setHovered(pointers[pointerId], NULL_ENTITY, hoverPos.x, hoverPos.y);
}

void UISystem::Pointer::letGo(){
    const Entity lastHovered = hovered;
    *this = Pointer();
    hovered = lastHovered;
}

void UISystem::cancelPointers(){
    for (const auto& [id, pointer] : pointers){
        // the mouse can stay over it
        if (id != MOUSE_POINTER || pointer.pressed != NULL_ENTITY)
            eventOnPointerCancel(id);
    }
}

void UISystem::resetPointer(){
    pointers.clear();
    lastUIFromClick = NULL_ENTITY;
    textEditSelecting = NULL_ENTITY;
    selectedText = NULL_ENTITY;
    hoveredLinkText = NULL_ENTITY;
    hoverUpdates = 0;

    hideHint();
    hintText = NULL_ENTITY;
    hoveredHint = -1;

    auto views = scene->getComponentArray<ScrollViewComponent>();
    for (int i = 0; i < views->size(); i++){
        views->getComponentFromIndex(i).velocity = Vector2(0, 0);
    }
    auto scrollbars = scene->getComponentArray<ScrollbarComponent>();
    for (int i = 0; i < scrollbars->size(); i++){
        scrollbars->getComponentFromIndex(i).barPointerDown = false;
    }
    auto buttons = scene->getComponentArray<ButtonComponent>();
    for (int i = 0; i < buttons->size(); i++){
        buttons->getComponentFromIndex(i).hovered = false;
        buttons->getComponentFromIndex(i).pressed = false;
    }
}

bool UISystem::eventOnPointerMove(float x, float y, int pointerId){
    Pointer& pointer = pointers[pointerId];

    // a still pointer can keep sending its position, and the first one is no move
    if (pointer.lastPos != Vector2(-1, -1) && Vector2(x, y) != pointer.lastPos){
        setNavigating(false);
    }

    CursorType cursor = CursorType::ARROW;
    updatePointerHover(pointer, x, y, cursor);
    hoverPos = Vector2(x, y);

    const Vector2 pointerPos(x, y);
    const bool moved = pointerPos.squaredDistance(pointer.downPos) >= UI_DRAG_START_DISTANCE * UI_DRAG_START_DISTANCE;
    if (pointer.draggedView != NULL_ENTITY){
        scrollDrag(pointer, pointerPos - pointer.lastPos);
    }else if (isLiveUIEntity(pointer.pressed)){
        if (moved && !pointer.dragging && !pointer.internalGesture && startScrollDrag(pointer, pointer.downPos - pointerPos)){
            scrollDrag(pointer, pointerPos - pointer.downPos);
        }else{
            pointerMoveOnUI(pointer, pointer.pressed, x, y, pointerPos - pointer.lastPos, cursor);
        }
    }

    Engine::setMouseCursor(cursor);

    pointer.lastPos = Vector2(x, y);

    if (pointer.pressed != NULL_ENTITY)
        return true;

    return false;
}

bool UISystem::eventOnPointerScroll(float x, float y, float xoffset, float yoffset){
    Entity over = NULL_ENTITY;
    auto layouts = scene->getComponentArray<UILayoutComponent>();
    for (int i = 0; i < layouts->size(); i++){
        Entity entity = layouts->getEntity(i);
        const Transform* transform = scene->findComponent<Transform>(entity);
        if (!transform || !isVisibleToCamera(*transform))
            continue;
        // a view takes it without an image too
        const Signature signature = scene->getSignature(entity);
        if (isPointerOver(entity, signature, x, y) || (signature.test(scene->getComponentId<ScrollViewComponent>()) && isPointerInView(entity, x, y)))
            over = entity;
    }

    // up is positive in the wheel, down in the content
    Vector2 offset(xoffset, -yoffset);
    if (Input::getModifiers() & D_MODIFIER_SHIFT)
        offset = Vector2(offset.y, offset.x);

    // a wheel alone moves a view that only goes sideways
    Entity entity = findScrollView(over, offset);
    if (entity == NULL_ENTITY && offset.x == 0){
        entity = findScrollView(over, Vector2(offset.y, 0));
        if (entity != NULL_ENTITY)
            offset = Vector2(offset.y, 0);
    }

    if (entity != NULL_ENTITY){
        ScrollViewComponent& view = scene->getComponent<ScrollViewComponent>(entity);
        view.scroll.x = std::clamp(view.scroll.x + offset.x * view.wheelStep, 0.0f, view.maxScroll.x);
        view.scroll.y = std::clamp(view.scroll.y + offset.y * view.wheelStep, 0.0f, view.maxScroll.y);
        view.velocity = Vector2(0, 0);

        // the content moves in the next update
        hoverPos = Vector2(x, y);
        hoverUpdates = 2;
        return true;
    }

    // one at its end keeps the wheel from the game too
    return getScrollView(over) != NULL_ENTITY;
}

void UISystem::onComponentRemoved(Entity entity, ComponentId componentId) {
    if (componentId == scene->getComponentId<UIComponent>() ||
        componentId == scene->getComponentId<UILayoutComponent>() ||
        componentId == scene->getComponentId<ImageComponent>() ||
        componentId == scene->getComponentId<Transform>()) {
        for (auto& [id, pointer] : pointers) {
            if (entity == pointer.pressed) {
                pointer.pressed = NULL_ENTITY;
                pointer.dragging = false;
                pointer.internalGesture = false;
            }
            if (entity == pointer.hovered) {
                pointer.hovered = NULL_ENTITY;
            }
        }
        if (entity == lastUIFromClick) {
            lastUIFromClick = NULL_ENTITY;
            lastClickTime = -1.0;
        }
        if (entity == submitButton) {
            submitButton = NULL_ENTITY;
        }
        if (entity == navigationFocus) {
            navigationFocus = NULL_ENTITY;
        }
    }

    if (componentId == scene->getComponentId<TextComponent>()) {
        if (entity == hoveredLinkText) {
            hoveredLinkText = NULL_ENTITY;
        }
        if (entity == selectedText) {
            selectedText = NULL_ENTITY;
        }
        if (entity == hintText) {
            hideHint();
            hintText = NULL_ENTITY;
            hoveredHint = -1;
        }
        if (entity == hintBox) {
            hintBox = NULL_ENTITY;
        }
    }

    if (componentId == scene->getComponentId<ButtonComponent>()) {
        ButtonComponent& button = scene->getComponent<ButtonComponent>(entity);
        if (button.label != NULL_ENTITY){
            if (isEntityChild(button.label, entity)){
                scene->destroyEntity(button.label);
            }
            button.label = NULL_ENTITY;
        }
        destroyButton(button);
    } else if (componentId == scene->getComponentId<PanelComponent>()) {
        PanelComponent& panel = scene->getComponent<PanelComponent>(entity);
        if (panel.headertext != NULL_ENTITY){
            if (isEntityChild(panel.headertext, entity)){
                scene->destroyEntity(panel.headertext);
            }
            panel.headertext = NULL_ENTITY;
        }
        if (panel.headercontainer != NULL_ENTITY){
            if (isEntityChild(panel.headercontainer, entity)){
                scene->destroyEntity(panel.headercontainer);
            }
            panel.headercontainer = NULL_ENTITY;
        }
        if (panel.headerimage != NULL_ENTITY){
            if (isEntityChild(panel.headerimage, entity)){
                scene->destroyEntity(panel.headerimage);
            }
            panel.headerimage = NULL_ENTITY;
        }
    } else if (componentId == scene->getComponentId<ScrollbarComponent>()) {
        ScrollbarComponent& scrollbar = scene->getComponent<ScrollbarComponent>(entity);
        if (scrollbar.bar != NULL_ENTITY){
            if (isEntityChild(scrollbar.bar, entity)){
                scene->destroyEntity(scrollbar.bar);
            }
            scrollbar.bar = NULL_ENTITY;
        }
    } else if (componentId == scene->getComponentId<ScrollViewComponent>()) {
        ScrollViewComponent& view = scene->getComponent<ScrollViewComponent>(entity);
        for (Entity* bar : {&view.verticalBar, &view.horizontalBar}){
            if (*bar != NULL_ENTITY && isEntityChild(*bar, entity)){
                scene->destroyEntity(*bar);
            }
            *bar = NULL_ENTITY;
        }
        for (auto& [id, pointer] : pointers) {
            if (entity == pointer.draggedView) {
                pointer.draggedView = NULL_ENTITY;
            }
        }
    } else if (componentId == scene->getComponentId<ProgressbarComponent>()) {
        ProgressbarComponent& progressbar = scene->getComponent<ProgressbarComponent>(entity);
        if (progressbar.fill != NULL_ENTITY){
            if (isEntityChild(progressbar.fill, entity)){
                scene->destroyEntity(progressbar.fill);
            }
            progressbar.fill = NULL_ENTITY;
        }
    } else if (componentId == scene->getComponentId<TextEditComponent>()) {
        TextEditComponent& textedit = scene->getComponent<TextEditComponent>(entity);
        if (textedit.text != NULL_ENTITY){
            if (isEntityChild(textedit.text, entity)){
                scene->destroyEntity(textedit.text);
            }
            textedit.text = NULL_ENTITY;
        }
        if (textedit.selection != NULL_ENTITY){
            if (isEntityChild(textedit.selection, entity)){
                scene->destroyEntity(textedit.selection);
            }
            textedit.selection = NULL_ENTITY;
        }
        if (textedit.cursor != NULL_ENTITY){
            if (isEntityChild(textedit.cursor, entity)){
                scene->destroyEntity(textedit.cursor);
            }
            textedit.cursor = NULL_ENTITY;
        }
    } else if (componentId == scene->getComponentId<TextComponent>()) {
        TextComponent& text = scene->getComponent<TextComponent>(entity);
        destroyText(text);
    }
}

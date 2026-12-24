// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "TextLayout.h"

#include <algorithm>
#include <cctype>
#include <cmath>

using namespace doriax;

//shares of the font size
static const float indentSize = 1.5f;
static const float markerGap = 0.35f;
static const float tableSpacing = 0.25f;

//the opacity [fade] gives a character
static float getFade(const TextStyle& style, size_t character){
    if (style.fadeLength <= 0 || (int)character < style.fadeStart)
        return 1.0f;

    return std::max(0.0f, 1.0f - ((int)character - style.fadeStart) / (float)style.fadeLength);
}

void TextLayout::shapeLine(STBText& font, const ShapedParagraph& paragraph, size_t start, size_t end, ShapedLine& line){
    line.start = start;
    line.end = end;
    line.glyphs.clear();
    line.width = 0.0f;
    line.wrapped = false;

    font.shape(paragraph.codepoints, paragraph.chains, paragraph.boxes, paragraph.breaks, start, end - start, line.glyphs);

    for (const STBText::ShapedGlyph& glyph : line.glyphs){
        line.width += glyph.xAdvance;
    }
}

void TextLayout::shapeParagraph(STBText& font, ShapedParagraph& paragraph){
    const std::vector<uint32_t>& codepoints = paragraph.codepoints;
    const size_t count = codepoints.size();

    ShapedLine line;
    shapeLine(font, paragraph, 0, count, line);

    if (paragraph.width < 0.0f || line.width <= paragraph.width || count == 0){
        paragraph.lines.push_back(std::move(line));
        return;
    }

    //widths do not depend on visual order, charge each advance to its codepoint for a
    //first guess at where the lines end
    std::vector<float> advances(count, 0.0f);
    for (const STBText::ShapedGlyph& glyph : line.glyphs){
        if (glyph.cluster < count)
            advances[glyph.cluster] += glyph.xAdvance;
    }

    size_t start = 0;
    while (start < count){
        size_t breakAt = count;
        size_t lastSpace = count;
        float estimate = 0.0f;

        for (size_t i = start; i < count; i++){
            if (codepoints[i] == 32){
                lastSpace = i;
            }

            estimate += advances[i];

            if (estimate > paragraph.width && i > start){
                breakAt = (lastSpace > start && lastSpace < i) ? lastSpace : i;
                break;
            }
        }

        //the guess is not binding, a letter that was medial inside the paragraph
        //becomes a wider final form at the break, so give ground until it fits
        while (true){
            shapeLine(font, paragraph, start, breakAt, line);
            if (line.width <= paragraph.width)
                break;
            if (breakAt <= start + 1)
                break; //a single cluster wider than the budget, nothing to gain

            size_t retreat = breakAt - 1;
            for (size_t j = breakAt - 1; j > start; j--){
                if (codepoints[j] == 32){
                    retreat = j;
                    break;
                }
            }
            breakAt = retreat;
        }

        //a break on a space swallows it, like a newline would
        start = (breakAt < count && codepoints[breakAt] == 32) ? breakAt + 1 : breakAt;
        line.wrapped = start < count;

        paragraph.lines.push_back(std::move(line));
        line = ShapedLine();
    }
}

std::shared_ptr<TextLayout::ShapedParagraph> TextLayout::getParagraph(const TextBlock& block, float width){
    std::shared_ptr<ShapedParagraph> paragraph = std::make_shared<ShapedParagraph>();
    paragraph->codepoints.assign(text.codepoints.begin() + block.start, text.codepoints.begin() + block.end);
    paragraph->chains.reserve(block.end - block.start);
    paragraph->width = width;

    for (size_t i = block.start; i < block.end; i++){
        paragraph->chains.push_back(styleChains[text.styleIndices[i]]);
        // a ligature takes one style, so it stays inside one
        if (i > block.start && text.styleIndices[i] != text.styleIndices[i - 1]){
            paragraph->breaks.resize(block.end - block.start, 0);
            paragraph->breaks[i - block.start] = 1;
        }
    }
    for (size_t i = getFirstImage(block.start); i < text.images.size() && text.images[i].character < block.end; i++){
        paragraph->boxes.resize(block.end - block.start, 0.0f);
        paragraph->boxes[text.images[i].character - block.start] = getImageSize(i).x;
    }

    //FNV-1a
    uint64_t hash = 14695981039346656037ull;
    auto add = [&hash](const void* data, size_t size){
        for (size_t i = 0; i < size; i++){
            hash = (hash ^ ((const unsigned char*)data)[i]) * 1099511628211ull;
        }
    };
    add(paragraph->codepoints.data(), paragraph->codepoints.size() * sizeof(uint32_t));
    add(paragraph->chains.data(), paragraph->chains.size() * sizeof(unsigned int));
    add(paragraph->breaks.data(), paragraph->breaks.size());
    add(&width, sizeof(width));

    for (auto* cache : {&paragraphs, &lastParagraphs}){
        auto range = cache->equal_range(hash);
        for (auto it = range.first; it != range.second; ++it){
            const ShapedParagraph& cached = *it->second;
            if (cached.width == width && cached.codepoints == paragraph->codepoints && cached.chains == paragraph->chains && cached.boxes == paragraph->boxes &&
                    cached.breaks == paragraph->breaks){
                std::shared_ptr<ShapedParagraph> found = it->second;
                if (cache == &lastParagraphs)
                    paragraphs.emplace(hash, found);
                return found;
            }
        }
    }

    shapeParagraph(*font, *paragraph);
    paragraphs.emplace(hash, paragraph);

    return paragraph;
}

size_t TextLayout::getFirstImage(size_t character) const{
    return std::lower_bound(text.images.begin(), text.images.end(), character, [](const TextImage& image, size_t character){
        return image.character < character;
    }) - text.images.begin();
}

Vector2 TextLayout::getImageSize(size_t image) const{
    const TextImage& textImage = text.images[image];
    const TextStyle& style = text.styles[text.styleIndices[textImage.character]];

    Vector2 natural(1.0f, 1.0f);
    if (image < options->images.size() && options->images[image].width > 0.0f && options->images[image].height > 0.0f)
        natural = Vector2(options->images[image].width, options->images[image].height);

    Vector2 size(textImage.width, textImage.height);
    if (size.x == 0.0f && size.y == 0.0f)
        size.y = style.size > 0.0f ? style.size : options->fontSize;
    if (size.x == 0.0f)
        size.x = size.y * natural.x / natural.y;
    if (size.y == 0.0f)
        size.y = size.x * natural.y / natural.x;

    return size;
}

float TextLayout::getImageTop(size_t image, float height, const STBText::LineMetrics& metrics) const{
    switch (text.images[image].align){
        case TextImageAlign::TOP:      return -metrics.ascent;
        case TextImageAlign::BASELINE: return -height;
        case TextImageAlign::BOTTOM:   return -metrics.descent - height;
        default:                       return -(metrics.ascent + metrics.descent + height) / 2.0f;
    }
}

TextLayout::LineBox TextLayout::arrangeLine(const TextBlock& block, const ShapedLine& shaped) const{
    const STBText::LineMetrics& first = font->getMetrics(styleChains[shaped.start < shaped.end ? text.styleIndices[block.start + shaped.start] : block.style]);

    LineBox line;
    line.shaped = &shaped;
    line.above = first.ascent;
    line.below = first.lineHeight - line.above;

    //a plain text has one style
    if (text.styles.size() == 1 && text.images.empty())
        return line;

    for (size_t i = block.start + shaped.start; i < block.start + shaped.end; i++){
        const STBText::LineMetrics& metrics = font->getMetrics(styleChains[text.styleIndices[i]]);
        if (&metrics != &first){
            line.above = std::max(line.above, (double)metrics.ascent);
            line.below = std::max(line.below, metrics.lineHeight - (double)metrics.ascent);
        }
    }
    for (size_t i = getFirstImage(block.start + shaped.start); i < text.images.size() && text.images[i].character < block.start + shaped.end; i++){
        const float height = getImageSize(i).y;
        const double top = getImageTop(i, height, font->getMetrics(styleChains[text.styleIndices[text.images[i].character]]));
        line.above = std::max(line.above, -top);
        line.below = std::max(line.below, top + height);
    }

    return line;
}

float TextLayout::getMinWidth(const FlowBox& flow) const{
    float minWidth = 0.0f;
    for (const BlockBox& box : flow.blocks){
        if (box.block->columns > 0){
            minWidth = std::max(minWidth, box.width);
            continue;
        }

        //the longest word
        for (const LineBox& line : box.lines){
            float word = 0.0f;
            for (const STBText::ShapedGlyph& glyph : line.shaped->glyphs){
                word = (box.paragraph->codepoints[glyph.cluster] == 32) ? 0.0f : word + glyph.xAdvance;
                minWidth = std::max(minWidth, box.indent + word);
            }
        }
    }

    return minWidth;
}

TextLayout::BlockBox TextLayout::arrangeTable(const TextBlock& block, float width){
    const size_t columns = block.columns;
    const float spacing = options->fontSize * tableSpacing;

    BlockBox box;
    box.block = &block;
    box.columnWidths.assign(columns, 0.0f);

    std::vector<float> minWidths(columns, 0.0f);
    std::vector<int> expands(columns, 0);

    for (size_t i = 0; i < block.cells.size(); i++){
        const TextCell& cell = block.cells[i];
        const float padding = cell.padding.x + cell.padding.z;
        const FlowBox natural = arrangeFlow(cell.blocks, -1.0f);

        float& columnWidth = box.columnWidths[i % columns];
        columnWidth = std::max(columnWidth, std::ceil(natural.width) + padding);
        float& minWidth = minWidths[i % columns];
        minWidth = std::max(minWidth, std::ceil(getMinWidth(natural)) + padding);
        expands[i % columns] = std::max(expands[i % columns], cell.expand);
    }

    float total = 0.0f;
    float minTotal = 0.0f;
    int expand = 0;
    for (size_t i = 0; i < columns; i++){
        total += box.columnWidths[i];
        minTotal += minWidths[i];
        expand += expands[i];
    }

    const float available = width - spacing * (columns - 1);
    if (width >= 0.0f && total > available){
        //each column gives what it has over its longest word
        const float share = (total > minTotal) ? std::clamp((available - minTotal) / (total - minTotal), 0.0f, 1.0f) : 0.0f;
        for (size_t i = 0; i < columns; i++){
            box.columnWidths[i] = minWidths[i] + (box.columnWidths[i] - minWidths[i]) * share;
        }
    }else if (width >= 0.0f && expand > 0){
        for (size_t i = 0; i < columns; i++){
            box.columnWidths[i] += (available - total) * expands[i] / expand;
        }
    }

    for (size_t i = 0; i < block.cells.size(); i++){
        const TextCell& cell = block.cells[i];
        if (i % columns == 0)
            box.rowHeights.push_back(0.0);

        FlowBox flow = arrangeFlow(cell.blocks, std::max(box.columnWidths[i % columns] - cell.padding.x - cell.padding.z, 1.0f));
        box.rowHeights.back() = std::max(box.rowHeights.back(), flow.height + cell.padding.y + cell.padding.w);
        box.cells.push_back(std::move(flow));
    }

    box.width = spacing * (columns - 1);
    for (float columnWidth : box.columnWidths){
        box.width += columnWidth;
    }

    return box;
}

TextLayout::FlowBox TextLayout::arrangeFlow(const std::vector<TextBlock>& blocks, float width){
    FlowBox flow;

    for (const TextBlock& block : blocks){
        const float indent = block.indent * options->fontSize * indentSize;
        const float blockWidth = (width >= 0.0f && indent > 0.0f) ? std::max(width - indent, 1.0f) : width;

        BlockBox box;
        if (block.columns > 0){
            box = arrangeTable(block, blockWidth);
            box.top = flow.height;
            for (double rowHeight : box.rowHeights){
                flow.height += rowHeight;
            }
            if (!box.rowHeights.empty())
                flow.height += options->fontSize * tableSpacing * (box.rowHeights.size() - 1);
        }else{
            box.block = &block;
            box.top = flow.height;
            box.width = 0.0f;
            box.paragraph = getParagraph(block, blockWidth);
            for (const ShapedLine& shaped : box.paragraph->lines){
                LineBox line = arrangeLine(block, shaped);
                line.top = flow.height;
                flow.height += line.above + line.below;
                box.width = std::max(box.width, shaped.width);
                box.lines.push_back(line);
            }

            if (!block.marker.empty()){
                RichText marker;
                marker.setPlain(block.marker, TextAlign::LEFT);
                const std::vector<unsigned int> chains(marker.codepoints.size(), styleChains[block.style]);
                font->shape(marker.codepoints, chains, std::vector<float>(), std::vector<unsigned char>(), 0, marker.codepoints.size(), box.marker);
            }
        }

        box.indent = indent;
        flow.width = std::max(flow.width, indent + box.width);
        flow.blocks.push_back(std::move(box));
    }

    return flow;
}

float TextLayout::getOutlineSize(const TextStyle& style) const{
    const float outlineSize = style.outlineSize >= 0.0f ? style.outlineSize : options->outlineSize;

    //past the size of the letters it only gets slow to make
    return std::min(outlineSize, style.size > 0.0f ? style.size : options->fontSize);
}

//a grow in the middle of the layout would move the texcoords already written
void TextLayout::drawGlyphs(const FlowBox& flow){
    auto draw = [&](const STBText::ShapedGlyph& glyph, const TextStyle& style){
        if (glyph.face == STBText::NO_FACE)
            return;
        font->getGlyph(glyph.face, glyph.glyphIndex);
        if (getOutlineSize(style) > 0.0f)
            font->getGlyph(font->getOutlineFace(glyph.face, getOutlineSize(style)), glyph.glyphIndex);
    };

    for (const BlockBox& box : flow.blocks){
        for (const FlowBox& cell : box.cells){
            drawGlyphs(cell);
        }
        for (const STBText::ShapedGlyph& glyph : box.marker){
            draw(glyph, text.styles[box.block->style]);
        }
        for (const LineBox& line : box.lines){
            for (const STBText::ShapedGlyph& glyph : line.shaped->glyphs){
                draw(glyph, text.styles[text.styleIndices[box.block->start + glyph.cluster]]);
            }
        }
    }
}

void TextLayout::addQuad(TextLayer layer, size_t character, float x0, double y0, float x1, double y1, const Vector4& color){
    const Vector2 solid = font->getSolidTexcoord();

    TextQuad quad;
    quad.layer = layer;
    quad.character = (unsigned int)character;
    quad.x0 = x0;
    quad.y0 = (float)y0;
    quad.x1 = x1;
    quad.y1 = (float)y1;
    quad.s0 = quad.s1 = solid.x;
    quad.t0 = quad.t1 = solid.y;
    quad.color = color;

    quads->push_back(quad);
}

bool TextLayout::addGlyph(const STBText::ShapedGlyph& shapedGlyph, const TextStyle& style, float pen, double baseline, float alpha, TextQuad quad){
    auto add = [&](TextLayer layer, unsigned int face, const Vector4& color, const Vector2& offset){
        const STBText::FontGlyph* glyph = font->getGlyph(face, shapedGlyph.glyphIndex);
        if (!glyph)
            return false;

        //aligned to integer, like stbtt_GetPackedQuad does
        quad.layer = layer;
        quad.x0 = std::floor(pen + shapedGlyph.xOffset + glyph->xoff + 0.5f) + offset.x;
        quad.y0 = (float)std::floor(baseline - shapedGlyph.yOffset + glyph->yoff + 0.5) + offset.y;
        quad.x1 = quad.x0 + (glyph->xoff2 - glyph->xoff);
        quad.y1 = quad.y0 + (glyph->yoff2 - glyph->yoff);
        quad.s0 = glyph->s0;
        quad.t0 = glyph->t0;
        quad.s1 = glyph->s1;
        quad.t1 = glyph->t1;
        quad.color = color;
        quad.color.w *= alpha;

        //spaces have none
        if (glyph->xoff2 > glyph->xoff)
            quads->push_back(quad);

        return true;
    };

    const float outlineSize = getOutlineSize(style);
    const unsigned int outlineFace = outlineSize > 0.0f ? font->getOutlineFace(shapedGlyph.face, outlineSize) : shapedGlyph.face;

    if (options->shadow)
        add(TextLayer::SHADOW, outlineFace, Vector4(-1.0f, -1.0f, -1.0f, style.color.w), options->shadowOffset);
    if (outlineSize > 0.0f)
        add(TextLayer::OUTLINE, outlineFace, style.outlineColor, Vector2(0.0f, 0.0f));
    if (!add(TextLayer::GLYPHS, shapedGlyph.face, style.color, Vector2(0.0f, 0.0f)))
        return false;

    if (quad.x0 < minX)
        minX = (int)quad.x0;
    if (quad.x1 > maxX)
        maxX = (int)quad.x1;

    return true;
}

void TextLayout::addImage(size_t image, float pen, double baseline, float alpha, TextQuad quad){
    const Image source = image < options->images.size() ? options->images[image] : Image();
    const Vector2 size = getImageSize(image);
    const STBText::LineMetrics& metrics = font->getMetrics(styleChains[text.styleIndices[text.images[image].character]]);

    const float left = std::floor(pen + 0.5f);
    const float top = (float)std::floor(baseline + getImageTop(image, size.y, metrics) + 0.5);

    if (left < minX)
        minX = (int)left;
    if (left + size.x > maxX)
        maxX = (int)(left + size.x);

    //still loading, or missing
    if (source.texture < 0)
        return;

    quad.texture = source.texture;
    quad.x0 = left + source.region.getX() * size.x;
    quad.y0 = top + source.region.getY() * size.y;
    quad.x1 = quad.x0 + source.region.getWidth() * size.x;
    quad.y1 = quad.y0 + source.region.getHeight() * size.y;
    quad.s0 = source.rect.getX();
    quad.t0 = source.rect.getY();
    quad.s1 = source.rect.getX() + source.rect.getWidth();
    quad.t1 = source.rect.getY() + source.rect.getHeight();
    quad.color = text.images[image].color;
    quad.color.w *= alpha;

    quads->push_back(quad);
}

void TextLayout::addLine(const BlockBox& box, const LineBox& line, float x, double top, float width){
    const TextBlock& block = *box.block;
    const ShapedLine& shaped = *line.shaped;
    const size_t start = block.start + shaped.start;
    const size_t end = block.start + shaped.end;
    const double baseline = top + line.above;

    const float free = width - shaped.width;
    float wordSpacing = 0.0f;
    if (block.align == TextAlign::CENTER){
        x += free / 2.0f;
    }else if (block.align == TextAlign::RIGHT){
        x += free;
    }else if (block.align == TextAlign::JUSTIFY && shaped.wrapped && free > 0.0f){
        const size_t spaces = std::count(text.codepoints.begin() + start, text.codepoints.begin() + end, 32u);
        if (spaces > 0)
            wordSpacing = free / spaces;
    }

    float pen = x;
    float effectX = 0.0f;
    size_t effectCharacter = 0;
    bool joining = false;

    //a codepoint inside a ligature has none
    std::vector<bool> clusterSet(end - start, false);

    for (const STBText::ShapedGlyph& glyph : shaped.glyphs){
        const size_t character = block.start + glyph.cluster;
        const TextStyle& style = text.styles[text.styleIndices[character]];
        const bool space = text.codepoints[character] == 32;

        if (!joining || !glyph.joined || !style.connected){
            effectX = pen;
            effectCharacter = character;
        }
        joining = glyph.joined && !space;

        const float alpha = getFade(style, character);

        TextQuad quad;
        quad.character = (unsigned int)character;
        quad.effects = style.effects;
        quad.effectX = effectX;
        quad.effectCharacter = (unsigned int)effectCharacter;

        if (glyph.face == STBText::NO_FACE){
            //the codepoint of images can be in the source too
            const size_t image = getFirstImage(character);
            if (image < text.images.size() && text.images[image].character == character)
                addImage(image, pen, baseline, alpha, quad);
        }else if (!addGlyph(glyph, style, pen, baseline, alpha, quad)){
            continue;
        }

        const float glyphStart = pen;
        pen += glyph.xAdvance + (space ? wordSpacing : 0.0f);

        if (pen > maxX)
            maxX = (int)pen;

        charPositions[character] = Vector2(pen, (float)baseline);

        CharExtent& extent = charExtents[character];
        if (!clusterSet[character - start]){
            extent.left = glyphStart;
            extent.right = pen;
        }else{
            //several glyphs of the same cluster, take the whole span they cover
            extent.left = std::min(extent.left, glyphStart);
            extent.right = std::max(extent.right, pen);
        }
        extent.y = (float)baseline;
        extent.rtl = glyph.rtl;

        clusterSet[character - start] = true;
    }

    //a cluster covers every codepoint up to the next one, and they share its glyphs,
    //so they split its width. Inside an RTL run the first owns the rightmost slice
    Vector2 lastPosition(x, (float)baseline);
    for (size_t i = start; i < end; i++){
        if (!clusterSet[i - start]){
            charPositions[i] = lastPosition;
            charExtents[i] = {lastPosition.x, lastPosition.x, lastPosition.y, false};
            continue;
        }

        size_t covered = 1;
        while (i + covered < end && !clusterSet[i + covered - start]){
            covered++;
        }

        const CharExtent cluster = charExtents[i];
        const float slice = (cluster.right - cluster.left) / (float)covered;
        lastPosition = charPositions[i];

        for (size_t j = 0; j < covered; j++){
            CharExtent& extent = charExtents[i + j];

            extent = cluster;
            if (cluster.rtl){
                extent.right = cluster.right - slice * j;
                extent.left = extent.right - slice;
            }else{
                extent.left = cluster.left + slice * j;
                extent.right = extent.left + slice;
            }

            charPositions[i + j] = lastPosition;
        }

        i += covered - 1;
    }

    //the space the break swallowed
    if (end < block.end && text.codepoints[end] == 32){
        charPositions[end] = lastPosition;
        charExtents[end] = {lastPosition.x, lastPosition.x, lastPosition.y, false};
    }

    lines.push_back({start, end, Rect(x, (float)top, pen - x, (float)(line.above + line.below))});

    addDecorations(start, end, top, baseline, baseline + line.below);
}

void TextLayout::addDecorations(size_t start, size_t end, double top, double baseline, double bottom){
    //a link is one area while its letters touch
    const size_t firstLink = links.size();
    const size_t firstHint = hints.size();
    auto addArea = [&](std::vector<TextArea>& areas, size_t first, int index, size_t character, const CharExtent& extent){
        for (size_t i = first; i < areas.size(); i++){
            const float left = areas[i].rect.getX();
            const float right = left + areas[i].rect.getWidth();
            if (areas[i].index == index && extent.left <= right + 0.5f && extent.right >= left - 0.5f){
                areas[i].rect.setX(std::min(left, extent.left));
                areas[i].rect.setWidth(std::max(right, extent.right) - areas[i].rect.getX());
                return;
            }
        }
        areas.push_back({index, character, Rect(extent.left, (float)top, extent.right - extent.left, (float)(bottom - top))});
    };

    for (size_t i = start; i < end; i++){
        const TextStyle& style = text.styles[text.styleIndices[i]];
        const CharExtent& extent = charExtents[i];

        if (style.background.w > 0.0f)
            addQuad(TextLayer::BACKGROUND, i, extent.left, top, extent.right, bottom, style.background);
        if (i >= options->selectionStart && i < options->selectionEnd)
            addQuad(TextLayer::BACKGROUND, i, extent.left, top, extent.right, bottom, options->selectionColor);
        if (style.foreground.w > 0.0f)
            addQuad(TextLayer::FOREGROUND, i, extent.left, top, extent.right, bottom, style.foreground);

        bool underline = style.underline;
        if (style.link >= 0){
            const TextUnderline when = text.links[style.link].underline;
            underline = underline || when == TextUnderline::ALWAYS || (when == TextUnderline::HOVER && style.link == options->hoveredLink);
            addArea(links, firstLink, style.link, i, extent);
        }
        if (style.hint >= 0)
            addArea(hints, firstHint, style.hint, i, extent);

        const STBText::LineMetrics& metrics = font->getMetrics(styleChains[text.styleIndices[i]]);
        // a line under faded letters fades with them
        auto addStroke = [&](float y, float size, const Vector4& color){
            const double y0 = std::floor(baseline + y + 0.5);
            Vector4 stroke = color.x < 0.0f ? style.color : color;
            stroke.w *= getFade(style, i);
            addQuad(TextLayer::GLYPHS, i, extent.left, y0, extent.right, y0 + std::floor(size + 0.5f), stroke);
            quads->back().effects = style.effects;
            quads->back().effectX = extent.left;
            quads->back().effectCharacter = (unsigned int)i;
        };
        if (underline)
            addStroke(metrics.underlineY, metrics.underlineSize, style.underlineColor);
        if (style.strikethrough)
            addStroke(metrics.strikethroughY, metrics.strikethroughSize, style.strikethroughColor);
    }
}

void TextLayout::addTable(const BlockBox& box, float x, double top){
    const TextBlock& block = *box.block;
    const float spacing = options->fontSize * tableSpacing;

    double rowTop = top;
    for (size_t i = 0; i < block.cells.size(); i++){
        const TextCell& cell = block.cells[i];
        const size_t column = i % block.columns;
        const size_t row = i / block.columns;

        float left = x;
        for (size_t c = 0; c < column; c++){
            left += box.columnWidths[c] + spacing;
        }
        if (column == 0 && row > 0)
            rowTop += box.rowHeights[row - 1] + spacing;

        const size_t character = cell.blocks.empty() ? block.start : cell.blocks[0].start;
        const float right = left + box.columnWidths[column];
        const double rowBottom = rowTop + box.rowHeights[row];

        if (cell.background.w > 0.0f)
            addQuad(TextLayer::BACKGROUND, character, left, rowTop, right, rowBottom, cell.background);
        if (cell.border.w > 0.0f){
            addQuad(TextLayer::BACKGROUND, character, left, rowTop, right, rowTop + 1.0, cell.border);
            addQuad(TextLayer::BACKGROUND, character, left, rowBottom - 1.0, right, rowBottom, cell.border);
            addQuad(TextLayer::BACKGROUND, character, left, rowTop + 1.0, left + 1.0f, rowBottom - 1.0, cell.border);
            addQuad(TextLayer::BACKGROUND, character, right - 1.0f, rowTop + 1.0, right, rowBottom - 1.0, cell.border);
        }

        addFlow(box.cells[i], left + cell.padding.x, rowTop + cell.padding.y, right - left - cell.padding.x - cell.padding.z);
    }

    maxX = std::max(maxX, (int)std::ceil(x + box.width));
}

void TextLayout::addFlow(const FlowBox& flow, float x, double top, float width){
    for (const BlockBox& box : flow.blocks){
        const TextBlock& block = *box.block;
        const bool right = block.align == TextAlign::RIGHT;
        const float left = right ? x : x + box.indent;
        const float blockWidth = width - box.indent;

        if (block.columns > 0){
            const float free = blockWidth - box.width;
            addTable(box, left + (block.align == TextAlign::CENTER ? free / 2.0f : right ? free : 0.0f), top + box.top);
            continue;
        }

        //beside the first line, in the indent
        float pen = right ? left + blockWidth + options->fontSize * markerGap : left - options->fontSize * markerGap;
        for (const STBText::ShapedGlyph& glyph : box.marker){
            pen -= right ? 0.0f : glyph.xAdvance;
        }
        for (const STBText::ShapedGlyph& glyph : box.marker){
            TextQuad quad;
            quad.character = (unsigned int)block.start;
            addGlyph(glyph, text.styles[block.style], pen, top + box.lines[0].top + box.lines[0].above, 1.0f, quad);
            pen += glyph.xAdvance;
        }

        for (const LineBox& line : box.lines){
            addLine(box, line, left, top + line.top, blockWidth);
        }
    }
}

void TextLayout::build(STBText& font, const Options& options, std::vector<TextQuad>& quads){
    this->font = &font;
    this->options = &options;
    this->quads = &quads;

    quads.clear();
    ranges.clear();
    lines.clear();
    links.clear();
    hints.clear();
    placeholderColor.reset();
    charPositions.assign(text.codepoints.size(), Vector2(0, 0));
    charExtents.assign(text.codepoints.size(), CharExtent());

    styleChains.clear();
    for (const TextStyle& style : text.styles){
        styleChains.push_back(font.getChain(style.font, style.size > 0.0f ? style.size : options.fontSize, style.bold, style.italic));
    }

    minX = 0;
    maxX = 0;

    lastParagraphs = std::move(paragraphs);
    paragraphs.clear();

    const FlowBox flow = arrangeFlow(text.blocks, (options.multiline && options.fixedWidth) ? options.width : -1.0f);
    drawGlyphs(flow);

    const BlockBox& firstBlock = flow.blocks.front();
    ascent = firstBlock.lines.empty() ? font.getAscent() : (float)firstBlock.lines[0].above;

    addFlow(flow, 0.0f, -(double)ascent, options.fixedWidth ? options.width : flow.width);

    lastParagraphs.clear();

    width = (unsigned int)(maxX - minX);
    height = (unsigned int)std::ceil(flow.height - 0.01);

    //in reading order, so the first quads are a text half typed
    auto before = [](const TextQuad& a, const TextQuad& b){
        if (a.layer != b.layer)
            return a.layer < b.layer;
        if (a.texture != b.texture)
            return a.texture < b.texture;
        return a.character < b.character;
    };
    if (!std::is_sorted(quads.begin(), quads.end(), before))
        std::stable_sort(quads.begin(), quads.end(), before);

    for (size_t i = 0; i < quads.size(); i++){
        if (ranges.empty() || ranges.back().layer != quads[i].layer || ranges.back().texture != quads[i].texture)
            ranges.push_back({quads[i].layer, quads[i].texture, (unsigned int)i, {}});
        ranges.back().characters.push_back(quads[i].character);
    }

    this->font = NULL;
    this->options = NULL;
    this->quads = NULL;
}

//cells of a table can be side by side
const TextLine* TextLayout::getLineAt(Vector2 point) const{
    auto getDistance = [](float value, float start, float end){
        return std::max(std::max(start - value, value - end), 0.0f);
    };

    const TextLine* line = nullptr;
    Vector2 nearest(0.0f, 0.0f);
    for (const TextLine& candidate : lines){
        const Rect& rect = candidate.rect;
        const Vector2 distance(getDistance(point.x, rect.getX(), rect.getX() + rect.getWidth()), getDistance(point.y, rect.getY(), rect.getY() + rect.getHeight()));
        if (!line || distance.y < nearest.y || (distance.y == nearest.y && distance.x < nearest.x)){
            line = &candidate;
            nearest = distance;
        }
    }

    return line;
}

//the order on screen is not the one of the text
size_t TextLayout::getCharacterAt(const TextLine& line, float x, bool& after, const std::vector<CharExtent>& extents) const{
    size_t character = line.start;
    float nearest = -1.0f;
    after = false;
    for (size_t i = line.start; i < line.end && i < extents.size(); i++){
        const CharExtent& extent = extents[i];
        const float distance = std::max(std::max(extent.left - x, x - extent.right), 0.0f);
        if (nearest < 0.0f || distance < nearest){
            nearest = distance;
            const float middle = (extent.left + extent.right) * 0.5f;
            character = i;
            after = extent.rtl ? x < middle : x > middle;
        }
    }

    return character;
}

size_t TextLayout::getCaretAt(Vector2 point, const std::vector<CharExtent>& extents) const{
    const TextLine* line = getLineAt(point);
    if (!line)
        return 0;

    bool after = false;
    const size_t character = getCharacterAt(*line, point.x, after, extents);

    return (after && line->start < line->end) ? character + 1 : character;
}

void TextLayout::getWordAt(Vector2 point, const std::vector<CharExtent>& extents, size_t& start, size_t& end) const{
    enum class Kind{ SPACE, WORD, SIGN };
    auto getKind = [this](size_t i){
        const uint32_t codepoint = text.codepoints[i];
        if (codepoint == 32 || codepoint == 9 || codepoint == 0xA0 || codepoint == 0x3000)
            return Kind::SPACE;
        const bool letter = codepoint < 128 ? std::isalnum((int)codepoint) || codepoint == '_' : codepoint != RichText::IMAGE_CODEPOINT && (codepoint < 0x2000 || codepoint > 0x206F);
        return letter ? Kind::WORD : Kind::SIGN;
    };

    //in its line, as the next paragraph starts where this one ends
    const TextLine* line = getLineAt(point);
    start = end = line ? line->start : 0;
    if (!line || line->start == line->end)
        return;

    bool after = false;
    start = getCharacterAt(*line, point.x, after, extents);
    end = start + 1;
    const Kind kind = getKind(start);
    if (kind == Kind::SIGN)
        return;
    while (start > line->start && getKind(start - 1) == kind) start--;
    while (end < line->end && getKind(end) == kind) end++;
}

int TextLayout::getCharacterAt(Vector2 point, const std::vector<CharExtent>& extents) const{
    for (const TextLine& line : lines){
        const Rect& rect = line.rect;
        if (point.y < rect.getY() || point.y > rect.getY() + rect.getHeight())
            continue;
        for (size_t i = line.start; i < line.end && i < extents.size(); i++){
            if (point.x >= extents[i].left && point.x <= extents[i].right)
                return (int)i;
        }
    }

    return -1;
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "STBText.h"

#include <algorithm>
#include <cmath>
#include <string>
#include "Log.h"
#include "io/Data.h"
#include "DefaultFont.h"
#include "DefaultFontArabic.h"
#include "RichText.h"

#include "stb_truetype.h"
#include "hb.h"
#include "hb-ot.h"
#include "SheenBidi/SheenBidi.h"

using namespace doriax;

//share of the font size a generated bold grows on each side
static const float boldGrow = 0.018f;
//run over rise of a generated italic
static const float italicSlant = 0.21f;

//held by pointer, stb_truetype and HarfBuzz both keep references into the data
struct STBText::FontFile {
    Data data;
    stbtt_fontinfo info;

    hb_blob_t* blob = NULL;
    hb_face_t* face = NULL;
    hb_font_t* font = NULL;

    ~FontFile();
};

STBText::STBText() {
    fontLoaded = false;

    atlasWidth = 0;
    atlasHeight = 0;
    atlasVersion = 0;

    textureData = NULL;
    textureVersion = 0;
}

STBText::~STBText() {
    files.clear();

    if (textureData){
        delete textureData;
    }
}

uint64_t STBText::glyphKey(unsigned int face, uint32_t glyphIndex){
    return ((uint64_t)face << 32) | (uint64_t)glyphIndex;
}

STBText::FontFile::~FontFile(){
    if (font)
        hb_font_destroy(font);
    if (face)
        hb_face_destroy(face);
    if (blob)
        hb_blob_destroy(blob);
}

int STBText::addFile(FontFile* file, const std::string& label){
    //font collections (.ttc) keep the first table directory past the start of the file
    int fontOffset = stbtt_GetFontOffsetForIndex(file->data.getMemPtr(), 0);
    if (fontOffset < 0) {
        fontOffset = 0;
    }

    if (!stbtt_InitFont(&file->info, file->data.getMemPtr(), fontOffset)) {
        Log::error("Failed to initialize font: %s", label.c_str());
        return -1;
    }

    file->blob = hb_blob_create((const char*)file->data.getMemPtr(), file->data.length(), HB_MEMORY_MODE_READONLY, NULL, NULL);
    file->face = hb_face_create(file->blob, 0);
    file->font = hb_font_create(file->face);

    if (!file->font || file->face == hb_face_get_empty()){
        Log::error("Failed to create shaper for font: %s", label.c_str());
        return -1;
    }

    //shaper stays in font units, positions are multiplied by scale when read
    unsigned int upem = hb_face_get_upem(file->face);
    hb_font_set_scale(file->font, (int)upem, (int)upem);

    return (int)files.size();
}

int STBText::getFile(const std::string& fontpath){
    auto it = filePaths.find(fontpath);
    if (it != filePaths.end())
        return it->second;

    std::unique_ptr<FontFile> file(new FontFile());
    int index = -1;

    if (file->data.open(fontpath.c_str()) != FileErrors::FILEDATA_OK) {
        Log::error("Font file not found: %s", fontpath.c_str());
    }else{
        index = addFile(file.get(), fontpath);
    }

    if (index >= 0)
        files.push_back(std::move(file));
    filePaths[fontpath] = index;

    return index;
}

void STBText::addBuiltInFiles(){
    //Roboto first, the metrics and the .notdef box come from it
    const struct { unsigned char* data; unsigned int length; const char* label; } fonts[] = {
        {roboto_regular_ttf, roboto_regular_ttf_len, "built-in Roboto"},
        {noto_sans_arabic_ttf, noto_sans_arabic_ttf_len, "built-in Noto Sans Arabic"}
    };

    for (const auto& font : fonts){
        std::unique_ptr<FontFile> file(new FontFile());

        if (file->data.open(font.data, font.length, false, false) != FileErrors::FILEDATA_OK) {
            Log::error("Can't open font: %s", font.label);
            continue;
        }

        int index = addFile(file.get(), font.label);
        if (index >= 0){
            files.push_back(std::move(file));
            baseFiles.push_back(index);
        }
    }
}

unsigned int STBText::getFace(const FontFace& face){
    for (unsigned int i = 0; i < faces.size(); i++){
        if (faces[i].file == face.file && faces[i].scale == face.scale && faces[i].grow == face.grow && faces[i].spacing == face.spacing && faces[i].slanted == face.slanted)
            return i;
    }

    faces.push_back(face);

    return (unsigned int)faces.size() - 1;
}

STBText::LineMetrics STBText::getFaceMetrics(const FontFace& face) const{
    const FontFile& file = *files[face.file];

    int ascent, descent, lineGap;
    stbtt_GetFontVMetrics(&file.info, &ascent, &descent, &lineGap);

    LineMetrics metrics;
    metrics.ascent = ascent * face.scale;
    metrics.descent = descent * face.scale;
    metrics.lineGap = lineGap * face.scale;
    metrics.lineHeight = (ascent - descent + lineGap) * face.scale;

    auto position = [&](hb_ot_metrics_tag_t tag){
        hb_position_t value = 0;
        hb_ot_metrics_get_position_with_fallback(file.font, tag, &value);
        return value * face.scale;
    };
    metrics.underlineY = -position(HB_OT_METRICS_TAG_UNDERLINE_OFFSET);
    metrics.underlineSize = std::max(position(HB_OT_METRICS_TAG_UNDERLINE_SIZE), 1.0f);
    metrics.strikethroughY = -position(HB_OT_METRICS_TAG_STRIKEOUT_OFFSET);
    metrics.strikethroughSize = std::max(position(HB_OT_METRICS_TAG_STRIKEOUT_SIZE), 1.0f);

    return metrics;
}

unsigned int STBText::getChain(const std::string& fontpath, float fontSize, bool bold, bool italic){
    const std::string id = fontpath + "|" + std::to_string(fontSize) + (bold ? "b" : "") + (italic ? "i" : "");
    auto it = chainIds.find(id);
    if (it != chainIds.end())
        return it->second;

    FontChain chain;
    auto addFace = [&](int file, bool hasBold, bool hasItalic){
        if (file < 0)
            return;
        FontFace face;
        face.file = (unsigned int)file;
        face.scale = stbtt_ScaleForPixelHeight(&files[file]->info, fontSize);
        face.grow = (bold && !hasBold) ? fontSize * boldGrow : 0.0f;
        face.spacing = face.grow * 2.0f;
        face.slanted = italic && !hasItalic;
        chain.faces.push_back(getFace(face));
    };

    if (!fontpath.empty()){
        addFace(getFile(fontpath), false, false);
    }else if (bold && italic && !styleFonts[2].empty()){
        addFace(getFile(styleFonts[2]), true, true);
    }else if (bold && !styleFonts[0].empty()){
        addFace(getFile(styleFonts[0]), true, false);
    }else if (italic && !styleFonts[1].empty()){
        addFace(getFile(styleFonts[1]), false, true);
    }

    for (unsigned int file : baseFiles){
        addFace((int)file, false, false);
    }

    if (chain.faces.empty())
        return 0;

    //line metrics come from the primary font, fallbacks follow its baseline
    chain.metrics = getFaceMetrics(faces[chain.faces[0]]);
    chains.push_back(chain);
    chainIds[id] = (unsigned int)chains.size() - 1;

    return (unsigned int)chains.size() - 1;
}

const STBText::LineMetrics& STBText::getMetrics(unsigned int chain) const{
    static const LineMetrics none;

    return chain < chains.size() ? chains[chain].metrics : none;
}

unsigned int STBText::getOutlineFace(unsigned int face, float outlineSize){
    FontFace outline = faces[face];
    outline.grow += outlineSize;

    return getFace(outline);
}

unsigned int STBText::selectFace(uint32_t codepoint, const FontChain& chain, unsigned int current) const{
    //nothing to fall back to, skip the coverage lookups
    if (chain.faces.size() <= 1)
        return chain.faces[0];

    auto covers = [&](unsigned int face){
        return stbtt_FindGlyphIndex(&files[faces[face].file]->info, (int)codepoint) != 0;
    };

    if (current != NO_FACE && std::find(chain.faces.begin(), chain.faces.end(), current) != chain.faces.end() && covers(current))
        return current;

    for (unsigned int face : chain.faces){
        if (covers(face))
            return face;
    }

    //uncovered, the primary font draws its .notdef box
    return chain.faces[0];
}

void STBText::shapeRun(const std::vector<uint32_t>& codepoints, size_t offset, size_t length, bool rtl, unsigned int face, uint32_t script, const std::vector<size_t>& cuts, std::vector<ShapedGlyph>& shaped){
    if (length == 0 || face >= faces.size())
        return;

    const FontFace fontFace = faces[face];

    hb_buffer_t* buffer = hb_buffer_create();
    unsigned int count = 0;
    hb_glyph_info_t* infos = NULL;

    auto shapeWith = [&](const std::vector<hb_feature_t>& features){
        hb_buffer_clear_contents(buffer);
        hb_buffer_add_utf32(buffer, codepoints.data(), (int)codepoints.size(), (unsigned int)offset, (int)length);
        //direction and script are already resolved for this run, only language is guessed
        hb_buffer_set_direction(buffer, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
        hb_buffer_set_script(buffer, (hb_script_t)script);
        hb_buffer_guess_segment_properties(buffer);
        hb_shape(files[fontFace.file]->font, buffer, features.empty() ? NULL : features.data(), (unsigned int)features.size());
        infos = hb_buffer_get_glyph_infos(buffer, &count);
    };
    shapeWith({});

    //a ligature over a cut is shaped again as its letters
    std::vector<hb_feature_t> features;
    auto cut = std::upper_bound(cuts.begin(), cuts.end(), offset);
    if (cut != cuts.end() && *cut < offset + length){
        //where the clusters start, in the order of the text
        std::vector<size_t> starts(count);
        for (unsigned int i = 0; i < count; i++){
            starts[i] = infos[i].cluster;
        }
        std::sort(starts.begin(), starts.end());
        for (; cut != cuts.end() && *cut < offset + length; ++cut){
            auto next = std::upper_bound(starts.begin(), starts.end(), *cut);
            const size_t start = (next != starts.begin()) ? *(next - 1) : offset;
            if (start == *cut)
                continue;
            const size_t end = (next != starts.end()) ? *next : offset + length;
            for (hb_tag_t tag : {HB_TAG('l','i','g','a'), HB_TAG('c','l','i','g'), HB_TAG('d','l','i','g'), HB_TAG('h','l','i','g')}){
                features.push_back({tag, 0, (unsigned int)start, (unsigned int)end});
            }
        }
    }
    if (!features.empty())
        shapeWith(features);

    hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buffer, &count);

    const bool joined = script == HB_SCRIPT_ARABIC || script == HB_SCRIPT_SYRIAC || script == HB_SCRIPT_NKO || script == HB_SCRIPT_MONGOLIAN || script == HB_SCRIPT_ADLAM;

    for (unsigned int i = 0; i < count; i++){
        ShapedGlyph glyph;

        glyph.face = face;
        glyph.rtl = rtl;
        glyph.joined = joined;
        glyph.glyphIndex = infos[i].codepoint;
        glyph.cluster = (size_t)infos[i].cluster;
        glyph.xOffset = positions[i].x_offset * fontFace.scale;
        glyph.yOffset = positions[i].y_offset * fontFace.scale;
        glyph.xAdvance = positions[i].x_advance * fontFace.scale;

        //a mark keeps its place over the letter
        if (fontFace.spacing > 0.0f && glyph.xAdvance > 0.0f){
            glyph.xOffset += fontFace.spacing / 2.0f;
            glyph.xAdvance += fontFace.spacing;
        }

        shaped.push_back(glyph);
    }

    hb_buffer_destroy(buffer);
}

void STBText::shapeRunItems(const std::vector<uint32_t>& codepoints, const std::vector<unsigned int>& chainIndices, const std::vector<float>& boxes, const std::vector<unsigned char>& breaks, size_t offset, size_t length, bool rtl, std::vector<ShapedGlyph>& shaped){
    if (length == 0)
        return;

    //shaping must not cross a font or a script, a letter only joins inside its own
    struct Item {
        size_t offset;
        size_t length;
        unsigned int face;
        hb_script_t script;
    };

    hb_unicode_funcs_t* unicode = hb_unicode_funcs_get_default();

    //a mark, a joiner or a variation of the letter before
    auto isAttached = [unicode, &codepoints](size_t i){
        const uint32_t codepoint = codepoints[i];
        const hb_unicode_general_category_t category = hb_unicode_general_category(unicode, codepoint);
        const bool mark = category == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK || category == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
            category == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
        const bool joiner = codepoint == 0x200C || codepoint == 0x200D || (codepoint >= 0xFE00 && codepoint <= 0xFE0F) ||
            (codepoint >= 0x1F3FB && codepoint <= 0x1F3FF) || (codepoint >= 0xE0100 && codepoint <= 0xE01EF);
        return mark || joiner;
    };

    auto getFaceAt = [&](size_t i, unsigned int current){
        if (!boxes.empty() && codepoints[i] == RichText::IMAGE_CODEPOINT)
            return NO_FACE;
        const FontChain& chain = chains[chainIndices[i]];
        //the main font first again, but not in a joined emoji
        if (current != chain.faces[0] && codepoints[i] != ' ' && !isAttached(i) && (i == offset || codepoints[i - 1] != 0x200D))
            current = NO_FACE;
        return selectFace(codepoints[i], chain, current);
    };

    //a style edge stops optional ligatures, not joined scripts
    auto canBreak = [&](size_t i, hb_script_t before, hb_script_t after){
        auto optional = [](hb_script_t script){
            return script == HB_SCRIPT_LATIN || script == HB_SCRIPT_GREEK || script == HB_SCRIPT_CYRILLIC || script == HB_SCRIPT_COMMON ||
                script == HB_SCRIPT_ARMENIAN || script == HB_SCRIPT_GEORGIAN || script == HB_SCRIPT_HAN || script == HB_SCRIPT_HIRAGANA ||
                script == HB_SCRIPT_KATAKANA;
        };
        return !isAttached(i) && optional(before) && optional(after);
    };

    std::vector<Item> items;
    std::vector<size_t> cuts;
    size_t start = offset;
    unsigned int face = getFaceAt(offset, NO_FACE);
    hb_script_t script = HB_SCRIPT_COMMON;

    for (size_t i = offset; i < offset + length; i++){
        //another style starts with its own font
        const bool sameStyle = i == offset || chainIndices[i] == chainIndices[i - 1];
        unsigned int nextFace = getFaceAt(i, sameStyle ? face : NO_FACE);

        hb_script_t nextScript = script;
        hb_script_t charScript = hb_unicode_script(unicode, codepoints[i]);
        //punctuation, spaces and combining marks take the script around them
        if (charScript != HB_SCRIPT_COMMON && charScript != HB_SCRIPT_INHERITED && charScript != HB_SCRIPT_UNKNOWN){
            nextScript = charScript;
        }

        if (i > offset && i < breaks.size() && breaks[i] && canBreak(i, script, nextScript))
            cuts.push_back(i);
        if (nextFace == face && (nextScript == script || script == HB_SCRIPT_COMMON)){
            //a run that started on neutrals adopts the first real script it meets
            script = nextScript;
            continue;
        }

        items.push_back({start, i - start, face, script});

        start = i;
        face = nextFace;
        script = nextScript;
    }
    items.push_back({start, offset + length - start, face, script});

    //glyphs are emitted left to right, so an RTL run lays its pieces out backwards
    for (size_t i = 0; i < items.size(); i++){
        const Item& item = rtl ? items[items.size() - 1 - i] : items[i];
        if (item.face != NO_FACE){
            shapeRun(codepoints, item.offset, item.length, rtl, item.face, (uint32_t)item.script, cuts, shaped);
            continue;
        }
        for (size_t j = 0; j < item.length; j++){
            size_t cluster = rtl ? item.offset + item.length - 1 - j : item.offset + j;
            shaped.push_back({NO_FACE, rtl, false, 0, 0.0f, 0.0f, boxes[cluster], cluster});
        }
    }
}

void STBText::shape(const std::vector<uint32_t>& codepoints, const std::vector<unsigned int>& chainIndices, const std::vector<float>& boxes, const std::vector<unsigned char>& breaks, size_t offset, size_t length, std::vector<ShapedGlyph>& shaped){
    if (length == 0 || !fontLoaded)
        return;

    SBCodepointSequence sequence;
    sequence.stringEncoding = SBStringEncodingUTF32;
    sequence.stringBuffer = (void*)codepoints.data();
    sequence.stringLength = (SBUInteger)codepoints.size();

    SBAlgorithmRef algorithm = SBAlgorithmCreate(&sequence);
    if (!algorithm){
        shapeRunItems(codepoints, chainIndices, boxes, breaks, offset, length, false, shaped);
        return;
    }

    //base direction comes from the first strong character
    SBParagraphRef paragraph = SBAlgorithmCreateParagraph(algorithm, (SBUInteger)offset, (SBUInteger)length, SBLevelDefaultLTR);
    SBLineRef bidiLine = paragraph ? SBParagraphCreateLine(paragraph, (SBUInteger)offset, SBParagraphGetLength(paragraph)) : NULL;

    if (bidiLine){
        //runs come back in visual order, left to right
        SBUInteger runCount = SBLineGetRunCount(bidiLine);
        const SBRun* runs = SBLineGetRunsPtr(bidiLine);

        for (SBUInteger i = 0; i < runCount; i++){
            shapeRunItems(codepoints, chainIndices, boxes, breaks, (size_t)runs[i].offset, (size_t)runs[i].length, (runs[i].level & 1) != 0, shaped);
        }

        SBLineRelease(bidiLine);
    }else{
        shapeRunItems(codepoints, chainIndices, boxes, breaks, offset, length, false, shaped);
    }

    if (paragraph)
        SBParagraphRelease(paragraph);
    SBAlgorithmRelease(algorithm);
}

void STBText::resetAtlas(unsigned int width, unsigned int height){
    if (!atlasPixels.empty()){
        retiredAtlases.push_back(std::move(atlasPixels));
    }

    atlasWidth = width;
    atlasHeight = height;

    atlasPixels.assign((size_t)atlasWidth * (size_t)atlasHeight, 0);
    shelves.clear();

    int x, y;
    packRect(solidSize, solidSize, x, y);
    for (int row = 0; row < solidSize; row++){
        std::fill_n(&atlasPixels[(size_t)(y + row) * atlasWidth + x], solidSize, 255);
    }

    atlasVersion++;
}

bool STBText::packRect(int width, int height, int& outX, int& outY){
    outX = 0;
    outY = 0;

    if (width <= 0 || height <= 0){
        return true;
    }

    width += atlasPadding;
    height += atlasPadding;

    //shortest shelf that still fits, to not waste the taller ones
    Shelf* best = NULL;
    for (Shelf& shelf : shelves){
        if (shelf.h >= height && (shelf.x + width) <= (int)atlasWidth){
            if (!best || shelf.h < best->h)
                best = &shelf;
        }
    }

    if (best){
        outX = best->x;
        outY = best->y;
        best->x += width;

        return true;
    }

    int shelfY = 0;
    if (!shelves.empty()){
        shelfY = shelves.back().y + shelves.back().h;
    }

    if (width > (int)atlasWidth || (shelfY + height) > (int)atlasHeight){
        return false;
    }

    shelves.push_back({width, shelfY, height});

    outY = shelfY;

    return true;
}

bool STBText::growAtlas(){
    if (atlasWidth * 2 > atlasLimit || atlasHeight * 2 > atlasLimit){
        return false;
    }

    //glyphs stay in their place, the shelves go on into the new half
    std::vector<unsigned char> pixels((size_t)atlasWidth * 2 * atlasHeight * 2, 0);
    for (unsigned int row = 0; row < atlasHeight; row++){
        std::copy_n(&atlasPixels[(size_t)row * atlasWidth], atlasWidth, &pixels[(size_t)row * atlasWidth * 2]);
    }
    retiredAtlases.push_back(std::move(atlasPixels));
    atlasPixels = std::move(pixels);

    atlasWidth *= 2;
    atlasHeight *= 2;

    for (auto& [key, glyph] : glyphMap){
        glyph.s0 /= 2.0f;
        glyph.t0 /= 2.0f;
        glyph.s1 /= 2.0f;
        glyph.t1 /= 2.0f;
    }

    atlasVersion++;

    return true;
}

STBText::GlyphBitmap STBText::drawGlyph(const FontFace& face, uint32_t glyphIndex) const{
    const stbtt_fontinfo* info = &files[face.file]->info;

    GlyphBitmap bitmap;

    //one that fits no atlas is not worth the memory
    int x0, y0, x1, y1;
    stbtt_GetGlyphBitmapBox(info, glyphIndex, face.scale, face.scale, &x0, &y0, &x1, &y1);
    if ((unsigned int)(x1 - x0) > atlasLimit || (unsigned int)(y1 - y0) > atlasLimit)
        return bitmap;

    if (face.grow > 0.0f){
        //distance to the edge in pixels, 128 on it
        const int padding = (int)std::ceil(face.grow) + 1;
        const float distanceScale = 127.0f / padding;

        unsigned char* field = stbtt_GetGlyphSDF(info, face.scale, (int)glyphIndex, padding, 128, distanceScale, &bitmap.width, &bitmap.height, &bitmap.xoff, &bitmap.yoff);
        if (!field)
            return GlyphBitmap();

        bitmap.pixels.resize((size_t)bitmap.width * bitmap.height);
        for (size_t i = 0; i < bitmap.pixels.size(); i++){
            float coverage = (field[i] - 128) / distanceScale + face.grow + 0.5f;
            bitmap.pixels[i] = (unsigned char)(std::clamp(coverage, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
        stbtt_FreeSDF(field, NULL);
    }else{
        bitmap.xoff = x0;
        bitmap.yoff = y0;
        bitmap.width = x1 - x0;
        bitmap.height = y1 - y0;
        if (bitmap.width <= 0 || bitmap.height <= 0)
            return GlyphBitmap();

        bitmap.pixels.resize((size_t)bitmap.width * bitmap.height);
        stbtt_MakeGlyphBitmap(info, bitmap.pixels.data(), bitmap.width, bitmap.height, bitmap.width, face.scale, face.scale, glyphIndex);
    }

    if (!face.slanted)
        return bitmap;

    //each row moves by its distance to the baseline
    GlyphBitmap slanted;
    const int left = (int)std::floor(-(bitmap.yoff + bitmap.height) * italicSlant);
    const int right = (int)std::ceil(-bitmap.yoff * italicSlant);
    slanted.width = bitmap.width + right - left + 1;
    slanted.height = bitmap.height;
    slanted.xoff = bitmap.xoff + left;
    slanted.yoff = bitmap.yoff;
    slanted.pixels.resize((size_t)slanted.width * slanted.height);

    for (int y = 0; y < bitmap.height; y++){
        const float shift = -(bitmap.yoff + y + 0.5f) * italicSlant - left;
        const unsigned char* row = &bitmap.pixels[(size_t)y * bitmap.width];
        auto sample = [&](int x){ return (x >= 0 && x < bitmap.width) ? (float)row[x] : 0.0f; };

        for (int x = 0; x < slanted.width; x++){
            const float source = x - shift;
            const int x0 = (int)std::floor(source);
            const float blend = source - x0;
            slanted.pixels[(size_t)y * slanted.width + x] = (unsigned char)(sample(x0) * (1.0f - blend) + sample(x0 + 1) * blend + 0.5f);
        }
    }

    return slanted;
}

const STBText::FontGlyph* STBText::getGlyph(unsigned int face, uint32_t glyphIndex){
    if (!fontLoaded || face >= faces.size())
        return NULL;

    uint64_t key = glyphKey(face, glyphIndex);

    auto it = glyphMap.find(key);
    if (it != glyphMap.end()){
        return &it->second;
    }

    GlyphBitmap bitmap = drawGlyph(faces[face], glyphIndex);

    int x = 0;
    int y = 0;
    while (!packRect(bitmap.width, bitmap.height, x, y)){
        if (!growAtlas()){
            //it only takes its space, and is not tried again
            Log::error("Failed to pack glyph in font atlas");
            bitmap = GlyphBitmap();
            break;
        }
    }

    for (int row = 0; row < bitmap.height; row++){
        std::copy_n(&bitmap.pixels[(size_t)row * bitmap.width], bitmap.width, &atlasPixels[(size_t)(y + row) * atlasWidth + x]);
    }

    int advance, leftSideBearing;
    stbtt_GetGlyphHMetrics(&files[faces[face].file]->info, glyphIndex, &advance, &leftSideBearing);

    FontGlyph& glyph = glyphMap[key];

    glyph.xoff = bitmap.xoff;
    glyph.yoff = bitmap.yoff;
    glyph.xoff2 = bitmap.xoff + bitmap.width;
    glyph.yoff2 = bitmap.yoff + bitmap.height;

    glyph.s0 = (float)x / atlasWidth;
    glyph.t0 = (float)y / atlasHeight;
    glyph.s1 = (float)(x + bitmap.width) / atlasWidth;
    glyph.t1 = (float)(y + bitmap.height) / atlasHeight;

    glyph.xadvance = advance * faces[face].scale;

    atlasVersion++;

    return &glyph;
}

const STBText::FontGlyph* STBText::getGlyphForCodepoint(uint32_t codepoint){
    if (!fontLoaded)
        return NULL;

    auto it = codepointMap.find(codepoint);
    if (it == codepointMap.end()){
        unsigned int face = selectFace(codepoint, chains[0], NO_FACE);
        //not covered by any face resolves to glyph 0, the primary .notdef box
        uint32_t glyphIndex = (uint32_t)stbtt_FindGlyphIndex(&files[faces[face].file]->info, (int)codepoint);

        it = codepointMap.emplace(codepoint, glyphKey(face, glyphIndex)).first;
    }

    return getGlyph((unsigned int)(it->second >> 32), (uint32_t)(it->second & 0xFFFFFFFF));
}

Vector2 STBText::getSolidTexcoord() const{
    if (atlasWidth == 0)
        return Vector2(0.0f, 0.0f);

    return Vector2(solidSize / 2.0f / atlasWidth, solidSize / 2.0f / atlasHeight);
}

float STBText::getAscent(){
    return getMetrics(0).ascent;
}

float STBText::getDescent(){
    return getMetrics(0).descent;
}

float STBText::getLineGap(){
    return getMetrics(0).lineGap;
}

int STBText::getLineHeight(){
    return getMetrics(0).lineHeight;
}

float STBText::getCharWidth(uint32_t codepoint){
    const FontGlyph* glyph = getGlyphForCodepoint(codepoint);
    if (!glyph)
        return 0;

    return glyph->xadvance;
}

unsigned long STBText::getAtlasVersion() const{
    return atlasVersion;
}

TextureData* STBText::load(const std::string& fontpath, const std::vector<std::string>& fallbackPaths, unsigned int fontSize, const StyleFonts& styleFonts){

    fontLoaded = false;
    files.clear();
    filePaths.clear();
    baseFiles.clear();
    faces.clear();
    chains.clear();
    chainIds.clear();
    this->styleFonts = styleFonts;

    if (!fontpath.empty()){
        int file = getFile(fontpath);
        if (file < 0)
            return NULL;
        baseFiles.push_back(file);
    }

    for (const std::string& fallbackPath : fallbackPaths){
        //a missing fallback is not fatal, the rest of the chain still covers the text
        int file = getFile(fallbackPath);
        if (file >= 0)
            baseFiles.push_back(file);
    }

    //the built-in fonts close the chain, a font made for one script still renders
    //what it does not carry
    addBuiltInFiles();

    if (baseFiles.empty()){
        return NULL;
    }

    getChain("", (float)fontSize, false, false);

    glyphMap.clear();
    codepointMap.clear();

    resetAtlas(512, 512);

    fontLoaded = true;

    return getTextureData();
}

TextureData* STBText::getTextureData(){
    if (fontLoaded && textureVersion != atlasVersion){
        if (textureData){
            delete textureData;
        }
        textureData = new TextureData(atlasWidth, atlasHeight, atlasWidth * atlasHeight * sizeof(unsigned char), ColorFormat::RED, 1, (void*)atlasPixels.data());
        textureVersion = atlasVersion;
    }

    return textureData;
}

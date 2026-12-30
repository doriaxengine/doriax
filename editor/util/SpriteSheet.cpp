// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "util/SpriteSheet.h"

#include "Stream.h"
#include "util/FileHash.h"
#include "util/FileUtils.h"
#include "util/TextEncoding.h"
#include "util/Util.h"

#include "stb_image.h"
#include "stb_image_write.h"

#define STBRP_STATIC
#define STB_RECT_PACK_IMPLEMENTATION
#include "stb_rect_pack.h"

#include <algorithm>
#include <set>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iterator>
#include <unordered_set>

namespace fs = std::filesystem;

namespace doriax::editor {

namespace {

// bump when the packing changes, to redo imports
constexpr int IMPORTER_VERSION = 2;

constexpr const char* SHEET_EXTENSION = ".sheet";
constexpr const char* IMAGE_EXTENSION = ".png";

struct Source {
    fs::path file;
    std::string image;
    std::string name;
};

// an image cut to its visible pixels, RGBA
struct Picture {
    int width = 0;
    int height = 0;
    int trimX = 0;
    int trimY = 0;
    int trimWidth = 0;
    int trimHeight = 0;
    std::vector<unsigned char> pixels;
    // its cell in the sheet
    int x = 0;
    int y = 0;
};

std::string lowerExtension(const fs::path& path) {
    std::string extension = FileUtils::pathToUtf8(path.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension;
}

fs::path getTablePath(const fs::path& imagePath) {
    fs::path tablePath = imagePath;
    tablePath += ".yaml";
    return tablePath;
}

// a name is packed once
std::vector<Source> resolveSources(const SpriteSheet& sheet, const fs::path& assetsRoot, std::vector<std::string>* warnings) {
    std::vector<Source> sources;
    std::unordered_set<std::string> names;

    for (const SpriteSheet::Entry& entry : sheet.resolve(assetsRoot, warnings)) {
        Source source;
        source.file = assetsRoot / FileUtils::pathFromUtf8(entry.path);
        source.image = entry.path;
        source.name = entry.name.empty() ? SpriteSheet::getDefaultName(entry.path) : entry.name;
        if (!names.insert(source.name).second) {
            if (warnings) {
                warnings->push_back("Frame \"" + source.name + "\" is in the sheet more than once, only the first is packed");
            }
            continue;
        }
        sources.push_back(std::move(source));
    }
    return sources;
}

std::string makeSourceId(const SpriteSheet& sheet, const std::vector<Source>& sources) {
    std::string text = "v" + std::to_string(IMPORTER_VERSION) + "\n" + YAML::Dump(Stream::encodeSpriteSheet(sheet));
    for (const Source& source : sources) {
        text += "\n" + source.image + ":" + source.name + ":" + hashFile(source.file);
    }
    return hashText(text);
}

bool loadPicture(const fs::path& file, bool trim, Picture& picture) {
    // read here, stbi_load would not take every path on Windows
    std::ifstream stream(file, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    int channels = 0;
    unsigned char* loaded = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), static_cast<int>(bytes.size()),
                                                  &picture.width, &picture.height, &channels, 4);
    if (!loaded) {
        return false;
    }

    int minX = 0;
    int minY = 0;
    int maxX = picture.width - 1;
    int maxY = picture.height - 1;
    if (trim) {
        minX = picture.width;
        minY = picture.height;
        maxX = -1;
        maxY = -1;
        for (int y = 0; y < picture.height; y++) {
            for (int x = 0; x < picture.width; x++) {
                if (loaded[(static_cast<size_t>(y) * picture.width + x) * 4 + 3] != 0) {
                    minX = std::min(minX, x);
                    maxX = std::max(maxX, x);
                    minY = std::min(minY, y);
                    maxY = std::max(maxY, y);
                }
            }
        }
        // nothing visible keeps one pixel
        if (maxX < 0) {
            minX = minY = maxX = maxY = 0;
        }
    }

    picture.trimX = minX;
    picture.trimY = minY;
    picture.trimWidth = maxX - minX + 1;
    picture.trimHeight = maxY - minY + 1;
    picture.pixels.resize(static_cast<size_t>(picture.trimWidth) * picture.trimHeight * 4);
    for (int y = 0; y < picture.trimHeight; y++) {
        std::memcpy(&picture.pixels[static_cast<size_t>(y) * picture.trimWidth * 4],
                    &loaded[(static_cast<size_t>(minY + y) * picture.width + minX) * 4],
                    static_cast<size_t>(picture.trimWidth) * 4);
    }

    stbi_image_free(loaded);
    return true;
}

// one at a time: stb sorts equal sizes in any order
bool packPictures(std::vector<Picture>& pictures, const std::vector<size_t>& order, int border, int origin, int width, int height) {
    stbrp_context context;
    std::vector<stbrp_node> nodes(static_cast<size_t>(width));
    stbrp_init_target(&context, width, height, nodes.data(), static_cast<int>(nodes.size()));

    for (size_t index : order) {
        Picture& picture = pictures[index];
        stbrp_rect rect;
        rect.id = 0;
        rect.w = picture.trimWidth + border;
        rect.h = picture.trimHeight + border;
        if (!stbrp_pack_rects(&context, &rect, 1)) {
            return false;
        }
        picture.x = rect.x + origin;
        picture.y = rect.y + origin;
    }
    return true;
}

// grows a power of two image until all fit, false past maxSize
bool findLayout(std::vector<Picture>& pictures, const SpriteSheet& sheet, int& width, int& height) {
    const int extrude = static_cast<int>(sheet.extrude);
    const int padding = static_cast<int>(sheet.padding);
    // a cell: the picture, its border and padding
    const int border = extrude * 2 + padding;
    // a pixel rect in the first two pixels would read as UVs
    const int origin = std::max(0, 2 - extrude);
    const int maxSize = static_cast<int>(sheet.maxSize);

    // an empty sheet is one clear pixel
    width = 1;
    height = 1;
    if (pictures.empty()) {
        return true;
    }

    std::vector<size_t> order(pictures.size());
    int minWidth = 1;
    int minHeight = 1;
    for (size_t i = 0; i < pictures.size(); i++) {
        order[i] = i;
        minWidth = std::max(minWidth, origin + pictures[i].trimWidth + extrude * 2);
        minHeight = std::max(minHeight, origin + pictures[i].trimHeight + extrude * 2);
    }
    // ties keep the order of the sources
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (pictures[a].trimHeight != pictures[b].trimHeight) {
            return pictures[a].trimHeight > pictures[b].trimHeight;
        }
        return pictures[a].trimWidth > pictures[b].trimWidth;
    });

    while (true) {
        // the padding after the last cell of a row takes no pixels
        if (width >= minWidth && height >= minHeight &&
                packPictures(pictures, order, border, origin, width - origin + padding, height - origin + padding)) {
            break;
        }
        if (width >= maxSize && height >= maxSize) {
            return false;
        }
        int& side = (width <= height && width < maxSize) || height >= maxSize ? width : height;
        side = std::min(side * 2, maxSize);
    }

    if (!sheet.powerOfTwo) {
        width = 1;
        height = 1;
        for (const Picture& picture : pictures) {
            width = std::max(width, picture.x + picture.trimWidth + extrude * 2);
            height = std::max(height, picture.y + picture.trimHeight + extrude * 2);
        }
    }
    return true;
}

// the border repeats the edge, which filtering blends in
void drawPicture(const Picture& picture, int extrude, std::vector<unsigned char>& pixels, int width) {
    for (int y = -extrude; y < picture.trimHeight + extrude; y++) {
        const int sourceY = std::clamp(y, 0, picture.trimHeight - 1);
        for (int x = -extrude; x < picture.trimWidth + extrude; x++) {
            const int sourceX = std::clamp(x, 0, picture.trimWidth - 1);
            const size_t target = (static_cast<size_t>(picture.y + extrude + y) * width + picture.x + extrude + x) * 4;
            std::memcpy(&pixels[target], &picture.pixels[(static_cast<size_t>(sourceY) * picture.trimWidth + sourceX) * 4], 4);
        }
    }
}

// where an image goes in a frame larger than it
int anchorOffset(int space, bool start, bool end) {
    return start ? 0 : (end ? space : space / 2);
}

SheetFrame makeFrame(const Source& source, const Picture& picture, const SpriteSheet& sheet, int frameWidth, int frameHeight) {
    const PivotPreset anchor = sheet.anchor;
    const bool left = anchor == PivotPreset::LEFT_CENTER || anchor == PivotPreset::TOP_LEFT || anchor == PivotPreset::BOTTOM_LEFT;
    const bool right = anchor == PivotPreset::RIGHT_CENTER || anchor == PivotPreset::TOP_RIGHT || anchor == PivotPreset::BOTTOM_RIGHT;
    const bool top = anchor == PivotPreset::TOP_CENTER || anchor == PivotPreset::TOP_LEFT || anchor == PivotPreset::TOP_RIGHT;
    const bool bottom = anchor == PivotPreset::BOTTOM_CENTER || anchor == PivotPreset::BOTTOM_LEFT || anchor == PivotPreset::BOTTOM_RIGHT;

    const int imageX = anchorOffset(frameWidth - picture.width, left, right);
    const int imageY = anchorOffset(frameHeight - picture.height, top, bottom);

    SheetFrame frame;
    frame.name = source.name;
    frame.image = source.image;
    frame.width = static_cast<unsigned int>(frameWidth);
    frame.height = static_cast<unsigned int>(frameHeight);
    frame.rect = Rect(picture.x + static_cast<int>(sheet.extrude), picture.y + static_cast<int>(sheet.extrude),
                      picture.trimWidth, picture.trimHeight);
    frame.region = Rect(static_cast<float>(imageX + picture.trimX) / frameWidth,
                        static_cast<float>(imageY + picture.trimY) / frameHeight,
                        static_cast<float>(picture.trimWidth) / frameWidth,
                        static_cast<float>(picture.trimHeight) / frameHeight);
    return frame;
}

void appendPng(void* context, void* data, int size) {
    static_cast<std::string*>(context)->append(static_cast<const char*>(data), static_cast<size_t>(size));
}

bool writePng(const fs::path& path, const std::vector<unsigned char>& pixels, int width, int height) {
    std::string png;
    if (!stbi_write_png_to_func(appendPng, &png, width, height, 4, pixels.data(), width * 4)) {
        return false;
    }
    return FileUtils::writeFileReplacing(path, png);
}

}

bool SpriteSheet::isSheetFile(const fs::path& path) {
    return lowerExtension(path) == SHEET_EXTENSION;
}

std::string SpriteSheet::getImagePath(const std::string& sheetPath) {
    return sheetPath + IMAGE_EXTENSION;
}

std::string SpriteSheet::getSheetPath(const std::string& imagePath) {
    const fs::path path = FileUtils::pathFromUtf8(imagePath);
    if (lowerExtension(path) != IMAGE_EXTENSION || !isSheetFile(path.stem())) {
        return "";
    }
    return imagePath.substr(0, imagePath.size() - std::strlen(IMAGE_EXTENSION));
}

// what stb_image reads as 8 bits per channel
bool SpriteSheet::isSourceImage(const fs::path& path) {
    static const std::unordered_set<std::string> extensions = {
        ".png", ".jpg", ".jpeg", ".bmp", ".tga", ".gif", ".psd"
    };
    return extensions.count(lowerExtension(path)) > 0;
}

bool SpriteSheet::getImageSize(const fs::path& path, int& width, int& height) {
    // read here, stbi_info would not take every path on Windows
    std::ifstream stream(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    int channels = 0;
    return stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), static_cast<int>(bytes.size()), &width, &height, &channels) != 0;
}

std::string SpriteSheet::getDefaultName(const std::string& path) {
    return FileUtils::pathToUtf8(FileUtils::pathFromUtf8(path).stem());
}

std::vector<std::string> SpriteSheet::findAll(const fs::path& assetsRoot) {
    std::vector<std::string> sheets;

    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(assetsRoot, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        // hidden and build directories hold no assets
        const std::string name = FileUtils::pathToUtf8(it->path().filename());
        if (it->is_directory(ec) && (name.empty() || name[0] == '.' || name == "build")) {
            it.disable_recursion_pending();
            continue;
        }
        if (isSheetFile(it->path()) && it->is_regular_file(ec)) {
            sheets.push_back(FileUtils::pathToGenericUtf8(it->path().lexically_relative(assetsRoot)));
        }
    }
    return sheets;
}

SpriteSheet SpriteSheet::load(const fs::path& path) {
    SpriteSheet sheet = Stream::decodeSpriteSheet(TextEncoding::loadYamlFile(path));
    // a hand-edited path reads as the editor writes it
    for (Entry& entry : sheet.entries) {
        fs::path normal = FileUtils::pathFromUtf8(entry.path).lexically_normal();
        if (normal.filename().empty() && normal.has_parent_path()) {
            normal = normal.parent_path();
        }
        entry.path = FileUtils::pathToGenericUtf8(normal);
    }
    return sheet;
}

bool SpriteSheet::save(const fs::path& path) const {
    return FileUtils::writeFileReplacing(path, YAML::Dump(Stream::encodeSpriteSheet(*this)) + "\n");
}

std::vector<SpriteSheet::Entry> SpriteSheet::resolve(const fs::path& assetsRoot, std::vector<std::string>* warnings) const {
    std::vector<Entry> images;

    for (const Entry& entry : entries) {
        const fs::path relative = FileUtils::pathFromUtf8(entry.path).lexically_normal();
        if (!Util::isSafeRelativePath(relative)) {
            if (warnings) {
                warnings->push_back(entry.path + " is outside the assets, it is left out of the sheet");
            }
            continue;
        }
        if (!entry.folder) {
            images.push_back(entry);
            continue;
        }

        std::vector<std::string> files;
        std::error_code ec;
        for (fs::directory_iterator it(assetsRoot / relative, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec) && isSourceImage(it->path())) {
                files.push_back(FileUtils::pathToGenericUtf8((relative / it->path().filename()).lexically_normal()));
            }
        }
        std::sort(files.begin(), files.end(), naturalLess);
        for (const std::string& file : files) {
            images.push_back({file, "", false});
        }
    }
    return images;
}

bool SpriteSheet::hasImage(const std::string& path) const {
    return std::any_of(entries.begin(), entries.end(), [&](const Entry& entry) {
        return !entry.folder && entry.path == path;
    });
}

const SheetFrame* PackedSheet::findFrame(const std::string& name) const {
    for (const SheetFrame& frame : frames) {
        if (frame.name == name) {
            return &frame;
        }
    }
    return nullptr;
}

std::vector<SpriteFrameData> PackedSheet::getSpriteFrames(const std::vector<SpriteFrameData>& before) const {
    std::vector<SpriteFrameData> spriteFrames;
    std::set<std::string> names;
    for (const SpriteFrameData& old : before) {
        const SheetFrame* frame = findFrame(old.name);
        spriteFrames.push_back(frame ? SpriteFrameData{frame->name, frame->rect, frame->region} : SpriteFrameData{old.name, Rect(0, 0, 0, 0), Rect()});
        names.insert(old.name);
    }
    for (const SheetFrame& frame : frames) {
        if (!names.count(frame.name)) {
            spriteFrames.push_back({frame.name, frame.rect, frame.region});
        }
    }
    return spriteFrames;
}

bool PackedSheet::hasSameFrames(const PackedSheet& other) const {
    if (width != other.width || height != other.height || frames.size() != other.frames.size()) {
        return false;
    }
    for (const SheetFrame& frame : frames) {
        const SheetFrame* same = other.findFrame(frame.name);
        if (!same || same->rect != frame.rect || same->region != frame.region || same->width != frame.width || same->height != frame.height) {
            return false;
        }
    }
    return true;
}

std::map<std::string, std::string> PackedSheet::getRenamedFrames(const SpriteSheet& from, const SpriteSheet& to) const {
    const auto nameOf = [](const SpriteSheet::Entry& entry) {
        return entry.name.empty() ? SpriteSheet::getDefaultName(entry.path) : entry.name;
    };
    std::map<std::string, std::string> renamed;
    for (const SpriteSheet::Entry& before : from.entries) {
        for (const SpriteSheet::Entry& after : to.entries) {
            if (before.folder || after.folder || before.path != after.path || nameOf(before) == nameOf(after)) {
                continue;
            }
            const SheetFrame* frame = findFrame(nameOf(before));
            if (!frame || frame->image == before.path) {
                renamed[nameOf(before)] = nameOf(after);
            }
        }
    }
    return renamed;
}

std::vector<fs::path> SpriteSheetImporter::getFiles(const fs::path& imagePath) {
    return {imagePath, getTablePath(imagePath)};
}

bool SpriteSheetImporter::readPacked(const fs::path& imagePath, PackedSheet& packed) {
    std::error_code ec;
    if (!fs::is_regular_file(imagePath, ec) || !fs::is_regular_file(getTablePath(imagePath), ec)) {
        return false;
    }
    try {
        packed = Stream::decodePackedSheet(TextEncoding::loadYamlFile(getTablePath(imagePath)));
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

std::string SpriteSheetImporter::getSourceId(const fs::path& sheetPath, const fs::path& assetsRoot, bool powerOfTwo) {
    try {
        SpriteSheet sheet = SpriteSheet::load(sheetPath);
        sheet.powerOfTwo |= powerOfTwo;
        return makeSourceId(sheet, resolveSources(sheet, assetsRoot, nullptr));
    } catch (const std::exception&) {
        return "";
    }
}

SpriteSheetImporter::Result SpriteSheetImporter::import(const fs::path& sheetPath, const fs::path& imagePath,
                                                        const fs::path& assetsRoot, bool force, bool powerOfTwo) {
    Result result;

    SpriteSheet sheet;
    try {
        sheet = SpriteSheet::load(sheetPath);
    } catch (const std::exception& e) {
        result.error = e.what();
        return result;
    }
    sheet.powerOfTwo |= powerOfTwo;

    const std::vector<Source> sources = resolveSources(sheet, assetsRoot, &result.warnings);
    const std::string sourceId = makeSourceId(sheet, sources);
    if (!force && readPacked(imagePath, result.packed) && result.packed.sourceId == sourceId) {
        result.success = true;
        return result;
    }
    result.packed = PackedSheet();
    result.packed.sourceId = sourceId;

    std::vector<Source> loaded;
    std::vector<Picture> pictures;
    int frameWidth = 1;
    int frameHeight = 1;
    for (const Source& source : sources) {
        Picture picture;
        if (!loadPicture(source.file, sheet.trim, picture)) {
            result.warnings.push_back("Cannot read " + source.image + ", it is left out of the sheet");
            continue;
        }
        frameWidth = std::max(frameWidth, picture.width);
        frameHeight = std::max(frameHeight, picture.height);
        loaded.push_back(source);
        pictures.push_back(std::move(picture));
    }

    int width = 1;
    int height = 1;
    if (!findLayout(pictures, sheet, width, height)) {
        result.error = "The images do not fit in " + std::to_string(sheet.maxSize) + " x " + std::to_string(sheet.maxSize) +
            " pixels. Raise the max size or split the sheet.";
        return result;
    }

    result.packed.width = static_cast<unsigned int>(width);
    result.packed.height = static_cast<unsigned int>(height);

    std::vector<unsigned char> pixels(static_cast<size_t>(width) * height * 4, 0);
    for (size_t i = 0; i < pictures.size(); i++) {
        const Picture& picture = pictures[i];
        drawPicture(picture, static_cast<int>(sheet.extrude), pixels, width);
        result.packed.frames.push_back(makeFrame(loaded[i], picture, sheet,
            sheet.sameFrameSize ? frameWidth : picture.width, sheet.sameFrameSize ? frameHeight : picture.height));
    }

    std::error_code ec;
    fs::create_directories(imagePath.parent_path(), ec);
    if (!writePng(imagePath, pixels, width, height) ||
            !FileUtils::writeFileReplacing(getTablePath(imagePath), YAML::Dump(Stream::encodePackedSheet(result.packed)) + "\n")) {
        result.error = "Cannot write " + FileUtils::pathToUtf8(imagePath);
        return result;
    }

    result.success = true;
    result.written = true;
    return result;
}

std::string getCommonName(const std::vector<std::string>& names) {
    if (names.empty()) {
        return "";
    }
    std::string common = names[0];
    for (const std::string& name : names) {
        size_t length = 0;
        while (length < common.size() && length < name.size() && common[length] == name[length]) {
            length++;
        }
        common.resize(length);
    }
    // without the frame number and its separator
    while (!common.empty() && (std::isdigit(static_cast<unsigned char>(common.back())) || std::ispunct(static_cast<unsigned char>(common.back())))) {
        common.pop_back();
    }
    return common;
}

bool naturalLess(const std::string& a, const std::string& b) {
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() && j < b.size()) {
        const bool digitA = std::isdigit(static_cast<unsigned char>(a[i])) != 0;
        const bool digitB = std::isdigit(static_cast<unsigned char>(b[j])) != 0;
        if (digitA && digitB) {
            size_t endA = i;
            size_t endB = j;
            while (endA < a.size() && std::isdigit(static_cast<unsigned char>(a[endA]))) endA++;
            while (endB < b.size() && std::isdigit(static_cast<unsigned char>(b[endB]))) endB++;
            // without leading zeros, the longer number is larger
            while (i < endA - 1 && a[i] == '0') i++;
            while (j < endB - 1 && b[j] == '0') j++;
            if (endA - i != endB - j) {
                return endA - i < endB - j;
            }
            const int order = a.compare(i, endA - i, b, j, endB - j);
            if (order != 0) {
                return order < 0;
            }
            i = endA;
            j = endB;
            continue;
        }
        const int charA = std::tolower(static_cast<unsigned char>(a[i]));
        const int charB = std::tolower(static_cast<unsigned char>(b[j]));
        if (charA != charB) {
            return charA < charB;
        }
        i++;
        j++;
    }
    // a fixed order for names that differ only in case or zeros
    if (a.size() - i != b.size() - j) {
        return a.size() - i < b.size() - j;
    }
    return a < b;
}

}

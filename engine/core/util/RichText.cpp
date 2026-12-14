// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "RichText.h"

#include <algorithm>
#include <locale>
#include <map>
#include <sstream>

#include "Color.h"
#include "Log.h"
#include "StringUtils.h"
#include "TextStyles.h"

using namespace doriax;

//more is a typing mistake
static const float maxColumns = 100.0f;
static const size_t maxNestedTables = 4;

namespace {

    struct ColorName{
        const char* name;
        uint32_t rgb;
    };

    const ColorName colorNames[] = {
        {"aqua", 0x00FFFF}, {"beige", 0xF5F5DC}, {"black", 0x000000}, {"blue", 0x0000FF},
        {"brown", 0xA52A2A}, {"coral", 0xFF7F50}, {"crimson", 0xDC143C}, {"cyan", 0x00FFFF},
        {"darkblue", 0x00008B}, {"darkgray", 0xA9A9A9}, {"darkgreen", 0x006400}, {"darkorange", 0xFF8C00},
        {"darkred", 0x8B0000}, {"deeppink", 0xFF1493}, {"deepskyblue", 0x00BFFF}, {"dimgray", 0x696969},
        {"dodgerblue", 0x1E90FF}, {"firebrick", 0xB22222}, {"forestgreen", 0x228B22}, {"fuchsia", 0xFF00FF},
        {"gold", 0xFFD700}, {"goldenrod", 0xDAA520}, {"gray", 0x808080}, {"green", 0x008000},
        {"hotpink", 0xFF69B4}, {"indigo", 0x4B0082}, {"ivory", 0xFFFFF0}, {"khaki", 0xF0E68C},
        {"lavender", 0xE6E6FA}, {"lightblue", 0xADD8E6}, {"lightgray", 0xD3D3D3}, {"lightgreen", 0x90EE90},
        {"lime", 0x00FF00}, {"limegreen", 0x32CD32}, {"magenta", 0xFF00FF}, {"maroon", 0x800000},
        {"navy", 0x000080}, {"olive", 0x808000}, {"orange", 0xFFA500}, {"orangered", 0xFF4500},
        {"orchid", 0xDA70D6}, {"pink", 0xFFC0CB}, {"plum", 0xDDA0DD}, {"purple", 0x800080},
        {"red", 0xFF0000}, {"royalblue", 0x4169E1}, {"salmon", 0xFA8072}, {"silver", 0xC0C0C0},
        {"skyblue", 0x87CEEB}, {"slategray", 0x708090}, {"springgreen", 0x00FF7F}, {"steelblue", 0x4682B4},
        {"tan", 0xD2B48C}, {"teal", 0x008080}, {"tomato", 0xFF6347}, {"turquoise", 0x40E0D0},
        {"violet", 0xEE82EE}, {"wheat", 0xF5DEB3}, {"white", 0xFFFFFF}, {"yellow", 0xFFFF00}
    };

    //[name=value key=value]
    struct Tag{
        std::string name;
        std::string value;
        std::map<std::string, std::string> options;
    };

    //what applies to whole paragraphs
    struct ParagraphState{
        TextAlign align = TextAlign::LEFT;
        int indent = 0;
        int list = -1;

        bool operator==(const ParagraphState& state) const {
            return align == state.align && indent == state.indent && list == state.list;
        }
    };

    struct List{
        //one of 1, a, A, i, I, or zero for bullets
        char type;
        std::string bullet;
        int count;
    };

    //an open tag, with what returns when it closes
    struct Level{
        std::string name;
        uint16_t style;
        ParagraphState state;
        //of a link that is its own text
        size_t start;
        bool noValue;
    };

    //paragraphs of the text, or of a cell
    struct Flow{
        std::vector<TextBlock> blocks;
        ParagraphState state;
        bool newLine = true;
        //the line break beside a block tag
        bool skipBreak = false;
        //a [br] stays in its list item
        bool sameItem = false;
    };

    std::string unquote(const std::string& text){
        if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
            return text.substr(1, text.size() - 2);

        return text;
    }

    const float maxNumber = 1000000.0f;
    //glyphs bigger than this don't fit the atlas
    const float maxFontSize = 512.0f;
    //a longer tag is text
    const size_t maxTagSize = 4096;

    //all of the text or nothing: 2stars is no number
    bool parseNumber(const std::string& text, float& number){
        std::istringstream stream(text);
        stream.imbue(std::locale::classic());

        //no layout needs more, and it stays an exact int
        float value = 0.0f;
        if (!(stream >> value) || stream.peek() != std::istringstream::traits_type::eof() || std::abs(value) > maxNumber)
            return false;
        number = value;
        return true;
    }

    bool parseSize(const std::string& text, float whole, float& size){
        const bool percent = !text.empty() && text.back() == '%';
        if (!parseNumber(percent ? text.substr(0, text.size() - 1) : text, size) || size < 0.0f)
            return false;

        if (percent)
            size = size * whole / 100.0f;

        return true;
    }

    std::vector<float> parseNumbers(const std::string& text){
        std::vector<float> numbers;
        for (const std::string& part : StringUtils::split(text, ',')){
            float number = 0.0f;
            if (!parseNumber(part, number))
                return {};
            numbers.push_back(number);
        }

        return numbers;
    }

    //a number option, false when it is not one
    bool getOption(const Tag& tag, const std::string& key, float& number){
        auto option = tag.options.find(key);

        return option == tag.options.end() || parseNumber(option->second, number);
    }

    bool getOption(const Tag& tag, const std::string& key, Vector4& color){
        auto option = tag.options.find(key);

        return option == tag.options.end() || RichText::parseColor(option->second, color);
    }

    //past the quotes of a value, npos when no tag starts here
    size_t findTagEnd(const std::string& text, size_t pos){
        const size_t last = std::min(text.size(), pos + maxTagSize);
        bool quoted = false;
        for (size_t i = pos; i < last; i++){
            if (text[i] == '"' && (quoted || text[i - 1] == '=')){
                quoted = !quoted;
            }else if (text[i] == ']' && !quoted){
                return i;
            }else if (text[i] == '[' && !quoted){
                return std::string::npos;
            }
        }

        //a quote left open
        const size_t close = text.find(']', pos);
        return (close < last) ? close : std::string::npos;
    }

    Tag readTag(const std::string& content){
        std::vector<std::string> parts(1);
        bool quoted = false;
        for (char c : content){
            if (c == '"')
                quoted = !quoted;
            if (c == ' ' && !quoted){
                parts.push_back("");
            }else{
                parts.back() += c;
            }
        }

        Tag tag;
        size_t equal = content.find('=');
        tag.name = parts[0].substr(0, parts[0].find('='));
        if (parts[0].size() > tag.name.size())
            tag.value = unquote(parts[0].substr(tag.name.size() + 1));

        //free text does not need quotes
        if (tag.name.size() == equal && (tag.name == "url" || tag.name == "hint")){
            const std::string option = " underline=";
            const size_t underline = (tag.name == "url") ? content.rfind(option) : std::string::npos;
            if (underline != std::string::npos)
                tag.options["underline"] = unquote(content.substr(underline + option.size()));
            tag.value = unquote(content.substr(equal + 1, underline == std::string::npos ? underline : underline - equal - 1));
            return tag;
        }

        for (size_t i = 1; i < parts.size(); i++){
            if (parts[i].empty())
                continue;
            equal = parts[i].find('=');
            tag.options[parts[i].substr(0, equal)] = (equal == std::string::npos) ? "" : unquote(parts[i].substr(equal + 1));
        }

        return tag;
    }

    std::string toLetters(int number){
        std::string letters;
        for (; number > 0; number = (number - 1) / 26){
            letters.insert(letters.begin(), (char)('a' + (number - 1) % 26));
        }

        return letters;
    }

    std::string toRoman(int number){
        static const std::pair<int, const char*> numerals[] = {
            {1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"}, {50, "l"},
            {40, "xl"}, {10, "x"}, {9, "ix"}, {5, "v"}, {4, "iv"}, {1, "i"}
        };

        std::string roman;
        for (const auto& [value, numeral] : numerals){
            for (; number >= value; number -= value){
                roman += numeral;
            }
        }

        return roman;
    }

    std::string getMarker(const List& list){
        if (list.type == 0)
            return list.bullet;
        if (list.type == '1')
            return std::to_string(list.count) + ".";

        std::string marker = (list.type == 'a' || list.type == 'A') ? toLetters(list.count) : toRoman(list.count);
        if (list.type == 'A' || list.type == 'I'){
            for (char& c : marker){
                c = (char)(c - 'a' + 'A');
            }
        }

        return marker + ".";
    }

    class Parser{

    private:
        RichText& text;
        float fontSize;

        uint16_t style = 0;
        ParagraphState state;

        std::vector<Level> levels;
        std::vector<List> lists;
        //of the text, then of each open cell
        std::vector<Flow> flows;
        std::vector<TextBlock> tables;

        void setStyle(const TextStyle& next);
        void startParagraph(bool hasText);
        void addCharacter(uint32_t codepoint);
        void addLineBreak();
        void endFlow();

        bool addEffect(const Tag& tag, TextEffectType type, const std::vector<std::pair<const char*, float>>& options, TextStyle& next);
        bool applyTag(const Tag& tag, TextStyle& next, ParagraphState& nextState);
        bool applyTags(const std::string& tags, TextStyle& next, ParagraphState& nextState);

        bool readImage(const std::string& source, const Tag& tag, size_t& pos);
        bool noImageEnd = false;
        bool openTable(const Tag& tag);
        bool openCell(const Tag& tag);
        bool openTag(const Tag& tag);
        bool closeTag(const std::string& name);

    public:
        Parser(RichText& text, TextAlign align, float fontSize);

        void addText(const std::string& source);
        void parse(const std::string& source);
        void finish();
    };

    Parser::Parser(RichText& text, TextAlign align, float fontSize): text(text), fontSize(fontSize){
        state.align = align;
        flows.emplace_back();
        text.styles.emplace_back();
    }

    void Parser::setStyle(const TextStyle& next){
        if (text.styles.size() > UINT16_MAX)
            return;

        text.styles.push_back(next);
        style = (uint16_t)(text.styles.size() - 1);
    }

    void Parser::startParagraph(bool hasText){
        Flow& flow = flows.back();

        TextBlock block;
        block.start = text.codepoints.size();
        block.end = block.start;
        block.style = style;
        block.align = state.align;
        block.indent = state.indent;

        if (hasText && state.list >= 0 && !flow.sameItem){
            lists[state.list].count++;
            block.marker = getMarker(lists[state.list]);
        }

        flow.blocks.push_back(block);
        flow.state = state;
        flow.newLine = false;
        flow.sameItem = false;
    }

    void Parser::addCharacter(uint32_t codepoint){
        //between the cells of a table
        if (tables.size() >= flows.size())
            return;

        Flow& flow = flows.back();
        flow.skipBreak = false;
        if (flow.newLine || flow.blocks.back().columns > 0 || !(flow.state == state))
            startParagraph(true);

        text.codepoints.push_back(codepoint);
        text.styleIndices.push_back(style);
        flow.blocks.back().end = text.codepoints.size();
    }

    void Parser::addLineBreak(){
        if (tables.size() >= flows.size())
            return;

        Flow& flow = flows.back();
        if (flow.skipBreak){
            flow.skipBreak = false;
            return;
        }

        if (flow.newLine)
            startParagraph(false);
        flow.newLine = true;
    }

    void Parser::addText(const std::string& source){
        bool hadInvalid = false;
        for (uint32_t codepoint : StringUtils::decodeUtf8ToCodepoints(source, hadInvalid)){
            if (codepoint == '\n'){
                addLineBreak();
            }else{
                addCharacter(codepoint);
            }
        }

        if (hadInvalid)
            Log::warn("Invalid character");
    }

    void Parser::endFlow(){
        Flow& flow = flows.back();
        if (flow.blocks.empty() || (flow.newLine && !flow.skipBreak))
            startParagraph(false);
    }

    bool Parser::addEffect(const Tag& tag, TextEffectType type, const std::vector<std::pair<const char*, float>>& options, TextStyle& next){
        TextEffect effect;
        effect.type = type;
        for (size_t i = 0; i < options.size(); i++){
            effect.values[i] = options[i].second;
            if (!getOption(tag, options[i].first, effect.values[i]))
                return false;
        }

        if (type == TextEffectType::PULSE){
            Vector4 color = Vector4(1.0f, 1.0f, 1.0f, 0.25f);
            if (!getOption(tag, "color", color))
                return false;
            for (int i = 0; i < 4; i++){
                effect.values[2 + i] = color[i];
            }
        }else if (type == TextEffectType::CUSTOM){
            std::vector<float> values = parseNumbers(tag.value);
            if (values.empty() || values.size() > 4)
                return false;
            std::copy(values.begin(), values.end(), effect.values.begin());
        }

        float connected = 1.0f;
        if (!getOption(tag, "connected", connected))
            return false;

        auto found = std::find(text.effects.begin(), text.effects.end(), effect);
        if (found == text.effects.end()){
            if (text.effects.size() >= RichText::MAX_EFFECTS)
                return false;
            found = text.effects.insert(found, effect);
        }

        next.effects |= 1u << (found - text.effects.begin());
        next.connected = next.connected && connected != 0.0f;

        return true;
    }

    bool Parser::applyTag(const Tag& tag, TextStyle& next, ParagraphState& nextState){
        const std::string& name = tag.name;

        if (name == "b"){
            next.bold = true;
        }else if (name == "i"){
            next.italic = true;
        }else if (name == "u"){
            next.underline = true;
            return getOption(tag, "color", next.underlineColor);
        }else if (name == "s"){
            next.strikethrough = true;
            return getOption(tag, "color", next.strikethroughColor);
        }else if (name == "color"){
            return RichText::parseColor(tag.value, next.color);
        }else if (name == "bgcolor"){
            return RichText::parseColor(tag.value, next.background);
        }else if (name == "fgcolor"){
            return RichText::parseColor(tag.value, next.foreground);
        }else if (name == "outline_color"){
            return RichText::parseColor(tag.value, next.outlineColor);
        }else if (name == "outline_size"){
            return parseSize(tag.value, fontSize, next.outlineSize);
        }else if (name == "size" || name == "font_size"){
            return parseSize(tag.value, fontSize, next.size) && next.size > 0.0f && next.size <= maxFontSize;
        }else if (name == "font"){
            next.font = tag.value;
            auto size = tag.options.find("size");
            return !tag.value.empty() && (size == tag.options.end() || (parseSize(size->second, fontSize, next.size) && next.size > 0.0f && next.size <= maxFontSize));
        }else if (name == "left"){
            nextState.align = TextAlign::LEFT;
        }else if (name == "center"){
            nextState.align = TextAlign::CENTER;
        }else if (name == "right"){
            nextState.align = TextAlign::RIGHT;
        }else if (name == "fill"){
            nextState.align = TextAlign::JUSTIFY;
        }else if (name == "indent"){
            nextState.indent++;
        }else if (name == "wave"){
            return addEffect(tag, TextEffectType::WAVE, {{"amp", 20.0f}, {"freq", 5.0f}}, next);
        }else if (name == "shake"){
            return addEffect(tag, TextEffectType::SHAKE, {{"rate", 20.0f}, {"level", 5.0f}}, next);
        }else if (name == "tornado"){
            return addEffect(tag, TextEffectType::TORNADO, {{"radius", 10.0f}, {"freq", 1.0f}}, next);
        }else if (name == "rainbow"){
            return addEffect(tag, TextEffectType::RAINBOW, {{"freq", 1.0f}, {"sat", 0.8f}, {"val", 0.8f}, {"speed", 1.0f}}, next);
        }else if (name == "pulse"){
            return addEffect(tag, TextEffectType::PULSE, {{"freq", 1.0f}, {"ease", -2.0f}}, next);
        }else if (name == "fx"){
            return addEffect(tag, TextEffectType::CUSTOM, {}, next);
        }else if (name == "fade"){
            float start = 0.0f;
            float length = 10.0f;
            if (!getOption(tag, "start", start) || !getOption(tag, "length", length) || length < 1.0f)
                return false;
            next.fadeStart = (int)text.codepoints.size() + (int)start;
            next.fadeLength = (int)length;
        }else if (name == "style"){
            return applyTags(TextStyles::get(tag.value), next, nextState);
        }else{
            return false;
        }

        return true;
    }

    bool Parser::applyTags(const std::string& tags, TextStyle& next, ParagraphState& nextState){
        bool applied = false;
        for (size_t open = tags.find('['); open != std::string::npos; open = tags.find('[', open + 1)){
            size_t close = findTagEnd(tags, open + 1);
            if (close == std::string::npos)
                return false;

            //a style inside a style could call itself
            const Tag tag = readTag(tags.substr(open + 1, close - open - 1));
            if (tag.name == "style" || !applyTag(tag, next, nextState))
                return false;
            applied = true;
        }

        return applied;
    }

    //[img=name] and [img]name[/img], whose value can be the size
    bool Parser::readImage(const std::string& source, const Tag& tag, size_t& pos){
        const float lineSize = text.styles[style].size > 0.0f ? text.styles[style].size : fontSize;

        TextImage image;
        image.name = tag.value;

        //a size only as a whole: [img=16xcoin.png] is a name
        const size_t separator = tag.value.find('x');
        float sizeX = image.width;
        float sizeY = image.height;
        const bool size = RichText::isImageSize(tag.value) && parseNumber(tag.value.substr(0, separator), sizeX) &&
            (separator == std::string::npos || parseNumber(tag.value.substr(separator + 1), sizeY));
        if (size){
            image.width = sizeX;
            image.height = sizeY;
        }
        if (tag.value.empty() || size){
            //a search that failed once fails for the rest of the text
            size_t close = noImageEnd ? std::string::npos : source.find("[/img]", pos);
            noImageEnd = (close == std::string::npos);
            if (noImageEnd || image.width < 0.0f || image.height < 0.0f)
                return false;
            image.name = source.substr(pos, close - pos);
            pos = close + 6;
        }

        auto width = tag.options.find("width");
        auto height = tag.options.find("height");
        if ((width != tag.options.end() && !parseSize(width->second, lineSize, image.width)) ||
                (height != tag.options.end() && !parseSize(height->second, lineSize, image.height)) ||
                !getOption(tag, "color", image.color) || image.name.empty())
            return false;

        if (tag.options.count("tint"))
            image.color = text.styles[style].color;

        auto align = tag.options.find("align");
        if (align != tag.options.end()){
            if (align->second == "top"){
                image.align = TextImageAlign::TOP;
            }else if (align->second == "baseline"){
                image.align = TextImageAlign::BASELINE;
            }else if (align->second == "bottom"){
                image.align = TextImageAlign::BOTTOM;
            }else if (align->second != "center"){
                return false;
            }
        }

        size_t count = text.codepoints.size();
        addCharacter(RichText::IMAGE_CODEPOINT);
        if (text.codepoints.size() > count){
            image.character = count;
            text.images.push_back(image);
        }

        return true;
    }

    bool Parser::openTable(const Tag& tag){
        float columns = 0.0f;
        if (tables.size() >= flows.size() || tables.size() >= maxNestedTables || !parseNumber(tag.value, columns) || columns < 1.0f || columns > maxColumns)
            return false;

        TextBlock table;
        table.start = text.codepoints.size();
        table.style = style;
        table.align = state.align;
        table.indent = state.indent;
        table.columns = (unsigned int)columns;
        tables.push_back(table);

        return true;
    }

    bool Parser::openCell(const Tag& tag){
        if (tables.size() < flows.size())
            return false;

        TextCell cell;
        float expand = 0.0f;
        if ((!tag.value.empty() && !parseNumber(tag.value, expand)) || !getOption(tag, "expand", expand) ||
                !getOption(tag, "border", cell.border) || !getOption(tag, "bg", cell.background))
            return false;
        cell.expand = std::max((int)expand, 0);

        auto padding = tag.options.find("padding");
        if (padding != tag.options.end()){
            std::vector<float> sides = parseNumbers(padding->second);
            if (sides.size() != 1 && sides.size() != 4)
                return false;
            cell.padding = (sides.size() == 1) ? Vector4(sides[0], sides[0], sides[0], sides[0]) : Vector4(sides[0], sides[1], sides[2], sides[3]);
        }

        tables.back().cells.push_back(cell);
        flows.emplace_back();
        flows.back().skipBreak = true;
        state = ParagraphState();

        return true;
    }

    bool Parser::openTag(const Tag& tag){
        const Level level = {tag.name, style, state, text.codepoints.size(), tag.value.empty() && !tag.options.count("href")};

        if (tag.name == "table"){
            if (!openTable(tag))
                return false;
        }else if (tag.name == "cell"){
            if (!openCell(tag))
                return false;
        }else if (text.styles.size() > UINT16_MAX){
            //no room for one more style
            return false;
        }else{
            TextStyle next = text.styles[style];
            ParagraphState nextState = state;

            if (tag.name == "ul" || tag.name == "ol"){
                auto type = tag.options.find("type");
                auto bullet = tag.options.find("bullet");
                const std::string number = (type != tag.options.end()) ? type->second : "1";
                if (number.size() != 1 || std::string("1aAiI").find(number) == std::string::npos)
                    return false;

                lists.push_back({(tag.name == "ol") ? number[0] : '\0', (bullet != tag.options.end()) ? bullet->second : "\xE2\x80\xA2", 0});
                nextState.list = (int)lists.size() - 1;
                nextState.indent++;
                flows.back().skipBreak = true;
            }else if (tag.name == "url"){
                TextLink link;
                link.value = tag.value;
                auto href = tag.options.find("href");
                if (href != tag.options.end())
                    link.value = href->second;
                auto underline = tag.options.find("underline");
                if (underline != tag.options.end())
                    link.underline = (underline->second == "never") ? TextUnderline::NEVER : (underline->second == "hover") ? TextUnderline::HOVER : TextUnderline::ALWAYS;
                text.links.push_back(link);
                next.link = (int)text.links.size() - 1;
            }else if (tag.name == "hint"){
                if (tag.value.empty())
                    return false;
                text.hints.push_back(tag.value);
                next.hint = (int)text.hints.size() - 1;
            }else if (!applyTag(tag, next, nextState)){
                return false;
            }

            setStyle(next);
            state = nextState;
        }

        levels.push_back(level);

        return true;
    }

    bool Parser::closeTag(const std::string& name){
        if (levels.empty() || levels.back().name != name)
            return false;

        const Level level = levels.back();
        levels.pop_back();

        if (name == "cell"){
            endFlow();
            tables.back().cells.back().blocks = std::move(flows.back().blocks);
            flows.pop_back();
        }else if (name == "table"){
            TextBlock table = std::move(tables.back());
            tables.pop_back();
            table.end = text.codepoints.size();
            flows.back().blocks.push_back(std::move(table));
            flows.back().newLine = false;
            flows.back().skipBreak = false;
        }else if ((name == "ul" || name == "ol") && flows.back().newLine){
            flows.back().skipBreak = true;
        }else if (name == "url"){
            const int link = text.styles[style].link;
            for (size_t i = level.start; link >= 0 && level.noValue && i < text.codepoints.size(); i++){
                text.links[link].value += StringUtils::toUTF8(text.codepoints[i]);
            }
        }

        style = level.style;
        state = level.state;

        return true;
    }

    void Parser::parse(const std::string& source){
        const size_t lastClose = source.rfind(']');
        size_t pos = 0;
        while (pos < source.size()){
            const size_t open = source.find('[', pos);
            if (open == std::string::npos || lastClose == std::string::npos || open > lastClose){
                addText(source.substr(pos));
                break;
            }
            const size_t close = findTagEnd(source, open + 1);
            if (close == std::string::npos){
                addText(source.substr(pos, open + 1 - pos));
                pos = open + 1;
                continue;
            }

            addText(source.substr(pos, open - pos));
            pos = close + 1;

            const std::string content = source.substr(open + 1, close - open - 1);
            const Tag tag = readTag(content);

            bool known = true;
            if (content == "lb"){
                addCharacter('[');
            }else if (content == "rb"){
                addCharacter(']');
            }else if (content == "br"){
                addLineBreak();
                flows.back().sameItem = true;
            }else if (tag.name == "img"){
                known = readImage(source, tag, pos);
            }else if (!content.empty() && content[0] == '/'){
                known = closeTag(content.substr(1));
            }else{
                known = openTag(tag);
            }

            if (!known){
                if (!content.empty() && content.find('[') == std::string::npos)
                    text.unknownTags.push_back("[" + content + "]");
                addCharacter('[');
                pos = open + 1;
            }
        }
    }

    void Parser::finish(){
        while (!levels.empty()){
            closeTag(std::string(levels.back().name));
        }

        endFlow();
        text.blocks = std::move(flows.back().blocks);
    }

    //line breaks are no characters: one only counts between two paragraphs of the range
    bool inRange(const RichText& text, size_t blockStart, size_t blockEnd, size_t start, size_t end){
        if (start == 0 && end >= text.codepoints.size())
            return true;
        if (blockStart == blockEnd)
            return start < blockStart && blockStart < end;

        return blockStart < end && blockEnd > start;
    }

    void appendBlocks(const RichText& text, const std::vector<TextBlock>& blocks, size_t start, size_t end, std::string& plain){
        bool first = true;
        for (const TextBlock& block : blocks){
            if (!inRange(text, block.start, block.end, start, end))
                continue;
            if (!first)
                plain += '\n';
            first = false;

            //only the cells of the range, a tab apart in a row
            size_t lastCell = block.cells.size();
            for (size_t i = 0; i < block.cells.size(); i++){
                const std::vector<TextBlock>& cell = block.cells[i].blocks;
                if (cell.empty() || !inRange(text, cell.front().start, cell.back().end, start, end))
                    continue;
                if (lastCell < block.cells.size())
                    plain += (i / block.columns != lastCell / block.columns) ? '\n' : '\t';
                lastCell = i;
                appendBlocks(text, cell, start, end, plain);
            }
            if (block.columns > 0)
                continue;

            for (size_t i = std::max(block.start, start); i < std::min(block.end, end); i++){
                if (text.codepoints[i] != RichText::IMAGE_CODEPOINT)
                    plain += StringUtils::toUTF8(text.codepoints[i]);
            }
        }
    }

}

void RichText::setPlain(const std::string& source, TextAlign align){
    *this = RichText();

    Parser parser(*this, align, 0.0f);
    parser.addText(source);
    parser.finish();
}

void RichText::parse(const std::string& source, TextAlign align, float fontSize){
    *this = RichText();

    Parser parser(*this, align, fontSize);
    parser.parse(source);
    parser.finish();
}

std::string RichText::getPlainText() const{
    return getPlainText(0, codepoints.size());
}

std::string RichText::getPlainText(size_t start, size_t end) const{
    std::string plain;
    appendBlocks(*this, blocks, start, end, plain);

    return plain;
}

std::string RichText::quoteTagValue(const std::string& value){
    if (value.find('"') != std::string::npos)
        return "";
    if (value.find_first_of(" []") != std::string::npos)
        return "\"" + value + "\"";

    return value;
}

bool RichText::isImageSize(const std::string& value){
    const std::string text = unquote(value);
    const size_t separator = text.find('x');
    float size = 0.0f;

    return !text.empty() && parseNumber(text.substr(0, separator), size) &&
        (separator == std::string::npos || parseNumber(text.substr(separator + 1), size));
}

std::string RichText::getImageTag(const std::string& name){
    const std::string value = quoteTagValue(name);
    if (value.empty() || isImageSize(name))
        return "[img]" + name + "[/img]";

    return "[img=" + value + "]";
}

std::string RichText::escape(const std::string& text){
    std::string escaped;
    for (char c : text){
        if (c == '['){
            escaped += "[lb]";
        }else{
            escaped += c;
        }
    }

    return escaped;
}

bool RichText::parseColor(const std::string& text, Vector4& color){
    if (text.empty())
        return false;

    if (text[0] != '#'){
        for (const ColorName& named : colorNames){
            if (text == named.name){
                color = Color::sRGBToLinear(Vector4((named.rgb >> 16) / 255.0f, ((named.rgb >> 8) & 0xFF) / 255.0f, (named.rgb & 0xFF) / 255.0f, 1.0f));
                return true;
            }
        }
        return false;
    }

    std::string digits = text.substr(1);
    if (digits.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        return false;

    //one digit for each channel
    if (digits.size() == 3 || digits.size() == 4){
        std::string doubled;
        for (char digit : digits){
            doubled += std::string(2, digit);
        }
        digits = doubled;
    }
    if (digits.size() == 6)
        digits += "ff";
    if (digits.size() != 8)
        return false;

    const unsigned long rgba = std::stoul(digits, nullptr, 16);
    color = Color::sRGBToLinear(Vector4((rgba >> 24) / 255.0f, ((rgba >> 16) & 0xFF) / 255.0f, ((rgba >> 8) & 0xFF) / 255.0f, (rgba & 0xFF) / 255.0f));

    return true;
}

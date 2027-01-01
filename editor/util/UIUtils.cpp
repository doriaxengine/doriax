// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "UIUtils.h"
#include "App.h"
#include "FileUtils.h"
#include "Theme.h"
#include "external/IconsFontAwesome6.h"
#include "window/widget/InputTextContextMenu.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace doriax::editor {

// Symlinks are skipped so browsing cannot leave the tree it started in.
static bool isBrowsableDir(const std::filesystem::directory_entry& entry) {
    if (!FileUtils::isNarrowPath(entry.path())) return false;
    std::string name = entry.path().filename().string();
    return !name.empty() && name[0] != '.' && entry.is_directory() && !entry.is_symlink();
}

void UIUtils::directoryTreeBrowser(const std::filesystem::path& currentPath,
                                   std::string& selectedPath) {
    try {
        std::vector<std::filesystem::path> subDirs;
        for (const auto& entry : std::filesystem::directory_iterator(currentPath)) {
            if (isBrowsableDir(entry))
                subDirs.push_back(entry.path());
        }
        std::sort(subDirs.begin(), subDirs.end());

        for (const auto& dirPath : subDirs) {
            std::string name = FileUtils::pathToUtf8(dirPath.filename());

            ImGui::PushID(dirPath.string().c_str());
            ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow |
                                       ImGuiTreeNodeFlags_SpanFullWidth;
            if (std::filesystem::path(selectedPath).lexically_normal() == dirPath.lexically_normal())
                flags |= ImGuiTreeNodeFlags_Selected;

            bool hasSubdirectory = false;
            try {
                for (const auto& child : std::filesystem::directory_iterator(dirPath)) {
                    if (isBrowsableDir(child)) {
                        hasSubdirectory = true;
                        break;
                    }
                }
            } catch (...) {}
            if (!hasSubdirectory)
                flags |= ImGuiTreeNodeFlags_Leaf;

            bool open = ImGui::TreeNodeEx("##dir", flags);
            ImGui::SameLine(0, 0);
            ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "%s",
                               open ? ICON_FA_FOLDER_OPEN : ICON_FA_FOLDER);
            ImGui::SameLine();
            ImGui::TextUnformatted(name.c_str());
            if (ImGui::IsItemClicked() ||
                    (ImGui::IsMouseClicked(0) &&
                     ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))) {
                selectedPath = dirPath.lexically_normal().string();
            }

            if (open) {
                if (hasSubdirectory)
                    directoryTreeBrowser(dirPath, selectedPath);
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    } catch (...) {
        ImGui::TextColored(ImVec4(1, 0, 0, 1), "Error reading directory");
    }
}

bool UIUtils::searchInput(const char* id, std::string hint, char* buffer, size_t bufferSize, bool autoFocus, bool* matchCase, float fixedWidth) {
    ImGui::BeginGroup();

    ImGuiStyle& style = ImGui::GetStyle();

    // Calculate icon button width
    ImVec2 iconSize = ImGui::CalcTextSize(ICON_FA_MAGNIFYING_GLASS);
    float buttonWidth = iconSize.x + style.FramePadding.x * 2.0f;

    // Calculate input field width
    float totalWidth = (fixedWidth > 0.0f) ? fixedWidth : ImGui::GetContentRegionAvail().x;
    float inputWidth = totalWidth - buttonWidth;
    if (inputWidth < 50.0f) inputWidth = 50.0f; // Minimum width

    ImGui::PushStyleColor(ImGuiCol_NavHighlight, ImVec4(0, 0, 0, 0));
    ImGui::PushItemWidth(inputWidth);

    if (autoFocus) {
        ImGui::SetKeyboardFocusHere();
    }

    bool changed = false;
    if (hint.empty()) {
        changed = ImGui::InputText(id, buffer, bufferSize);
    } else {
        changed = ImGui::InputTextWithHint(id, hint.c_str(), buffer, bufferSize);
    }
    ImGuiID inputId = ImGui::GetItemID();
    ImRect inputRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());

    ImGui::PopItemWidth();
    ImGui::PopStyleColor();

    changed = InputTextContextMenu::drawForLastItem(buffer, bufferSize) || changed;

    // Button on the same line with no spacing
    ImGui::SameLine(0.0f, 0.0f);

    // Style the button to match the input field
    ImVec4 bgColor = style.Colors[ImGuiCol_FrameBg];
    ImVec4 bgHoveredColor = style.Colors[ImGuiCol_FrameBgHovered];
    ImVec4 bgActiveColor = style.Colors[ImGuiCol_FrameBgActive];

    // Determine icon text color based on match case
    bool isMatchCase = (matchCase != nullptr) && (*matchCase);
    ImVec4 iconTextColor = isMatchCase ? style.Colors[ImGuiCol_Text] : style.Colors[ImGuiCol_TextDisabled];

    ImGui::PushStyleColor(ImGuiCol_NavHighlight, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Button, bgColor);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bgHoveredColor);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, bgActiveColor);
    ImGui::PushStyleColor(ImGuiCol_Text, iconTextColor);

    // Create unique popup ID based on the input ID
    std::string popupId = std::string("SearchOptions") + id;
    std::string buttonId = std::string(ICON_FA_MAGNIFYING_GLASS) + "##SearchButton" + id;

    if (ImGui::Button(buttonId.c_str(), ImVec2(buttonWidth, 0.0f))) {
        ImGui::OpenPopup(popupId.c_str());
    }
    ImGuiID iconButtonId = ImGui::GetItemID();
    ImRect iconButtonRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());

    ImGui::PopStyleColor(4);
    ImGui::PopStyleColor();

    ImRect searchRect = inputRect;
    searchRect.Add(iconButtonRect);
    ImGui::RenderNavCursor(searchRect, inputId);
    ImGui::RenderNavCursor(searchRect, iconButtonId);

    // Context menu for search options
    if (ImGui::BeginPopup(popupId.c_str())) {
        if (matchCase) {
            ImGui::Checkbox(ICON_FA_SPELL_CHECK "  Match Case", matchCase);
        } else {
            // Show disabled checkbox if matchCase is not provided
            bool dummyMatchCase = false;
            ImGui::BeginDisabled();
            ImGui::Text("No options available");
            ImGui::EndDisabled();
        }

        ImGui::EndPopup();
    }

    ImGui::EndGroup();

    return changed;
}

bool UIUtils::sliderFloatInput(const char* id, float* value, float minValue, float maxValue, const char* format, ImGuiSliderFlags flags) {
    // Only one widget can be text-edited at a time (it holds keyboard focus), so shared statics are
    // enough to remember which slider was double-clicked into an input field and its pre-click value.
    static ImGuiID editingId = 0;
    static bool focusPending = false;
    static float clickValue = 0.0f;
    static int editFrame = -1; // ImGui frame count when the edit target was last drawn

    const ImGuiID widgetId = ImGui::GetID(id);
    const int frame = ImGui::GetFrameCount();

    // If the edit target was not drawn on the previous frame, its input field was torn down without a
    // deactivation event (row collapsed, panel switched, or hidden while focus was still pending).
    // Cancel the edit and fall back to the slider; clearing focusPending too avoids stealing focus
    // when the row reappears.
    if (editingId == widgetId && frame - editFrame > 1) {
        editingId = 0;
        focusPending = false;
    }

    bool changed = false;

    if (editingId == widgetId) {
        editFrame = frame;
        // Double-clicked: type the exact value. InputFloat auto-selects its text on activation and
        // does not clamp, so values outside [minValue, maxValue] can be entered.
        if (focusPending) {
            ImGui::SetKeyboardFocusHere();
            focusPending = false;
        }
        // Strip any decorations (icons/labels) from the slider's display format so the text field
        // shows just the number, matching how ImGui's own Ctrl+Click temp-input behaves.
        char inputFormat[32];
        changed = inputFloat(id, value, 0.0f, 0.0f, ImParseFormatTrimDecorations(format, inputFormat, IM_ARRAYSIZE(inputFormat)));
        if (ImGui::IsItemDeactivated()) {
            editingId = 0;
        }
    } else {
        const float before = *value;
        changed = sliderFloat(id, value, minValue, maxValue, format, flags);

        // Capture the value from before this click sequence so a double-click can restore it.
        // Sliders seek to the cursor on click, so the slider behaves normally (click-to-seek and
        // drag both move the value). On the second click of a double-click the slider re-activates
        // after the first click already moved the value, so skip that re-capture and keep the
        // value from before the first click.
        if (ImGui::IsItemActivated() && !ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            clickValue = before;
        }

        // Double-click opens the text field to type an exact value. Restore the value from before
        // the double-click so opening the editor discards the two clicks' seek, and report the
        // restore as a change so an undoing caller merges the transient seek away into the value
        // that is ultimately typed instead of leaving a stray undo step at the clicked position.
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            editingId = widgetId;
            focusPending = true;
            editFrame = frame; // mark handled this frame so the teardown guard waits for a real gap
            if (*value != clickValue) {
                *value = clickValue;
                changed = true;
            } else {
                changed = false;
            }
        }
    }

    return changed;
}

namespace {

// Parses + - * / and parentheses over numbers
struct MathParser {
    const char* p;
    int operations = 0;
    int signs = 0;

    void skipSpaces() {
        while (*p == ' ')
            p++;
    }

    bool factor(double& out) {
        skipSpaces();
        if (*p == '+' || *p == '-') {
            const bool negative = (*p++ == '-');
            signs++;
            if (!factor(out))
                return false;
            if (negative)
                out = -out;
            return true;
        }
        if (*p == '(') {
            p++;
            operations++;
            if (!expression(out))
                return false;
            skipSpaces();
            if (*p != ')')
                return false;
            p++;
            return true;
        }
        if (!std::isdigit(static_cast<unsigned char>(*p)) && *p != '.')
            return false;
        char* end = nullptr;
        out = std::strtod(p, &end);
        if (end == p)
            return false;
        p = end;
        return true;
    }

    bool term(double& out) {
        if (!factor(out))
            return false;
        while (true) {
            skipSpaces();
            const char op = *p;
            if (op != '*' && op != '/')
                return true;
            p++;
            operations++;
            double rhs;
            if (!factor(rhs))
                return false;
            out = (op == '*') ? out * rhs : out / rhs;
        }
    }

    bool expression(double& out) {
        if (!term(out))
            return false;
        while (true) {
            skipSpaces();
            const char op = *p;
            if (op != '+' && op != '-')
                return true;
            p++;
            operations++;
            double rhs;
            if (!term(rhs))
                return false;
            out = (op == '+') ? out + rhs : out - rhs;
        }
    }
};

enum class TypedValue { Number, Expression, Invalid };

// One number field of a widget, with its value from before the widget ran
struct NumberField {
    ImGuiID id = 0;
    bool tempInput = false;
    ImGuiDataType type = ImGuiDataType_Float;
    void* data = nullptr;
    const char* format = nullptr;
    const void* minValue = nullptr;
    const void* maxValue = nullptr;
    ImGuiDataTypeStorage before;
};

struct TypedText {
    ImGuiID id;
    std::string text;
    int frame;
};

// Text of the fields being typed into, until they apply it
std::vector<TypedText> typedTexts;

}

static void trimSpaces(std::string& text) {
    text.erase(0, text.find_first_not_of(' '));
    text.erase(text.find_last_not_of(' ') + 1);
}

// Text the format prints around the number, like the " s" of "%.2f s"
static std::string decoration(const char* begin, const char* end) {
    std::string text;
    for (const char* c = begin; c < end; c++) {
        text += *c;
        if (c[0] == '%' && c + 1 < end && c[1] == '%')
            c++;
    }
    trimSpaces(text);
    return text;
}

// Input boxes keep the format decorations, so "20.00 s" must read as 20
static std::string stripDecorations(std::string text, const char* format) {
    const char* start = ImParseFormatFindStart(format);
    if (*start != '%')
        return text; // literal format, nothing to strip
    const char* end = ImParseFormatFindEnd(start);
    const std::string prefix = decoration(format, start);
    const std::string suffix = decoration(end, end + strlen(end));

    trimSpaces(text);
    if (!prefix.empty() && text.compare(0, prefix.size(), prefix) == 0)
        text.erase(0, prefix.size());
    if (!suffix.empty() && text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0)
        text.erase(text.size() - suffix.size());
    return text;
}

static TypedValue evaluateTyped(const char* text, double& result) {
    MathParser parser{text};
    if (!parser.expression(result))
        return TypedValue::Invalid;
    parser.skipSpaces();
    if (*parser.p != '\0' || !std::isfinite(result))
        return TypedValue::Invalid;
    // A plain number is left to ImGui
    if (parser.operations == 0 && parser.signs <= 1)
        return TypedValue::Number;
    return TypedValue::Expression;
}

template <typename T>
static void storeInteger(void* data, double value) {
    const double limited = std::clamp(std::round(value), static_cast<double>(std::numeric_limits<T>::lowest()), static_cast<double>(std::numeric_limits<T>::max()));
    *static_cast<T*>(data) = static_cast<T>(limited);
}

static bool storeNumber(ImGuiDataType type, void* data, double value) {
    switch (type) {
        case ImGuiDataType_S8:     storeInteger<ImS8>(data, value); return true;
        case ImGuiDataType_U8:     storeInteger<ImU8>(data, value); return true;
        case ImGuiDataType_S16:    storeInteger<ImS16>(data, value); return true;
        case ImGuiDataType_U16:    storeInteger<ImU16>(data, value); return true;
        case ImGuiDataType_S32:    storeInteger<ImS32>(data, value); return true;
        case ImGuiDataType_U32:    storeInteger<ImU32>(data, value); return true;
        case ImGuiDataType_Float:  *static_cast<float*>(data) = static_cast<float>(std::clamp(value, -static_cast<double>(FLT_MAX), static_cast<double>(FLT_MAX))); return true;
        case ImGuiDataType_Double: *static_cast<double*>(data) = value; return true;
        default: return false; // 64-bit integers do not fit a double
    }
}

static NumberField numberField(ImGuiID id, bool tempInput, ImGuiDataType type, void* data, const char* format, const void* minValue = nullptr, const void* maxValue = nullptr) {
    NumberField field;
    field.id = id;
    field.tempInput = tempInput;
    field.type = type;
    field.data = data;
    field.format = format ? format : ImGui::DataTypeGetInfo(type)->PrintFmt;
    field.minValue = minValue;
    field.maxValue = maxValue;
    if (minValue && maxValue && ImGui::DataTypeCompare(type, minValue, maxValue) > 0)
        std::swap(field.minValue, field.maxValue);
    memcpy(&field.before, data, ImGui::DataTypeGetInfo(type)->Size);
    return field;
}

// Gives the typed text once, on the frame the field applies it (Enter, Tab or click away)
static bool finishedTyping(const NumberField& field, std::string& text) {
    if (field.id == 0)
        return false;

    ImGuiContext& g = *GImGui;
    auto it = std::find_if(typedTexts.begin(), typedTexts.end(), [&](const TypedText& t) { return t.id == field.id; });

    // Drags and sliders share their id with the text box, TempInputId tells typing from dragging
    const bool typing = g.ActiveId == field.id && g.InputTextState.ID == field.id && (!field.tempInput || g.TempInputId == field.id);
    if (typing) {
        if (it != typedTexts.end()) {
            it->text = g.InputTextState.GetText();
            it->frame = g.FrameCount;
        } else {
            typedTexts.erase(std::remove_if(typedTexts.begin(), typedTexts.end(), [&](const TypedText& t) { return g.FrameCount - t.frame > 1; }), typedTexts.end());
            typedTexts.push_back({field.id, g.InputTextState.GetText(), g.FrameCount});
        }
        return false;
    }

    if (it == typedTexts.end())
        return false;
    const TypedText typed = *it;
    typedTexts.erase(it);
    if (g.FrameCount - typed.frame > 1)
        return false;

    // The text box keeps the final text unless another one took it
    text = (g.InputTextState.ID == field.id) ? g.InputTextState.GetText() : typed.text;
    return true;
}

// Returns true when the typed text replaced what ImGui parsed
static bool applyTypedMath(const NumberField& field) {
    std::string text;
    if (!finishedTyping(field, text))
        return false;

    double result = 0.0;
    // Drag and slider text boxes already show the number without decorations
    const std::string number = field.tempInput ? text : stripDecorations(text, field.format);
    const TypedValue typed = evaluateTyped(number.c_str(), result);
    // ImGui cuts the decimals of an integer and wraps a large one
    const bool integer = field.type <= ImGuiDataType_U32;
    if (typed == TypedValue::Number && !integer)
        return false;

    const size_t size = ImGui::DataTypeGetInfo(field.type)->Size;
    if (typed != TypedValue::Invalid && storeNumber(field.type, field.data, result)) {
        if (field.minValue || field.maxValue)
            ImGui::DataTypeClamp(field.type, field.data, field.minValue, field.maxValue);
    } else {
        // Invalid text keeps the value
        memcpy(field.data, &field.before, size);
    }

    // ImGui only saw its own parse, so IsItemDeactivatedAfterEdit() needs the mark
    if (memcmp(field.data, &field.before, size) != 0 && GImGui->DeactivatedItemData.ID == field.id)
        ImGui::MarkItemEdited(field.id);
    return true;
}

static bool finishFields(const NumberField* fields, int count, bool changed) {
    bool replaced = false;
    for (int i = 0; i < count; i++)
        replaced |= applyTypedMath(fields[i]);
    if (!replaced)
        return changed;

    for (int i = 0; i < count; i++) {
        if (memcmp(fields[i].data, &fields[i].before, ImGui::DataTypeGetInfo(fields[i].type)->Size) != 0)
            return true;
    }
    return false;
}

// Same rule as ImGui TempInputIsClampEnabled()
static bool dragClampsInput(ImGuiSliderFlags flags, ImGuiDataType type, const void* minValue, const void* maxValue) {
    if (!(flags & ImGuiSliderFlags_ClampOnInput) || (!minValue && !maxValue))
        return false;
    if (!minValue || !maxValue)
        return true;
    const int order = ImGui::DataTypeCompare(type, minValue, maxValue);
    if (order == 0)
        return !ImGui::DataTypeIsZero(type, minValue) || (flags & ImGuiSliderFlags_ClampZeroRange) != 0;
    return order < 0;
}

static ImGuiID dragFieldId(const char* label, ImGuiSliderFlags flags) {
    return (flags & ImGuiSliderFlags_ReadOnly) ? 0 : ImGui::GetID(label);
}

static ImGuiID inputFieldId(const char* label, bool stepButtons, ImGuiInputTextFlags flags) {
    if (flags & (ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_CharsHexadecimal))
        return 0;
    if (!stepButtons)
        return ImGui::GetID(label);
    // With step buttons the text box is pushed under the label
    ImGui::PushID(label);
    const ImGuiID id = ImGui::GetID("");
    ImGui::PopID();
    return id;
}

// Drags start at half the usual distance, as in ImGui
static float dragDistance() {
    return GImGui->IO.MouseDragThreshold * 0.5f;
}

// Moved past the click distance, where ImGui no longer opens the text box
static bool isDragging(ImGuiID id) {
    const ImGuiContext& g = *GImGui;
    if (!id || g.ActiveId != id || g.TempInputId == id)
        return false;
    return g.ActiveIdSource != ImGuiInputSource_Mouse || ImGui::IsMouseDragging(ImGuiMouseButton_Left, dragDistance());
}

// In the text box, or opening it by click or key
static bool inTextBox(ImGuiID id) {
    const ImGuiContext& g = *GImGui;
    if (!id)
        return false;
    if (g.ActiveId == id)
        return g.TempInputId == id || (g.IO.MouseReleased[ImGuiMouseButton_Left] && !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left, dragDistance()));
    const bool clicked = (g.IO.KeyCtrl && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) || ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    const bool keys = g.NavActivateId == id && (g.NavActivateFlags & ImGuiActivateFlags_PreferInput);
    return keys || (g.HoveredIdPreviousFrame == id && clicked);
}

// Held by mouse or keys, or clicked now: a click moves it
static bool isSliding(ImGuiID id) {
    const ImGuiContext& g = *GImGui;
    if (!id)
        return false;
    if (g.ActiveId == id)
        return g.TempInputId != id && (g.ActiveIdSource != ImGuiInputSource_Mouse || g.IO.MouseDown[ImGuiMouseButton_Left]);
    return g.HoveredIdPreviousFrame == id && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !g.IO.KeyCtrl;
}

// The dot and first letter around a %f format's precision
static std::pair<const char*, const char*> findPrecision(const char* format) {
    const char* start = ImParseFormatFindStart(format);
    const char* end = ImParseFormatFindEnd(start);
    if (*start != '%' || end[-1] != 'f')
        return {nullptr, nullptr};
    const char* letter = std::find_if(start + 1, end, [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; });
    return {std::find(start, letter, '.'), letter};
}

// Decimals of a %f format, -1 for other formats
static int formatDecimals(const char* format) {
    const auto [dot, letter] = findPrecision(format);
    if (!letter)
        return -1;
    return (dot == letter) ? 6 : std::atoi(dot + 1); // %f prints six
}

// The same %f format printing the given decimals
static std::string withDecimals(const char* format, int decimals) {
    const auto [dot, letter] = findPrecision(format);
    return std::string(format, dot) + "." + std::to_string(decimals) + letter;
}

// Leaves out the trailing zeros of the value's decimals
static std::string trimmedFormat(const char* format, ImGuiDataType type, const void* data) {
    int decimals = formatDecimals(format);
    if (decimals < 1 || (type != ImGuiDataType_Float && type != ImGuiDataType_Double))
        return format;

    char text[64];
    const double value = (type == ImGuiDataType_Float) ? *static_cast<const float*>(data) : *static_cast<const double*>(data);
    int last = ImFormatString(text, IM_ARRAYSIZE(text), "%.*f", decimals, value) - 1;
    while (decimals > 0 && last > 0 && text[last--] == '0')
        decimals--;
    return withDecimals(format, decimals);
}

// Fewer decimals until the text clears inset on both sides
static std::string fittedFormat(std::string format, ImGuiDataType type, const void* data, float inset) {
    char text[64];
    for (int decimals = formatDecimals(format.c_str()); decimals > 0; decimals--) {
        ImGui::DataTypeFormatString(text, IM_ARRAYSIZE(text), type, data, format.c_str());
        if (ImGui::CalcTextSize(text).x + 2.0f * inset <= ImGui::CalcItemWidth())
            break;
        format = withDecimals(format.c_str(), decimals - 1);
    }
    return format;
}

// Rounds to the format's decimals, as a slide does
static void roundToFormat(ImGuiDataType type, void* data, const char* format) {
    char number[32];
    char text[64];
    ImGui::DataTypeFormatString(text, IM_ARRAYSIZE(text), type, data, ImParseFormatTrimDecorations(format, number, IM_ARRAYSIZE(number)));
    ImGui::DataTypeApplyFromText(text, type, data, format);
}

bool UIUtils::dragScalar(const char* label, ImGuiDataType dataType, void* data, float speed, const void* minValue, const void* maxValue, const char* format, ImGuiSliderFlags flags, float inset) {
    const bool clamp = dragClampsInput(flags, dataType, minValue, maxValue);
    const NumberField field = numberField(dragFieldId(label, flags), true, dataType, data, format, clamp ? minValue : nullptr, clamp ? maxValue : nullptr);
    // A text box gets every decimal, the field those that fit
    const std::string fitted = inTextBox(field.id) ? field.format : fittedFormat(field.format, dataType, data, inset);
    // A drag keeps its zeros, so the digits hold their place
    const std::string shown = isDragging(field.id) ? fitted : trimmedFormat(fitted.c_str(), dataType, data);
    const bool changed = ImGui::DragScalar(label, dataType, data, speed, minValue, maxValue, shown.c_str(), flags);
    return finishFields(&field, 1, changed);
}

// ImGui's own row, with each field through dragScalar
bool UIUtils::dragScalarN(const char* label, ImGuiDataType dataType, void* data, int components, float speed, const void* minValue, const void* maxValue, const char* format, ImGuiSliderFlags flags) {
    if (ImGui::GetCurrentWindow()->SkipItems)
        return false;

    const size_t size = ImGui::DataTypeGetInfo(dataType)->Size;
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    bool changed = false;

    ImGui::BeginGroup();
    ImGui::PushID(label);
    ImGui::PushMultiItemsWidths(components, ImGui::CalcItemWidth());
    for (int i = 0; i < components; i++) {
        ImGui::PushID(i);
        if (i > 0)
            ImGui::SameLine(0.0f, spacing);
        changed |= dragScalar("", dataType, static_cast<char*>(data) + size * i, speed, minValue, maxValue, format, flags);
        ImGui::PopID();
        ImGui::PopItemWidth();
    }
    ImGui::PopID();

    const char* labelEnd = ImGui::FindRenderedTextEnd(label);
    if (label != labelEnd) {
        ImGui::SameLine(0.0f, spacing);
        ImGui::TextUnformatted(label, labelEnd);
    }
    ImGui::EndGroup();
    return changed;
}

bool UIUtils::dragFloat(const char* label, float* value, float speed, float minValue, float maxValue, const char* format, ImGuiSliderFlags flags, float inset) {
    return dragScalar(label, ImGuiDataType_Float, value, speed, &minValue, &maxValue, format, flags, inset);
}

bool UIUtils::dragFloat2(const char* label, float value[2], float speed, float minValue, float maxValue, const char* format, ImGuiSliderFlags flags) {
    return dragScalarN(label, ImGuiDataType_Float, value, 2, speed, &minValue, &maxValue, format, flags);
}

bool UIUtils::dragFloat3(const char* label, float value[3], float speed, float minValue, float maxValue, const char* format, ImGuiSliderFlags flags) {
    return dragScalarN(label, ImGuiDataType_Float, value, 3, speed, &minValue, &maxValue, format, flags);
}

bool UIUtils::dragFloat4(const char* label, float value[4], float speed, float minValue, float maxValue, const char* format, ImGuiSliderFlags flags) {
    return dragScalarN(label, ImGuiDataType_Float, value, 4, speed, &minValue, &maxValue, format, flags);
}

bool UIUtils::dragInt(const char* label, int* value, float speed, int minValue, int maxValue, const char* format, ImGuiSliderFlags flags) {
    return dragScalar(label, ImGuiDataType_S32, value, speed, &minValue, &maxValue, format, flags);
}

bool UIUtils::dragInt2(const char* label, int value[2], float speed, int minValue, int maxValue, const char* format, ImGuiSliderFlags flags) {
    return dragScalarN(label, ImGuiDataType_S32, value, 2, speed, &minValue, &maxValue, format, flags);
}

// ImGui's own pair, each end limited by the other
bool UIUtils::dragFloatRange2(const char* label, float* currentMin, float* currentMax, float speed, float minValue, float maxValue, const char* format, const char* formatMax, ImGuiSliderFlags flags) {
    if (ImGui::GetCurrentWindow()->SkipItems)
        return false;

    const bool unbounded = minValue >= maxValue;
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;

    ImGui::PushID(label);
    ImGui::BeginGroup();
    ImGui::PushMultiItemsWidths(2, ImGui::CalcItemWidth());

    float low = unbounded ? -FLT_MAX : minValue;
    float high = unbounded ? *currentMax : std::min(maxValue, *currentMax);
    bool changed = dragFloat("##min", currentMin, speed, low, high, format, flags | ((low == high) ? ImGuiSliderFlags_ReadOnly : 0));
    ImGui::PopItemWidth();
    ImGui::SameLine(0.0f, spacing);

    low = unbounded ? *currentMin : std::max(minValue, *currentMin);
    high = unbounded ? FLT_MAX : maxValue;
    changed |= dragFloat("##max", currentMax, speed, low, high, formatMax ? formatMax : format, flags | ((low == high) ? ImGuiSliderFlags_ReadOnly : 0));
    ImGui::PopItemWidth();
    ImGui::SameLine(0.0f, spacing);

    ImGui::TextUnformatted(label, ImGui::FindRenderedTextEnd(label));
    ImGui::EndGroup();
    ImGui::PopID();
    return changed;
}

bool UIUtils::sliderScalar(const char* label, ImGuiDataType dataType, void* data, const void* minValue, const void* maxValue, const char* format, ImGuiSliderFlags flags) {
    // Sliders clamp typed values only with ClampOnInput
    const bool clamp = (flags & ImGuiSliderFlags_ClampOnInput) != 0;
    const NumberField field = numberField(dragFieldId(label, flags), true, dataType, data, format, clamp ? minValue : nullptr, clamp ? maxValue : nullptr);
    // Slides round to every decimal, log sliders map with them
    const bool exact = isSliding(field.id) || (flags & ImGuiSliderFlags_Logarithmic);
    const std::string shown = exact ? field.format : trimmedFormat(field.format, dataType, data);
    bool changed = ImGui::SliderScalar(label, dataType, data, minValue, maxValue, shown.c_str(), exact ? flags : flags | ImGuiSliderFlags_NoRoundToFormat);
    // A click with no hover frame before it rounds here
    if (changed && !exact && isSliding(field.id) && !(flags & ImGuiSliderFlags_NoRoundToFormat)) {
        roundToFormat(dataType, data, field.format);
        changed = memcmp(data, &field.before, ImGui::DataTypeGetInfo(dataType)->Size) != 0;
    }
    return finishFields(&field, 1, changed);
}

bool UIUtils::sliderFloat(const char* label, float* value, float minValue, float maxValue, const char* format, ImGuiSliderFlags flags) {
    return sliderScalar(label, ImGuiDataType_Float, value, &minValue, &maxValue, format, flags);
}

bool UIUtils::sliderInt(const char* label, int* value, int minValue, int maxValue, const char* format, ImGuiSliderFlags flags) {
    return sliderScalar(label, ImGuiDataType_S32, value, &minValue, &maxValue, format, flags);
}

void UIUtils::toolbarSameLine(const char* label, float spacing) {
    toolbarSameLine(ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f, spacing);
}

void UIUtils::toolbarSameLine(float width, float spacing) {
    ImGui::SameLine(0.0f, spacing);
    if (ImGui::GetContentRegionAvail().x < width) ImGui::NewLine();
}

int UIUtils::maskGrid(const char* id, int count, uint32_t lit, uint32_t any, const char* help, float trailing) {
    int clicked = -1;
    int hovered = -1;

    ImGui::PushID(id);
    ImGui::PushFont(ImGui::GetFont(), ImGui::GetFontSize() * 0.8f);
    const float spacing = 1.0f;
    const ImVec2 size(ImGui::CalcTextSize("20").x + 4.0f, ImGui::GetFontSize() + 4.0f);
    // two rows when they fit, else four
    const int perRow = (ImGui::GetContentRegionAvail().x - trailing >= size.x * (count / 2) + spacing * (count / 2 - 1)) ? count / 2 : count / 4;
    const ImVec4 dimmed = ImLerp(ImGui::GetStyle().Colors[ImGuiCol_Button], Theme::Colors::ButtonActivated, 0.5f);

    // the reset button's baseline would make the first row taller
    ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset = 0.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(spacing, spacing));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
    for (int cell = 0; cell < count; cell++) {
        if (cell % perRow != 0)
            ImGui::SameLine();
        const bool colored = (any >> cell) & 1;
        if (colored)
            ImGui::PushStyleColor(ImGuiCol_Button, ((lit >> cell) & 1) ? Theme::Colors::ButtonActivated : dimmed);
        if (ImGui::Button(std::to_string(cell + 1).c_str(), size))
            clicked = cell;
        if (colored)
            ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
            hovered = cell;
    }
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
    ImGui::PopID();

    if (hovered >= 0 && ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        if (count == 16)
            ImGui::Text("Category %d: 0x%04X", hovered + 1, 1u << hovered);
        else
            ImGui::Text("Layer %d", hovered + 1);
        ImGui::TextDisabled("%s", help);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    return clicked;
}

bool UIUtils::cancelButton(const char* label, const ImVec2& size, bool whileTyping) {
    const bool clicked = ImGui::Button(label, size);

    // Escape closes an open combo first, which is gone by now
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID popupId = ImGui::GetID("##popupAbove");
    const bool popupWasOpen = storage->GetBool(popupId);
    const bool popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    storage->SetBool(popupId, popupOpen);

    if (popupOpen || popupWasOpen || ImGui::IsWindowAppearing()) return clicked;
    if (!whileTyping && ImGui::GetCurrentContext()->ActiveIdPreviousFrame != 0) return clicked;
    return clicked || (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Escape, false));
}

bool UIUtils::inputScalar(const char* label, ImGuiDataType dataType, void* data, const void* step, const void* stepFast, const char* format, ImGuiInputTextFlags flags) {
    const NumberField field = numberField(inputFieldId(label, step != nullptr, flags), false, dataType, data, format);
    const bool changed = ImGui::InputScalar(label, dataType, data, step, stepFast, trimmedFormat(field.format, dataType, data).c_str(), flags);
    if (!applyTypedMath(field))
        return changed;

    // A step button click ends the typing, but ImGui stepped from its own parse
    if (step) {
        ImGui::PushID(label);
        const ImGuiID activeId = ImGui::GetActiveID();
        const char op = (activeId == ImGui::GetID("+")) ? '+' : (activeId == ImGui::GetID("-")) ? '-' : 0;
        ImGui::PopID();
        if (op)
            ImGui::DataTypeApplyOp(dataType, op, data, data, (ImGui::GetIO().KeyCtrl && stepFast) ? stepFast : step);
    }
    return memcmp(data, &field.before, ImGui::DataTypeGetInfo(dataType)->Size) != 0;
}

bool UIUtils::inputFloat(const char* label, float* value, float step, float stepFast, const char* format, ImGuiInputTextFlags flags) {
    return inputScalar(label, ImGuiDataType_Float, value, step > 0.0f ? &step : nullptr, stepFast > 0.0f ? &stepFast : nullptr, format, flags);
}

bool UIUtils::inputInt(const char* label, int* value, int step, int stepFast, ImGuiInputTextFlags flags) {
    const char* format = (flags & ImGuiInputTextFlags_CharsHexadecimal) ? "%08X" : "%d";
    return inputScalar(label, ImGuiDataType_S32, value, step > 0 ? &step : nullptr, stepFast > 0 ? &stepFast : nullptr, format, flags);
}

bool UIUtils::inputInt3(const char* label, int value[3], ImGuiInputTextFlags flags) {
    NumberField fields[3];
    ImGui::PushID(label);
    for (int i = 0; i < 3; i++) {
        ImGui::PushID(i);
        fields[i] = numberField(inputFieldId("", false, flags), false, ImGuiDataType_S32, &value[i], "%d");
        ImGui::PopID();
    }
    ImGui::PopID();

    const bool changed = ImGui::InputInt3(label, value, flags);
    return finishFields(fields, 3, changed);
}

}

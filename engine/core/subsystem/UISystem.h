// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef UISYSTEM_H
#define UISYSTEM_H

#include "SubSystem.h"
#include "System.h"
#include "Engine.h"

#include <climits>
#include <map>
#include <vector>

#include "component/UILayoutComponent.h"
#include "component/UIContainerComponent.h"
#include "component/TextComponent.h"
#include "component/ImageComponent.h"
#include "component/UIComponent.h"
#include "component/ButtonComponent.h"
#include "component/PanelComponent.h"
#include "component/ScrollbarComponent.h"
#include "component/ScrollViewComponent.h"
#include "component/ProgressbarComponent.h"
#include "component/PolygonComponent.h"
#include "component/TextEditComponent.h"
#include "component/Transform.h"
#include "component/CameraComponent.h"
#include "util/TextLayout.h"

namespace doriax{

    class DORIAX_API UISystem : public SubSystem {

    private:

        // what the mouse or a finger does
        struct Pointer{
            Entity hovered = NULL_ENTITY;
            Entity pressed = NULL_ENTITY;
            Entity draggedView = NULL_ENTITY; // scroll view it holds
            std::string pressedLink;
            Vector2 downPos = Vector2(-1, -1);
            Vector2 lastPos = Vector2(-1, -1);
            Vector2 panelSizeAcc; // to add accumulation from float to int
            bool dragging = false;
            bool internalGesture = false; // gesture captured by a built-in widget (panel move/resize, scrollbar)

            void letGo();
        };

        std::string eventId;
        std::map<int, Pointer> pointers; // by finger, MOUSE_POINTER is the mouse
        Entity lastUIFromClick;
        Entity textEditSelecting;
        Entity selectedText; // keys copy its selection
        Vector2 hoverPos;
        unsigned int hoverUpdates; // left until what the wheel moved is under the mouse
        Entity hoveredLinkText; // text whose hoveredLink is under the pointer
        TextLink hoveredLink; // as it was entered
        Entity hintText; // text whose hint is under the pointer
        int hoveredHint;
        std::string hint;
        double hintTime; // left until its box shows
        Entity hintBox;
        double lastClickTime; // monotonic wall-clock seconds (Engine::getSystemTime)

        bool navigating; // focus moved by keys or a gamepad, drawn until the pointer moves
        Entity navigationFocus; // the button keys and gamepads move from, if any
        Entity submitButton; // held down by the submit key or gamepad button
        unsigned int focusRequest; // counts setFocus calls, so a nested one stops the outer

        int anchorReferenceWidth;
        int anchorReferenceHeight;

        bool pendingImages; // an image waited for its texture in the last update
        bool unloadedImages; // one of them had nothing to draw yet

        // of the text being built, kept for their memory
        std::vector<TextQuad> textQuads;
        std::vector<int> boxSizes; // of the container in layout
        std::vector<float> boxStretches;
        std::vector<float> textVertices;

        uint32_t pendingHighSurrogate; // first half of a character past U+FFFF

        void createOrUpdateUiComponent(UILayoutComponent& layout, Entity entity, Signature signature);
        void calculateUIAABB(UIComponent& ui);

        //Image
        bool createImagePatches(Entity entity, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout);

        // Text
        std::string getFontId(const TextComponent& text) const;
        std::string getFontTextureId(const TextComponent& text) const;
        bool isFontAtlasStale(const TextComponent& text) const;
        void syncFontAtlas(TextComponent& text, UIComponent& ui);
        bool loadFontAtlas(TextComponent& text, UIComponent& ui, UILayoutComponent& layout);
        // false while one of its images is loading
        bool loadTextImages(TextComponent& text, std::vector<TextLayout::Image>& images);
        bool createText(TextComponent& text, UIComponent& ui, UILayoutComponent& layout);
        void writeTextBuffers(TextComponent& text, UIComponent& ui);

        //Button
        bool isButtonHighlighted(const ButtonComponent& button, const UIComponent& ui) const;
        // the texture and the frame of its state, an empty frame for the one of the image
        std::pair<const Texture&, const SpriteFrameData&> getButtonLook(const ButtonComponent& button, const UIComponent& ui) const;
        SpriteFrameData getShownFrame(Entity entity, const ImageComponent& img, const UIComponent& ui) const;
        void applyButtonVisual(Entity entity, ButtonComponent& button, UIComponent& ui, bool transition);
        void refreshButtonVisual(Entity entity);
        void updateButtonTransition(double dt, Entity entity, ButtonComponent& button, UIComponent& ui);
        void updateButton(Entity entity, ButtonComponent& button, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout);

        //Panel
        void updatePanel(Entity entity, PanelComponent& panel, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout);
        // the one that resizes it at a point in its units
        PanelEdge getPanelEdge(const PanelComponent& panel, const UILayoutComponent& layout, const Vector2& point) const;

        //Scrollbar
        void updateScrollbar(ScrollbarComponent& scrollbar, UILayoutComponent& layout);

        //ScrollView
        // where its content shows, without the bars
        Rect getScrollArea(Entity entity);
        void updateScrollView(double dt, Entity entity);
        void fitScrollBars(Entity entity, const ScrollViewComponent& view, Vector2 contentSize);
        void updateScrollViewBar(const ScrollViewComponent& view, Entity bar, float areaSize, float contentSize, float scroll, float maxScroll);
        // the element, or the nearest view around it
        Entity getScrollView(Entity entity) const;
        // the view around the element that can go this way
        Entity findScrollView(Entity entity, Vector2 offset) const;
        bool startScrollDrag(Pointer& pointer, Vector2 offset);
        void scrollDrag(const Pointer& pointer, Vector2 pointerDiff);
        // the one that drags the view, or NULL
        const Pointer* getViewPointer(Entity view) const;
        void updatePointerHover(Pointer& pointer, float x, float y, CursorType& cursor);
        void setHovered(Pointer& pointer, Entity entity, float x, float y);
        bool isInsideScrollViews(Entity entity, float x, float y);

        //Progressbar
        void updateProgressbar(Entity entity, ProgressbarComponent& progressbar, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout);

        //TextEdit
        void updateTextEdit(Entity entity, TextEditComponent& textedit, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout);
        void blinkCursorTextEdit(double dt, TextEditComponent& textedit, UIComponent& ui);
        bool handleTextEditCharInput(TextEditComponent& textedit, TextComponent& text, UIComponent& ui, uint32_t codepoint);
        bool handleTextEditKeyDown(TextEditComponent& textedit, TextComponent& text, UIComponent& ui, int key, bool repeat, int mods);
        void setTextEditCursorFromLocalX(TextEditComponent& textedit, TextComponent& text, ImageComponent& img, float localX, bool extendSelection);
        bool textEditHasSelection(const TextEditComponent& textedit) const;
        int textEditSelectionStart(const TextEditComponent& textedit) const;
        int textEditSelectionEnd(const TextEditComponent& textedit) const;
        void textEditClampCursor(TextEditComponent& textedit, size_t numCodepoints) const;
        void textEditSelectionRects(const TextComponent& text, int start, int end, std::vector<Rect>& rects) const;
        //one caret stop to the left or right on screen, not in the string
        int textEditVisualStep(const TextComponent& text, int cursorIndex, int direction) const;
        float textEditCursorPixelX(const TextComponent& text, int cursorIndex) const;
        int textEditFindCursorIndexFromX(const TextComponent& text, float x) const;
        std::string textEditMaskText(const std::string& text, char maskChar) const;
        void textEditDeleteSelection(TextEditComponent& textedit, TextComponent& text);
        // over the selection, cut to what still fits
        bool textEditInsert(TextEditComponent& textedit, TextComponent& text, std::string inserted);
        void textEditCopySelection(const TextEditComponent& textedit, const TextComponent& text) const;
        void textEditResetBlink(TextEditComponent& textedit) const;
        Entity getTypingTextEdit();
        TextEditComponent* findTextEditForTextChild(Entity textEntity) const;

        //UI Polygon
        void createUIPolygon(PolygonComponent& polygon, UIComponent& ui, UILayoutComponent& layout);

        // True when the entity is alive and still usable as a UI event target
        bool isLiveUIEntity(Entity entity) const;
        bool isLiveUIEntity(Entity entity, Signature signature) const;
        // Reads the current flags, visibleInHierarchy is only refreshed by RenderSystem::update
        bool isVisibleInHierarchy(const Transform& transform) const;
        // and on a layer of the scene's camera, for input
        bool isVisibleToCamera(const Transform& transform) const;

        void setNavigating(bool navigating);
        void changeFocus(Entity entity, bool focused);
        void hideVirtualKeyboard();
        Rect getImageClipRect(Entity image, const ImageComponent& img);
        // bounds on the canvas, cut by the images above it
        Rect getVisibleRect(Entity entity);
        Rect getButtonVisibleRect(Entity entity);
        std::vector<std::pair<Entity, Vector2>> getNavigationTargets();
        bool isNavigationTarget(Entity entity);
        bool hasNavigationFocus() const;
        bool releaseSubmit(bool click);

        bool isPressedByOther(Entity entity, const Pointer& pointer) const;
        void pointerDownOnUI(Pointer& pointer, Entity entity, float x, float y, unsigned int request);
        void pointerMoveOnUI(Pointer& pointer, Entity entity, float x, float y, Vector2 pointerDiff, CursorType& cursor);
        bool releasePointer(Pointer& pointer, float x, float y, bool click);
        void applyScrollbarPointerPosition(Entity entity, float x, float y);

        static Rect transformRectToWorldAxisAligned(const Rect& rect, const Matrix4& matrix);
        Entity findNearestLayoutParent(Entity startParent) const;
        Vector3 mapLayoutPointToParentLocalSpace(float posX, float posY, Entity layoutParent, Entity targetParent) const;
        Vector3 mapParentLocalPointToLayoutSpace(float posX, float posY, Entity layoutParent, Entity sourceParent) const;
        void convertLayoutSpaceToLocalParentSpace(Entity transformParent, Entity layoutParent, float& posX, float& posY) const;
        void convertLocalParentSpaceToLayoutSpace(Entity transformParent, Entity layoutParent, float& posX, float& posY) const;

        AnchorPreset getAnchorPreset(Entity entity, const UILayoutComponent& layout, const Transform& transform) const;
        void applyAnchorPreset(UILayoutComponent& layout, AnchorPreset preset);
        bool isStretched(Entity entity, const UILayoutComponent& layout, bool horizontal);
        // from its first baseline, as a layout is
        Vector2 getTextPoint(Entity entity, const TextComponent& text, float x, float y) const;
        // index of the link or hint at the pointer, negative for none
        // where the reveal of a text ends, or the text itself
        size_t getRevealedEnd(const TextComponent& text) const;
        int getTextAreaAt(Entity entity, const std::vector<TextArea> TextLayout::* areas, float x, float y);
        int getLinkAt(Entity entity, float x, float y);
        void setHoveredLink(Entity entity, int link);
        int getHintAt(Entity entity, float x, float y);
        void setHoveredHint(Entity entity, int index);
        void showHint();
        void hideHint();
        bool isOverSelectable(Entity entity, float x, float y);
        int getCaretAt(Entity entity, float x, float y);
        // a drag that leaves a scroll view moves it
        void scrollSelection(double dt);
        bool copySelection();
        // not cut by a panel or a scroll view
        bool isPointerInView(Entity entity, float x, float y);
        // an image takes the pointer in its rect, a text only on its links
        bool isPointerOver(Entity entity, Signature signature, float x, float y);

        void changeFlipY(UIComponent& ui, CameraComponent& camera);

        void destroyText(TextComponent& text);
        void destroyButton(ButtonComponent& button);

        bool isEntityChild(Entity child, Entity parent) const;

    public:

        // no platform has a finger with this id
        static constexpr int MOUSE_POINTER = INT_MIN;

        // An anchored element's offset is measured in its nearest layout parent's space,
        // its position in its own parent's space
        Vector2 parentToLayoutSpace(Entity entity, const Vector2& point) const;
        Vector2 layoutToParentSpace(Entity entity, const Vector2& point) const;

        UISystem(Scene* scene);
        virtual ~UISystem();

        Rect getAnchorReferenceRect(const UILayoutComponent& layout, const Transform& transform, bool worldPosition);

        void setAnchorReferenceSize(int width, int height);
        void clearAnchorReferenceSize();
        int getAnchorReferenceWidth() const;
        int getAnchorReferenceHeight() const;

        bool isTextEditFocused();
        // focused and still visible and enabled, so it keeps the arrows and the submit keys
        bool isTextEditTyping();
        // that field and its text up to the caret, NULL_ENTITY when there is none
        Entity getTypedText(std::wstring& typed);
        bool hasNavigationTargets();

        // an image is still waiting for its texture to build its geometry
        bool hasPendingImages() const;
        bool hasUnloadedImages() const;

        Vector2 getTextMinSize(TextComponent& text);

        // space the visible bars take from the content
        Vector2 getScrollBarsSize(const ScrollViewComponent& view) const;
        // scrolls every view around the element until it shows
        void scrollIntoView(Entity entity);

        // a range to select, equal numbers for none
        void selectText(Entity entity, int anchor, int end);
        std::string getSelectedText(Entity entity) const;

        void resetButtonStates();
        // lets go of what every pointer holds without a click
        void cancelPointers();
        // forgets what the pointers are over and hold, without events
        void resetPointer();

        // the focus that keys and gamepads move, NULL_ENTITY clears it
        void setFocus(Entity entity);
        // until the next key or gamepad press, like a mouse move
        void hideFocus();

        bool eventOnCharInput(wchar_t input);
        bool eventOnKeyDown(int key, bool repeat, int mods);
        // pointer is the finger, each one holds and releases its own element
        bool eventOnPointerDown(float x, float y, int pointer = MOUSE_POINTER);
        bool eventOnPointerUp(float x, float y, int pointer = MOUSE_POINTER);
        bool eventOnPointerMove(float x, float y, int pointer = MOUSE_POINTER);
        void eventOnPointerLeave(int pointer = MOUSE_POINTER);
        // lets go of what a finger holds without a click
        void eventOnPointerCancel(int pointer);
        bool eventOnPointerScroll(float x, float y, float xoffset, float yoffset);
        bool eventOnNavigate(NavigationDirection direction);
        bool eventOnSubmitDown();
        bool eventOnSubmitUp();
        // lets go of the button without a click
        bool eventOnSubmitCancel();

        // basic UIs
        bool createOrUpdatePolygon(PolygonComponent& polygon, UIComponent& ui, UILayoutComponent& layout);
        bool createOrUpdateImage(Entity entity, ImageComponent& img, UIComponent& ui, UILayoutComponent& layout);
        bool createOrUpdateText(TextComponent& text, UIComponent& ui, UILayoutComponent& layout);

        // advanced UIs
        void createButtonObjects(Entity entity, ButtonComponent& button);
        void createPanelObjects(Entity entity, PanelComponent& panel);
        void createScrollbarObjects(Entity entity, ScrollbarComponent& scrollbar);
        void createScrollViewObjects(Entity entity, ScrollViewComponent& view);
        void createProgressbarObjects(Entity entity, ProgressbarComponent& progressbar);
        void createTextEditObjects(Entity entity, TextEditComponent& textedit);

        void load() override;
        void draw() override;
        void destroy() override;
        void update(double dt) override;

        void onComponentRemoved(Entity entity, ComponentId componentId) override;
    };

}

#endif //UISYSTEM_H
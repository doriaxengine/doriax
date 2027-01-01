// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Catalog.h"

#include "Stream.h"

#include <cctype>

namespace {

    using namespace doriax;
    using namespace doriax::editor;

    using FastDefGetter = void* (*)();
    using FastRefGetter = void* (*)(void*);

    struct FastPropertyDescriptor {
        const char* name;
        PropertyType type;
        uint64_t updateFlags;
        FastDefGetter getDef;
        FastRefGetter getRef;
    };

    using FastResolverFn = PropertyData (*)(void*, const std::string&);
    using FastEnumerateFn = void (*)(void*, std::map<std::string, PropertyData>&);
    using FastFindComponentFn = void* (*)(EntityRegistry*, Entity);

    struct FastComponentResolver {
        ComponentType component;
        FastFindComponentFn findComponent;
        FastResolverFn resolve;
        FastEnumerateFn enumerate;
    };

    void* nullPropertyPtr() {
        return nullptr;
    }

    // growing a list moves its slots: grow it before taking their addresses
    template<typename List>
    void reachSlots(List& list, unsigned int count) {
        if (count > 0) list[count - 1];
    }

    template<typename Component>
    Component& getDefaultComponent() {
        static Component component{};
        return component;
    }

    template<typename Component, typename Member, Member Component::*MemberPtr>
    void* getMemberDef() {
        return &(getDefaultComponent<Component>().*MemberPtr);
    }

    template<typename Component, typename Member, Member Component::*MemberPtr>
    void* getMemberRef(void* comp) {
        return &(static_cast<Component*>(comp)->*MemberPtr);
    }

    template<typename Component, typename Member, Member Component::*MemberPtr>
    constexpr FastPropertyDescriptor makeFastProperty(const char* name, PropertyType type, uint64_t updateFlags) {
        return {name, type, updateFlags, &getMemberDef<Component, Member, MemberPtr>, &getMemberRef<Component, Member, MemberPtr>};
    }

    template<typename Component, typename Member, Member Component::*MemberPtr>
    constexpr FastPropertyDescriptor makeFastPropertyNoDefault(const char* name, PropertyType type, uint64_t updateFlags) {
        return {name, type, updateFlags, &nullPropertyPtr, &getMemberRef<Component, Member, MemberPtr>};
    }

    // the rich part of a text, made when a property asks it
    template<typename Member, Member TextRichData::*MemberPtr>
    void* getTextRichDef() {
        static TextRichData defaults;
        return &(defaults.*MemberPtr);
    }

    template<typename Member, Member TextRichData::*MemberPtr>
    void* getTextRichRef(void* comp) {
        return &(static_cast<TextComponent*>(comp)->rich.edit().*MemberPtr);
    }

    // the frame an image or a state of a button shows
    template<typename Component, SpriteFrameData Component::*FramePtr, typename Member, Member SpriteFrameData::*MemberPtr>
    void* getFrameDef() {
        return &(getDefaultComponent<Component>().*FramePtr.*MemberPtr);
    }

    template<typename Component, SpriteFrameData Component::*FramePtr, typename Member, Member SpriteFrameData::*MemberPtr>
    void* getFrameRef(void* comp) {
        return &(static_cast<Component*>(comp)->*FramePtr.*MemberPtr);
    }

    constexpr FastPropertyDescriptor makeCustomProperty(const char* name, PropertyType type, uint64_t updateFlags, FastDefGetter getDef, FastRefGetter getRef) {
        return {name, type, updateFlags, getDef, getRef};
    }

    template<typename Component, size_t N>
    PropertyData resolveDirectProperties(Component* comp, const std::string& propertyName, const FastPropertyDescriptor (&descriptors)[N]) {
        if (!comp) {
            return PropertyData();
        }

        for (const FastPropertyDescriptor& descriptor : descriptors) {
            if (propertyName == descriptor.name) {
                return {
                    descriptor.type,
                    descriptor.updateFlags,
                    descriptor.getDef ? descriptor.getDef() : nullptr,
                    descriptor.getRef ? descriptor.getRef(comp) : nullptr
                };
            }
        }

        return PropertyData();
    }

    template<size_t N>
    void enumerateFromDescriptors(void* comp, std::map<std::string, PropertyData>& ps,
                                  const FastPropertyDescriptor (&descriptors)[N]) {
        for (const auto& desc : descriptors) {
            ps[desc.name] = {
                desc.type,
                desc.updateFlags,
                desc.getDef ? desc.getDef() : nullptr,
                (comp && desc.getRef) ? desc.getRef(comp) : nullptr
            };
        }
    }

    template<typename Component>
    void* findComponentPtr(EntityRegistry* registry, Entity entity) {
        return registry->findComponent<Component>(entity);
    }

    bool parseIndex(const std::string& text, size_t& pos, size_t& value) {
        if (pos >= text.size() || !std::isdigit(static_cast<unsigned char>(text[pos]))) {
            return false;
        }

        size_t parsedValue = 0;
        while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
            parsedValue = parsedValue * 10 + static_cast<size_t>(text[pos] - '0');
            pos++;
        }

        value = parsedValue;
        return true;
    }

    // Submesh properties the model loaders rewrite, and the bit that keeps an edit across a
    // reload. textureRect is absent on purpose: no loader touches it.
    struct SubmeshOverrideField {
        const char* name;
        uint32_t fields;
    };

    const SubmeshOverrideField submeshOverrideFields[] = {
        {"material", SubmeshOverride_Material},
        {"material.name", SubmeshOverride_MaterialName},
        {"material.shader", SubmeshOverride_Shader},
        {"material.shaderUniforms", SubmeshOverride_ShaderUniforms},
        {"material.shaderTextures", SubmeshOverride_ShaderTextures},
        {"material.baseColorFactor", SubmeshOverride_BaseColorFactor},
        {"material.metallicFactor", SubmeshOverride_MetallicFactor},
        {"material.roughnessFactor", SubmeshOverride_RoughnessFactor},
        {"material.alphaCutoff", SubmeshOverride_AlphaCutoff},
        {"material.foliageTransmission", SubmeshOverride_FoliageTransmission},
        {"material.alphaMode", SubmeshOverride_AlphaMode},
        {"material.emissiveFactor", SubmeshOverride_EmissiveFactor},
        {"material.baseColorTexture", SubmeshOverride_BaseColorTexture},
        {"material.emissiveTexture", SubmeshOverride_EmissiveTexture},
        {"material.metallicRoughnessTexture", SubmeshOverride_MetallicRoughnessTexture},
        {"material.occlusionTexture", SubmeshOverride_OcclusionTexture},
        {"material.normalTexture", SubmeshOverride_NormalTexture},
        {"faceCulling", SubmeshOverride_FaceCulling},
        {"textureShadow", SubmeshOverride_TextureShadow},
        {"primitiveType", SubmeshOverride_PrimitiveType}
    };

    // Splits "submeshes[N].<field>" into the submesh it addresses and the override bits it writes.
    bool parseSubmeshOverrideProperty(const std::string& propertyName, size_t& submeshIndex, uint32_t& fields) {
        if (propertyName.compare(0, 10, "submeshes[") != 0) {
            return false;
        }

        size_t pos = 10;
        if (!parseIndex(propertyName, pos, submeshIndex) || (pos + 1) >= propertyName.size() ||
                propertyName[pos] != ']' || propertyName[pos + 1] != '.') {
            return false;
        }

        // shaderTextures[name] is one field
        const std::string field = propertyName.substr(pos + 2, propertyName.find('[', pos + 2) - pos - 2);
        for (const auto& entry : submeshOverrideFields) {
            if (field == entry.name) {
                fields = entry.fields;
                return true;
            }
        }

        return false;
    }

    // shaderTextures[name] of a component, an empty entry until it is set
    PropertyData resolveShaderTexture(ShaderTextureValues& textures, const std::string& propertyName) {
        static Texture defTexture;
        if (propertyName.compare(0, 15, "shaderTextures[") != 0 || propertyName.back() != ']')
            return PropertyData();

        const std::string name = propertyName.substr(15, propertyName.size() - 16);
        for (auto& texture : textures) {
            if (texture.first == name)
                return {PropertyType::Texture, UpdateFlags_Shader_Reload, (void*)&defTexture, (void*)&texture.second};
        }
        textures.push_back({name, Texture()});
        return {PropertyType::Texture, UpdateFlags_Shader_Reload, (void*)&defTexture, (void*)&textures.back().second};
    }

    void enumerateShaderTextures(ShaderTextureValues* textures, std::map<std::string, PropertyData>& ps) {
        static Texture defTexture;
        if (!textures)
            return;
        for (auto& texture : *textures)
            ps["shaderTextures[" + texture.first + "]"] = {PropertyType::Texture, UpdateFlags_Shader_Reload, (void*)&defTexture, (void*)&texture.second};
    }

    void* getLightShadowNearRef(void* comp) {
        return &static_cast<LightComponent*>(comp)->shadowCameraNearFar.x;
    }

    void* getLightShadowFarRef(void* comp) {
        return &static_cast<LightComponent*>(comp)->shadowCameraNearFar.y;
    }

    static const FastPropertyDescriptor kTransformProperties[] = {
        makeFastProperty<Transform, Vector3, &Transform::position>("position", PropertyType::Vector3, UpdateFlags_Transform | UpdateFlags_Layout_Anchors),
        makeFastProperty<Transform, Quaternion, &Transform::rotation>("rotation", PropertyType::Quat, UpdateFlags_Transform),
        makeFastProperty<Transform, Vector3, &Transform::scale>("scale", PropertyType::Vector3, UpdateFlags_Transform | UpdateFlags_Body2D | UpdateFlags_Body3D),
        makeFastProperty<Transform, bool, &Transform::visible>("visible", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<Transform, uint32_t, &Transform::layers>("layers", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<Transform, bool, &Transform::billboard>("billboard", PropertyType::Bool, UpdateFlags_Transform),
        makeFastProperty<Transform, bool, &Transform::fakeBillboard>("fakeBillboard", PropertyType::Bool, UpdateFlags_Transform),
        makeFastProperty<Transform, bool, &Transform::cylindricalBillboard>("cylindricalBillboard", PropertyType::Bool, UpdateFlags_Transform),
        makeFastProperty<Transform, Quaternion, &Transform::billboardRotation>("billboardRotation", PropertyType::Quat, UpdateFlags_Transform),
    };

    static const FastPropertyDescriptor kUIProperties[] = {
        makeFastProperty<UIComponent, Vector4, &UIComponent::color>("color", PropertyType::Vector4, UpdateFlags_None),
        makeFastProperty<UIComponent, Texture, &UIComponent::texture>("texture", PropertyType::Texture, UpdateFlags_UI_Texture),
        makeFastProperty<UIComponent, std::string, &UIComponent::shader>("shader", PropertyType::String, UpdateFlags_Shader_Reload),
        makeFastProperty<UIComponent, ShaderUniformValues, &UIComponent::shaderUniforms>("shaderUniforms", PropertyType::Custom, UpdateFlags_Shader_Uniforms),
    };

    static const FastPropertyDescriptor kUILayoutProperties[] = {
        makeFastPropertyNoDefault<UILayoutComponent, unsigned int, &UILayoutComponent::width>("width", PropertyType::UInt, UpdateFlags_Layout_Sizes | UpdateFlags_Layout_Anchors),
        makeFastPropertyNoDefault<UILayoutComponent, unsigned int, &UILayoutComponent::height>("height", PropertyType::UInt, UpdateFlags_Layout_Sizes | UpdateFlags_Layout_Anchors),
        makeFastProperty<UILayoutComponent, float, &UILayoutComponent::anchorPointLeft>("anchorPointLeft", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, float, &UILayoutComponent::anchorPointTop>("anchorPointTop", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, float, &UILayoutComponent::anchorPointRight>("anchorPointRight", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, float, &UILayoutComponent::anchorPointBottom>("anchorPointBottom", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, int, &UILayoutComponent::anchorOffsetLeft>("anchorOffsetLeft", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, int, &UILayoutComponent::anchorOffsetTop>("anchorOffsetTop", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, int, &UILayoutComponent::anchorOffsetRight>("anchorOffsetRight", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, int, &UILayoutComponent::anchorOffsetBottom>("anchorOffsetBottom", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, Vector2, &UILayoutComponent::positionOffset>("positionOffset", PropertyType::Vector2, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, Vector2, &UILayoutComponent::pivot>("pivot", PropertyType::Vector2, UpdateFlags_Transform),
        makeFastProperty<UILayoutComponent, AnchorPreset, &UILayoutComponent::anchorPreset>("anchorPreset", PropertyType::Enum, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, bool, &UILayoutComponent::usingAnchors>("usingAnchors", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, bool, &UILayoutComponent::safeArea>("safeArea", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, bool, &UILayoutComponent::ignoreScissor>("ignoreScissor", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, bool, &UILayoutComponent::ignoreEvents>("ignoreEvents", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<UILayoutComponent, bool, &UILayoutComponent::expand>("expand", PropertyType::Bool, UpdateFlags_Layout_Sizes),
        makeFastProperty<UILayoutComponent, float, &UILayoutComponent::stretch>("stretch", PropertyType::Float, UpdateFlags_Layout_Sizes),
    };

    static const FastPropertyDescriptor kImageProperties[] = {
        makeFastProperty<ImageComponent, unsigned int, &ImageComponent::patchMarginLeft>("patchMarginLeft", PropertyType::UInt, UpdateFlags_Image_Patches),
        makeFastProperty<ImageComponent, unsigned int, &ImageComponent::patchMarginRight>("patchMarginRight", PropertyType::UInt, UpdateFlags_Image_Patches),
        makeFastProperty<ImageComponent, unsigned int, &ImageComponent::patchMarginTop>("patchMarginTop", PropertyType::UInt, UpdateFlags_Image_Patches),
        makeFastProperty<ImageComponent, unsigned int, &ImageComponent::patchMarginBottom>("patchMarginBottom", PropertyType::UInt, UpdateFlags_Image_Patches),
        makeFastProperty<ImageComponent, float, &ImageComponent::patchScale>("patchScale", PropertyType::Float, UpdateFlags_Image_Patches),
        makeFastProperty<ImageComponent, float, &ImageComponent::textureScaleFactor>("textureScaleFactor", PropertyType::Float, UpdateFlags_Image_Patches),
        makeCustomProperty("frame.name", PropertyType::String, UpdateFlags_Image_Patches, &getFrameDef<ImageComponent, &ImageComponent::frame, std::string, &SpriteFrameData::name>, &getFrameRef<ImageComponent, &ImageComponent::frame, std::string, &SpriteFrameData::name>),
        makeCustomProperty("frame.rect", PropertyType::Vector4, UpdateFlags_Image_Patches, &getFrameDef<ImageComponent, &ImageComponent::frame, Rect, &SpriteFrameData::rect>, &getFrameRef<ImageComponent, &ImageComponent::frame, Rect, &SpriteFrameData::rect>),
        makeCustomProperty("frame.region", PropertyType::Vector4, UpdateFlags_Image_Patches, &getFrameDef<ImageComponent, &ImageComponent::frame, Rect, &SpriteFrameData::region>, &getFrameRef<ImageComponent, &ImageComponent::frame, Rect, &SpriteFrameData::region>),
        makeFastProperty<ImageComponent, std::vector<SpriteFrameData>, &ImageComponent::frames>("frames", PropertyType::Custom, UpdateFlags_None),
        makeFastProperty<ImageComponent, float, &ImageComponent::fillAmount>("fillAmount", PropertyType::Float, UpdateFlags_Image_Patches),
        makeFastProperty<ImageComponent, ImageFillDirection, &ImageComponent::fillDirection>("fillDirection", PropertyType::Enum, UpdateFlags_Image_Patches),
    };

    static const FastPropertyDescriptor kButtonProperties[] = {
        makeFastProperty<ButtonComponent, Entity, &ButtonComponent::label>("label", PropertyType::Entity, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, Texture, &ButtonComponent::textureNormal>("textureNormal", PropertyType::Texture, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, Texture, &ButtonComponent::textureHovered>("textureHovered", PropertyType::Texture, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, Texture, &ButtonComponent::texturePressed>("texturePressed", PropertyType::Texture, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, Texture, &ButtonComponent::textureDisabled>("textureDisabled", PropertyType::Texture, UpdateFlags_Button),
        makeCustomProperty("frameHovered.name", PropertyType::String, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::frameHovered, std::string, &SpriteFrameData::name>, &getFrameRef<ButtonComponent, &ButtonComponent::frameHovered, std::string, &SpriteFrameData::name>),
        makeCustomProperty("frameHovered.rect", PropertyType::Vector4, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::frameHovered, Rect, &SpriteFrameData::rect>, &getFrameRef<ButtonComponent, &ButtonComponent::frameHovered, Rect, &SpriteFrameData::rect>),
        makeCustomProperty("frameHovered.region", PropertyType::Vector4, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::frameHovered, Rect, &SpriteFrameData::region>, &getFrameRef<ButtonComponent, &ButtonComponent::frameHovered, Rect, &SpriteFrameData::region>),
        makeCustomProperty("framePressed.name", PropertyType::String, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::framePressed, std::string, &SpriteFrameData::name>, &getFrameRef<ButtonComponent, &ButtonComponent::framePressed, std::string, &SpriteFrameData::name>),
        makeCustomProperty("framePressed.rect", PropertyType::Vector4, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::framePressed, Rect, &SpriteFrameData::rect>, &getFrameRef<ButtonComponent, &ButtonComponent::framePressed, Rect, &SpriteFrameData::rect>),
        makeCustomProperty("framePressed.region", PropertyType::Vector4, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::framePressed, Rect, &SpriteFrameData::region>, &getFrameRef<ButtonComponent, &ButtonComponent::framePressed, Rect, &SpriteFrameData::region>),
        makeCustomProperty("frameDisabled.name", PropertyType::String, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::frameDisabled, std::string, &SpriteFrameData::name>, &getFrameRef<ButtonComponent, &ButtonComponent::frameDisabled, std::string, &SpriteFrameData::name>),
        makeCustomProperty("frameDisabled.rect", PropertyType::Vector4, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::frameDisabled, Rect, &SpriteFrameData::rect>, &getFrameRef<ButtonComponent, &ButtonComponent::frameDisabled, Rect, &SpriteFrameData::rect>),
        makeCustomProperty("frameDisabled.region", PropertyType::Vector4, UpdateFlags_Button, &getFrameDef<ButtonComponent, &ButtonComponent::frameDisabled, Rect, &SpriteFrameData::region>, &getFrameRef<ButtonComponent, &ButtonComponent::frameDisabled, Rect, &SpriteFrameData::region>),
        makeFastProperty<ButtonComponent, Vector4, &ButtonComponent::colorNormal>("colorNormal", PropertyType::Vector4, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, Vector4, &ButtonComponent::colorHovered>("colorHovered", PropertyType::Vector4, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, Vector4, &ButtonComponent::colorPressed>("colorPressed", PropertyType::Vector4, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, Vector4, &ButtonComponent::colorDisabled>("colorDisabled", PropertyType::Vector4, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, float, &ButtonComponent::scaleHovered>("scaleHovered", PropertyType::Float, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, float, &ButtonComponent::scalePressed>("scalePressed", PropertyType::Float, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, float, &ButtonComponent::transitionTime>("transitionTime", PropertyType::Float, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, bool, &ButtonComponent::disabled>("disabled", PropertyType::Bool, UpdateFlags_Button),
        makeFastProperty<ButtonComponent, bool, &ButtonComponent::focusable>("focusable", PropertyType::Bool, UpdateFlags_Button),
    };

    static const FastPropertyDescriptor kScrollbarProperties[] = {
        makeFastProperty<ScrollbarComponent, Entity, &ScrollbarComponent::bar>("bar", PropertyType::Entity, UpdateFlags_Scrollbar),
        makeFastProperty<ScrollbarComponent, ScrollbarType, &ScrollbarComponent::type>("type", PropertyType::Enum, UpdateFlags_Scrollbar),
        makeFastProperty<ScrollbarComponent, float, &ScrollbarComponent::barSize>("barSize", PropertyType::Float, UpdateFlags_Scrollbar),
        makeFastProperty<ScrollbarComponent, float, &ScrollbarComponent::step>("step", PropertyType::Float, UpdateFlags_Scrollbar),
        makeFastProperty<ScrollbarComponent, int, &ScrollbarComponent::barMarginLeft>("barMarginLeft", PropertyType::Int, UpdateFlags_Scrollbar),
        makeFastProperty<ScrollbarComponent, int, &ScrollbarComponent::barMarginRight>("barMarginRight", PropertyType::Int, UpdateFlags_Scrollbar),
        makeFastProperty<ScrollbarComponent, int, &ScrollbarComponent::barMarginTop>("barMarginTop", PropertyType::Int, UpdateFlags_Scrollbar),
        makeFastProperty<ScrollbarComponent, int, &ScrollbarComponent::barMarginBottom>("barMarginBottom", PropertyType::Int, UpdateFlags_Scrollbar),
    };

    static const FastPropertyDescriptor kScrollViewProperties[] = {
        makeFastProperty<ScrollViewComponent, Entity, &ScrollViewComponent::verticalBar>("verticalBar", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, Entity, &ScrollViewComponent::horizontalBar>("horizontalBar", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, bool, &ScrollViewComponent::scrollVertical>("scrollVertical", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, bool, &ScrollViewComponent::scrollHorizontal>("scrollHorizontal", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, Vector2, &ScrollViewComponent::scroll>("scroll", PropertyType::Vector2, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, float, &ScrollViewComponent::wheelStep>("wheelStep", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, bool, &ScrollViewComponent::dragScroll>("dragScroll", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, bool, &ScrollViewComponent::autoHideBars>("autoHideBars", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<ScrollViewComponent, bool, &ScrollViewComponent::followEnd>("followEnd", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kProgressbarProperties[] = {
        makeFastProperty<ProgressbarComponent, Entity, &ProgressbarComponent::fill>("fill", PropertyType::Entity, UpdateFlags_Progressbar),
        makeFastProperty<ProgressbarComponent, ProgressbarType, &ProgressbarComponent::type>("type", PropertyType::Enum, UpdateFlags_Progressbar),
        makeFastProperty<ProgressbarComponent, ProgressbarFillMode, &ProgressbarComponent::fillMode>("fillMode", PropertyType::Enum, UpdateFlags_Progressbar),
        makeFastProperty<ProgressbarComponent, float, &ProgressbarComponent::value>("value", PropertyType::Float, UpdateFlags_Progressbar),
        makeFastProperty<ProgressbarComponent, int, &ProgressbarComponent::fillMarginLeft>("fillMarginLeft", PropertyType::Int, UpdateFlags_Progressbar),
        makeFastProperty<ProgressbarComponent, int, &ProgressbarComponent::fillMarginRight>("fillMarginRight", PropertyType::Int, UpdateFlags_Progressbar),
        makeFastProperty<ProgressbarComponent, int, &ProgressbarComponent::fillMarginTop>("fillMarginTop", PropertyType::Int, UpdateFlags_Progressbar),
        makeFastProperty<ProgressbarComponent, int, &ProgressbarComponent::fillMarginBottom>("fillMarginBottom", PropertyType::Int, UpdateFlags_Progressbar),
    };

    static const FastPropertyDescriptor kPanelProperties[] = {
        makeFastProperty<PanelComponent, Entity, &PanelComponent::headerimage>("headerimage", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<PanelComponent, Entity, &PanelComponent::headercontainer>("headercontainer", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<PanelComponent, Entity, &PanelComponent::headertext>("headertext", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<PanelComponent, AnchorPreset, &PanelComponent::titleAnchorPreset>("titleAnchorPreset", PropertyType::Enum, UpdateFlags_None),
        makeFastProperty<PanelComponent, unsigned int, &PanelComponent::minWidth>("minWidth", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<PanelComponent, unsigned int, &PanelComponent::minHeight>("minHeight", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<PanelComponent, int, &PanelComponent::headerMarginLeft>("headerMarginLeft", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<PanelComponent, int, &PanelComponent::headerMarginTop>("headerMarginTop", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<PanelComponent, int, &PanelComponent::headerMarginRight>("headerMarginRight", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<PanelComponent, int, &PanelComponent::headerMarginBottom>("headerMarginBottom", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<PanelComponent, bool, &PanelComponent::defaultHeaderMargin>("defaultHeaderMargin", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<PanelComponent, int, &PanelComponent::resizeMargin>("resizeMargin", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<PanelComponent, bool, &PanelComponent::canMove>("canMove", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<PanelComponent, bool, &PanelComponent::canResize>("canResize", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<PanelComponent, bool, &PanelComponent::canBringToFront>("canBringToFront", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kTextEditProperties[] = {
        makeFastProperty<TextEditComponent, Entity, &TextEditComponent::text>("text", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<TextEditComponent, Entity, &TextEditComponent::selection>("selection", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<TextEditComponent, Entity, &TextEditComponent::cursor>("cursor", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<TextEditComponent, float, &TextEditComponent::cursorBlink>("cursorBlink", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<TextEditComponent, float, &TextEditComponent::cursorWidth>("cursorWidth", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<TextEditComponent, Vector4, &TextEditComponent::cursorColor>("cursorColor", PropertyType::Vector4, UpdateFlags_None),
        makeFastProperty<TextEditComponent, Vector4, &TextEditComponent::selectionColor>("selectionColor", PropertyType::Vector4, UpdateFlags_None),
        makeFastProperty<TextEditComponent, Vector4, &TextEditComponent::placeholderColor>("placeholderColor", PropertyType::Vector4, UpdateFlags_None),
        makeFastProperty<TextEditComponent, std::string, &TextEditComponent::placeholder>("placeholder", PropertyType::String, UpdateFlags_None),
        makeFastProperty<TextEditComponent, int, &TextEditComponent::cursorIndex>("cursorIndex", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<TextEditComponent, int, &TextEditComponent::selectionAnchor>("selectionAnchor", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<TextEditComponent, bool, &TextEditComponent::disabled>("disabled", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<TextEditComponent, bool, &TextEditComponent::password>("password", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kSpriteTopProperties[] = {
        makeFastPropertyNoDefault<SpriteComponent, unsigned int, &SpriteComponent::width>("width", PropertyType::UInt, UpdateFlags_Sprite),
        makeFastPropertyNoDefault<SpriteComponent, unsigned int, &SpriteComponent::height>("height", PropertyType::UInt, UpdateFlags_Sprite),
        makeFastProperty<SpriteComponent, PivotPreset, &SpriteComponent::pivotPreset>("pivotPreset", PropertyType::Enum, UpdateFlags_Sprite),
        makeFastProperty<SpriteComponent, Vector2, &SpriteComponent::pivot>("pivot", PropertyType::Vector2, UpdateFlags_Sprite),
        makeFastProperty<SpriteComponent, float, &SpriteComponent::textureScaleFactor>("textureScaleFactor", PropertyType::Float, UpdateFlags_Sprite),
        makeFastProperty<SpriteComponent, bool, &SpriteComponent::automaticFlipY>("automaticFlipY", PropertyType::Bool, UpdateFlags_Sprite),
        makeFastProperty<SpriteComponent, bool, &SpriteComponent::flipY>("flipY", PropertyType::Bool, UpdateFlags_Sprite),
        makeFastProperty<SpriteComponent, Rect, &SpriteComponent::frameRegion>("frameRegion", PropertyType::Vector4, UpdateFlags_Sprite),
    };

    static const FastPropertyDescriptor kTilemapTopProperties[] = {
        makeFastPropertyNoDefault<TilemapComponent, unsigned int, &TilemapComponent::width>("width", PropertyType::UInt, UpdateFlags_Tilemap),
        makeFastPropertyNoDefault<TilemapComponent, unsigned int, &TilemapComponent::height>("height", PropertyType::UInt, UpdateFlags_Tilemap),
        makeFastProperty<TilemapComponent, bool, &TilemapComponent::automaticFlipY>("automaticFlipY", PropertyType::Bool, UpdateFlags_Tilemap),
        makeFastProperty<TilemapComponent, bool, &TilemapComponent::flipY>("flipY", PropertyType::Bool, UpdateFlags_Tilemap),
        makeFastProperty<TilemapComponent, float, &TilemapComponent::textureScaleFactor>("textureScaleFactor", PropertyType::Float, UpdateFlags_Tilemap),
        makeFastProperty<TilemapComponent, unsigned int, &TilemapComponent::reserveTiles>("reserveTiles", PropertyType::UInt, UpdateFlags_Tilemap),
    };

    static const FastPropertyDescriptor kMeshPolygonTopProperties[] = {
        makeFastProperty<MeshPolygonComponent, bool, &MeshPolygonComponent::automaticFlipY>("automaticFlipY", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshPolygonComponent, bool, &MeshPolygonComponent::flipY>("flipY", PropertyType::Bool, UpdateFlags_Mesh_Reload),
    };

    static const FastPropertyDescriptor kTerrainProperties[] = {
        makeFastProperty<TerrainComponent, Texture, &TerrainComponent::heightMap>("heightMap", PropertyType::Texture, UpdateFlags_Terrain | UpdateFlags_Terrain_Texture | UpdateFlags_Terrain_Foliage),
        makeFastProperty<TerrainComponent, Texture, &TerrainComponent::materialMap>("materialMap", PropertyType::Texture, UpdateFlags_Terrain_Texture),
        makeFastProperty<TerrainComponent, bool, &TerrainComponent::materialIndexMode>("materialIndexMode", PropertyType::Bool, UpdateFlags_Terrain_Texture),
        makeFastProperty<TerrainComponent, bool, &TerrainComponent::autoSetRanges>("autoSetRanges", PropertyType::Bool, UpdateFlags_Terrain),
        makeFastProperty<TerrainComponent, Vector2, &TerrainComponent::offset>("offset", PropertyType::Vector2, UpdateFlags_None),
        makeFastProperty<TerrainComponent, float, &TerrainComponent::terrainSize>("terrainSize", PropertyType::Float, UpdateFlags_Terrain | UpdateFlags_Terrain_Foliage),
        makeFastProperty<TerrainComponent, float, &TerrainComponent::maxHeight>("maxHeight", PropertyType::Float, UpdateFlags_Terrain | UpdateFlags_Terrain_Foliage),
        makeFastProperty<TerrainComponent, float, &TerrainComponent::resolution>("resolution", PropertyType::Float, UpdateFlags_Terrain | UpdateFlags_Mesh_Reload),
        makeFastProperty<TerrainComponent, float, &TerrainComponent::textureBaseTiles>("textureBaseTiles", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<TerrainComponent, float, &TerrainComponent::textureDetailTiles>("textureDetailTiles", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<TerrainComponent, float, &TerrainComponent::baseBlendHeight>("baseBlendHeight", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<TerrainComponent, int, &TerrainComponent::rootGridSize>("rootGridSize", PropertyType::Int, UpdateFlags_Terrain | UpdateFlags_Mesh_Reload),
        makeFastProperty<TerrainComponent, int, &TerrainComponent::levels>("levels", PropertyType::Int, UpdateFlags_Terrain | UpdateFlags_Mesh_Reload),
    };

    static const FastPropertyDescriptor kActionProperties[] = {
        makeFastPropertyNoDefault<ActionComponent, ActionState, &ActionComponent::state>("state", PropertyType::Enum, UpdateFlags_None),
        makeFastProperty<ActionComponent, float, &ActionComponent::speed>("speed", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<ActionComponent, float, &ActionComponent::startOffset>("startOffset", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<ActionComponent, bool, &ActionComponent::randomStart>("randomStart", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<ActionComponent, Entity, &ActionComponent::target>("target", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<ActionComponent, bool, &ActionComponent::ownedTarget>("ownedTarget", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kTimedActionProperties[] = {
        makeFastProperty<TimedActionComponent, float, &TimedActionComponent::duration>("duration", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<TimedActionComponent, bool, &TimedActionComponent::loop>("loop", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<TimedActionComponent, bool, &TimedActionComponent::pingPong>("pingPong", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<TimedActionComponent, Ease, &TimedActionComponent::function>("function", PropertyType::Ease, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kPositionActionProperties[] = {
        makeFastPropertyNoDefault<PositionActionComponent, Vector3, &PositionActionComponent::endPosition>("endPosition", PropertyType::Vector3, UpdateFlags_None),
        makeFastPropertyNoDefault<PositionActionComponent, Vector3, &PositionActionComponent::startPosition>("startPosition", PropertyType::Vector3, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kRotationActionProperties[] = {
        makeFastPropertyNoDefault<RotationActionComponent, Quaternion, &RotationActionComponent::endRotation>("endRotation", PropertyType::Quat, UpdateFlags_None),
        makeFastPropertyNoDefault<RotationActionComponent, Quaternion, &RotationActionComponent::startRotation>("startRotation", PropertyType::Quat, UpdateFlags_None),
        makeFastProperty<RotationActionComponent, bool, &RotationActionComponent::shortestPath>("shortestPath", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<RotationActionComponent, bool, &RotationActionComponent::spin>("spin", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<RotationActionComponent, Vector3, &RotationActionComponent::axis>("axis", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<RotationActionComponent, float, &RotationActionComponent::angle>("angle", PropertyType::Float, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kScaleActionProperties[] = {
        makeFastPropertyNoDefault<ScaleActionComponent, Vector3, &ScaleActionComponent::endScale>("endScale", PropertyType::Vector3, UpdateFlags_None),
        makeFastPropertyNoDefault<ScaleActionComponent, Vector3, &ScaleActionComponent::startScale>("startScale", PropertyType::Vector3, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kColorActionProperties[] = {
        makeFastPropertyNoDefault<ColorActionComponent, Vector3, &ColorActionComponent::endColor>("endColor", PropertyType::Vector3, UpdateFlags_None),
        makeFastPropertyNoDefault<ColorActionComponent, Vector3, &ColorActionComponent::startColor>("startColor", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<ColorActionComponent, bool, &ColorActionComponent::useSRGB>("useSRGB", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kAlphaActionProperties[] = {
        makeFastPropertyNoDefault<AlphaActionComponent, float, &AlphaActionComponent::endAlpha>("endAlpha", PropertyType::Float, UpdateFlags_None),
        makeFastPropertyNoDefault<AlphaActionComponent, float, &AlphaActionComponent::startAlpha>("startAlpha", PropertyType::Float, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kBundleProperties[] = {
        makeFastProperty<BundleComponent, std::string, &BundleComponent::name>("name", PropertyType::String, UpdateFlags_None),
        makeFastProperty<BundleComponent, std::string, &BundleComponent::path>("path", PropertyType::String, UpdateFlags_None),
        makeFastProperty<BundleComponent, bool, &BundleComponent::onDemand>("onDemand", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kBoneProperties[] = {
        makeFastPropertyNoDefault<BoneComponent, Entity, &BoneComponent::model>("model", PropertyType::Entity, UpdateFlags_None),
        makeFastPropertyNoDefault<BoneComponent, int, &BoneComponent::index>("index", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<BoneComponent, Vector3, &BoneComponent::bindPosition>("bindPosition", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<BoneComponent, Quaternion, &BoneComponent::bindRotation>("bindRotation", PropertyType::Quat, UpdateFlags_None),
        makeFastProperty<BoneComponent, Vector3, &BoneComponent::bindScale>("bindScale", PropertyType::Vector3, UpdateFlags_None),
    };

    // the palette itself is rewritten by the animation every frame; another bone count needs its
    // GPU buffer made again, which the mesh reload does
    static const FastPropertyDescriptor kSkinProperties[] = {
        makeFastPropertyNoDefault<SkinComponent, unsigned int, &SkinComponent::numBones>("numBones", PropertyType::UInt, UpdateFlags_Mesh_Reload),
    };

    static const FastPropertyDescriptor kKeyframeTracksProperties[] = {
        makeFastPropertyNoDefault<KeyframeTracksComponent, int, &KeyframeTracksComponent::index>("index", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<KeyframeTracksComponent, float, &KeyframeTracksComponent::interpolation>("interpolation", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<KeyframeTracksComponent, bool, &KeyframeTracksComponent::loop>("loop", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<KeyframeTracksComponent, bool, &KeyframeTracksComponent::relative>("relative", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kSpriteAnimationProperties[] = {
        makeFastProperty<SpriteAnimationComponent, bool, &SpriteAnimationComponent::loop>("loop", PropertyType::Bool, UpdateFlags_None),
        makeFastPropertyNoDefault<SpriteAnimationComponent, unsigned int, &SpriteAnimationComponent::framesSize>("framesSize", PropertyType::UInt, UpdateFlags_None),
        makeFastPropertyNoDefault<SpriteAnimationComponent, unsigned int, &SpriteAnimationComponent::framesTimeSize>("framesTimeSize", PropertyType::UInt, UpdateFlags_None),
        makeFastPropertyNoDefault<SpriteAnimationComponent, int, &SpriteAnimationComponent::frameIndex>("frameIndex", PropertyType::Int, UpdateFlags_Sprite),
        makeFastPropertyNoDefault<SpriteAnimationComponent, int, &SpriteAnimationComponent::frameTimeIndex>("frameTimeIndex", PropertyType::Int, UpdateFlags_None),
        makeFastPropertyNoDefault<SpriteAnimationComponent, float, &SpriteAnimationComponent::spriteFrameCount>("spriteFrameCount", PropertyType::Float, UpdateFlags_Sprite),
    };

    static const FastPropertyDescriptor kAnimationProperties[] = {
        makeFastProperty<AnimationComponent, bool, &AnimationComponent::loop>("loop", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<AnimationComponent, float, &AnimationComponent::duration>("duration", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<AnimationComponent, bool, &AnimationComponent::ownedActions>("ownedActions", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<AnimationComponent, float, &AnimationComponent::defaultFadeTime>("defaultFadeTime", PropertyType::Float, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kLightProperties[] = {
        makeFastPropertyNoDefault<LightComponent, LightType, &LightComponent::type>("type", PropertyType::Enum, UpdateFlags_LightShadowMap | UpdateFlags_LightShadowCamera | UpdateFlags_Scene_Mesh_Reload),
        makeFastProperty<LightComponent, Vector3, &LightComponent::direction>("direction", PropertyType::Vector3, UpdateFlags_Transform),
        makeFastProperty<LightComponent, bool, &LightComponent::shadows>("shadows", PropertyType::Bool, UpdateFlags_LightShadowCamera | UpdateFlags_Scene_Mesh_Reload),
        makeFastProperty<LightComponent, float, &LightComponent::intensity>("intensity", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<LightComponent, float, &LightComponent::range>("range", PropertyType::Float, UpdateFlags_LightShadowCamera),
        makeFastProperty<LightComponent, Vector3, &LightComponent::color>("color", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<LightComponent, float, &LightComponent::innerConeCos>("innerConeCos", PropertyType::Float, UpdateFlags_LightShadowCamera),
        makeFastProperty<LightComponent, float, &LightComponent::outerConeCos>("outerConeCos", PropertyType::Float, UpdateFlags_LightShadowCamera),
        makeFastProperty<LightComponent, Texture, &LightComponent::spotMask>("spotMask", PropertyType::Texture, UpdateFlags_LightShadowCamera),
        makeFastProperty<LightComponent, float, &LightComponent::shadowBias>("shadowBias", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<LightComponent, float, &LightComponent::shadowNormalBias>("shadowNormalBias", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<LightComponent, unsigned int, &LightComponent::mapResolution>("mapResolution", PropertyType::UInt, UpdateFlags_LightShadowMap | UpdateFlags_Scene_Mesh_Reload),
        makeFastProperty<LightComponent, bool, &LightComponent::automaticShadowCamera>("automaticShadowCamera", PropertyType::Bool, UpdateFlags_LightShadowCamera),
        makeCustomProperty("shadowCameraNear", PropertyType::Float, UpdateFlags_LightShadowCamera, &nullPropertyPtr, &getLightShadowNearRef),
        makeCustomProperty("shadowCameraFar", PropertyType::Float, UpdateFlags_LightShadowCamera, &nullPropertyPtr, &getLightShadowFarRef),
        makeFastProperty<LightComponent, unsigned int, &LightComponent::numShadowCascades>("numShadowCascades", PropertyType::UInt, UpdateFlags_LightShadowCamera | UpdateFlags_Scene_Mesh_Reload),
        makeFastProperty<LightComponent, bool, &LightComponent::shadowCascadeBlend>("shadowCascadeBlend", PropertyType::Bool, UpdateFlags_LightShadowCamera),
    };

    static const FastPropertyDescriptor kLight2DProperties[] = {
        makeFastProperty<Light2DComponent, Vector3, &Light2DComponent::color>("color", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<Light2DComponent, float, &Light2DComponent::intensity>("intensity", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Light2DComponent, float, &Light2DComponent::range>("range", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Light2DComponent, float, &Light2DComponent::falloff>("falloff", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Light2DComponent, float, &Light2DComponent::height>("height", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Light2DComponent, bool, &Light2DComponent::shadows>("shadows", PropertyType::Bool, UpdateFlags_Scene_Mesh_Reload),
        makeFastProperty<Light2DComponent, float, &Light2DComponent::shadowBias>("shadowBias", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Light2DComponent, float, &Light2DComponent::shadowSoftness>("shadowSoftness", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Light2DComponent, unsigned int, &Light2DComponent::mapResolution>("mapResolution", PropertyType::UInt, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kOccluder2DProperties[] = {
        makeFastProperty<Occluder2DComponent, Occluder2DShape, &Occluder2DComponent::shape>("shape", PropertyType::Enum, UpdateFlags_None),
        makeFastProperty<Occluder2DComponent, bool, &Occluder2DComponent::closed>("closed", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<Occluder2DComponent, bool, &Occluder2DComponent::enabled>("enabled", PropertyType::Bool, UpdateFlags_None),
        makeFastPropertyNoDefault<Occluder2DComponent, std::vector<Vector2>, &Occluder2DComponent::points>("points", PropertyType::Custom, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kFogProperties[] = {
        makeFastProperty<FogComponent, FogType, &FogComponent::type>("type", PropertyType::Enum, UpdateFlags_None),
        makeFastProperty<FogComponent, Vector3, &FogComponent::color>("color", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::density>("density", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::linearStart>("linearStart", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::linearEnd>("linearEnd", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::skyBlend>("skyBlend", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, bool, &FogComponent::heightEnabled>("heightEnabled", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::baseHeight>("baseHeight", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::heightFalloff>("heightFalloff", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, bool, &FogComponent::volumetricEnabled>("volumetricEnabled", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<FogComponent, bool, &FogComponent::volumetricTemporal>("volumetricTemporal", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::volumetricDistance>("volumetricDistance", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, float, &FogComponent::volumetricAnisotropy>("volumetricAnisotropy", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<FogComponent, FogQuality, &FogComponent::volumetricQuality>("volumetricQuality", PropertyType::Enum, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kMirrorProperties[] = {
        makeFastProperty<MirrorComponent, Vector3, &MirrorComponent::normal>("normal", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<MirrorComponent, uint32_t, &MirrorComponent::cullMask>("cullMask", PropertyType::UInt, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kNetworkProperties[] = {
        makeFastProperty<NetworkComponent, bool, &NetworkComponent::syncPosition>("syncPosition", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<NetworkComponent, bool, &NetworkComponent::syncRotation>("syncRotation", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<NetworkComponent, bool, &NetworkComponent::syncScale>("syncScale", PropertyType::Bool, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kReflectionProbeProperties[] = {
        makeFastProperty<ReflectionProbeComponent, ReflectionProbeMode, &ReflectionProbeComponent::mode>("mode", PropertyType::Enum, UpdateFlags_Reflection_Probe_Capture),
        makeFastProperty<ReflectionProbeComponent, ReflectionProbeUpdateMode, &ReflectionProbeComponent::updateMode>("updateMode", PropertyType::Enum, UpdateFlags_Reflection_Probe_Sampling),
        makeFastProperty<ReflectionProbeComponent, Vector3, &ReflectionProbeComponent::boxOffset>("boxOffset", PropertyType::Vector3, UpdateFlags_Reflection_Probe_Sampling),
        makeFastProperty<ReflectionProbeComponent, Vector3, &ReflectionProbeComponent::boxSize>("boxSize", PropertyType::Vector3, UpdateFlags_Reflection_Probe_Sampling),
        makeFastProperty<ReflectionProbeComponent, float, &ReflectionProbeComponent::blendDistance>("blendDistance", PropertyType::Float, UpdateFlags_Reflection_Probe_Sampling),
        makeFastProperty<ReflectionProbeComponent, float, &ReflectionProbeComponent::intensity>("intensity", PropertyType::Float, UpdateFlags_Reflection_Probe_Sampling),
        makeFastProperty<ReflectionProbeComponent, int, &ReflectionProbeComponent::priority>("priority", PropertyType::Int, UpdateFlags_Reflection_Probe_Sampling),
        makeFastProperty<ReflectionProbeComponent, unsigned int, &ReflectionProbeComponent::resolution>("resolution", PropertyType::UInt, UpdateFlags_Reflection_Probe_Capture),
        makeFastProperty<ReflectionProbeComponent, float, &ReflectionProbeComponent::nearClip>("nearClip", PropertyType::Float, UpdateFlags_Reflection_Probe_Capture),
        makeFastProperty<ReflectionProbeComponent, float, &ReflectionProbeComponent::farClip>("farClip", PropertyType::Float, UpdateFlags_Reflection_Probe_Capture),
        makeFastProperty<ReflectionProbeComponent, float, &ReflectionProbeComponent::updateInterval>("updateInterval", PropertyType::Float, UpdateFlags_Reflection_Probe_Sampling),
        makeFastProperty<ReflectionProbeComponent, bool, &ReflectionProbeComponent::includeSky>("includeSky", PropertyType::Bool, UpdateFlags_Reflection_Probe_Capture),
        makeFastProperty<ReflectionProbeComponent, Texture, &ReflectionProbeComponent::texture>("texture", PropertyType::Texture, UpdateFlags_Reflection_Probe_Capture),
    };

    static const FastPropertyDescriptor kCameraProperties[] = {
        makeFastProperty<CameraComponent, CameraType, &CameraComponent::type>("type", PropertyType::Enum, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, Vector3, &CameraComponent::target>("target", PropertyType::Vector3, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, Vector3, &CameraComponent::up>("up", PropertyType::Vector3, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::leftClip>("left", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::rightClip>("right", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::bottomClip>("bottom", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::topClip>("top", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::yfov>("yfov", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::aspect>("aspect", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::nearClip>("near", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, float, &CameraComponent::farClip>("far", PropertyType::Float, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, bool, &CameraComponent::renderToTexture>("renderToTexture", PropertyType::Bool, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, bool, &CameraComponent::transparentSort>("transparentSort", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<CameraComponent, bool, &CameraComponent::depthTest>("depthTest", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<CameraComponent, uint32_t, &CameraComponent::cullMask>("cullMask", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<CameraComponent, bool, &CameraComponent::snapToPixel>("snapToPixel", PropertyType::Bool, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, bool, &CameraComponent::snapTransformsToPixel>("snapTransformsToPixel", PropertyType::Bool, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, bool, &CameraComponent::snapVerticesToPixel>("snapVerticesToPixel", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<CameraComponent, bool, &CameraComponent::useTarget>("useTarget", PropertyType::Bool, UpdateFlags_Camera),
        makeFastProperty<CameraComponent, bool, &CameraComponent::autoResize>("autoResize", PropertyType::Bool, UpdateFlags_Camera),
        // framebuffer settings are applied by RenderSystem::update (no update flag needed)
        makeFastProperty<CameraComponent, unsigned int, &CameraComponent::framebufferWidth>("framebufferWidth", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<CameraComponent, unsigned int, &CameraComponent::framebufferHeight>("framebufferHeight", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<CameraComponent, TextureFilter, &CameraComponent::framebufferFilter>("framebufferFilter", PropertyType::Enum, UpdateFlags_None),
        // view shader parameters are read every frame
        makeFastProperty<CameraComponent, ShaderUniformValues, &CameraComponent::shaderParameters>("shaderParameters", PropertyType::Custom, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kSoundProperties[] = {
        makeFastProperty<SoundComponent, SoundState, &SoundComponent::state>("state", PropertyType::Enum, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, std::string, &SoundComponent::filename>("filename", PropertyType::String, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, bool, &SoundComponent::streaming>("streaming", PropertyType::Bool, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, bool, &SoundComponent::enableClocked>("enableClocked", PropertyType::Bool, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, double, &SoundComponent::volume>("volume", PropertyType::Double, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, float, &SoundComponent::speed>("speed", PropertyType::Float, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, float, &SoundComponent::pan>("pan", PropertyType::Float, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, bool, &SoundComponent::looping>("looping", PropertyType::Bool, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, double, &SoundComponent::loopingPoint>("loopingPoint", PropertyType::Double, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, bool, &SoundComponent::protectVoice>("protectVoice", PropertyType::Bool, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, bool, &SoundComponent::inaudibleBehaviorMustTick>("inaudibleBehaviorMustTick", PropertyType::Bool, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, bool, &SoundComponent::inaudibleBehaviorKill>("inaudibleBehaviorKill", PropertyType::Bool, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, float, &SoundComponent::minDistance>("minDistance", PropertyType::Float, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, float, &SoundComponent::maxDistance>("maxDistance", PropertyType::Float, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, SoundAttenuation, &SoundComponent::attenuationModel>("attenuationModel", PropertyType::Enum, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, float, &SoundComponent::attenuationRolloffFactor>("attenuationRolloffFactor", PropertyType::Float, UpdateFlags_Sound),
        makeFastProperty<SoundComponent, float, &SoundComponent::dopplerFactor>("dopplerFactor", PropertyType::Float, UpdateFlags_Sound),
        makeFastPropertyNoDefault<SoundComponent, double, &SoundComponent::length>("length", PropertyType::Double, UpdateFlags_None),
        makeFastPropertyNoDefault<SoundComponent, double, &SoundComponent::playingTime>("playingTime", PropertyType::Double, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kWaterProperties[] = {
        makeFastProperty<WaterComponent, Vector2, &WaterComponent::size>("size", PropertyType::Vector2, UpdateFlags_Water),
        makeFastProperty<WaterComponent, unsigned int, &WaterComponent::subdivisions>("subdivisions", PropertyType::UInt, UpdateFlags_Water),
        makeFastProperty<WaterComponent, bool, &WaterComponent::adaptiveGrid>("adaptiveGrid", PropertyType::Bool, UpdateFlags_Water),
        makeFastProperty<WaterComponent, Vector3, &WaterComponent::shallowColor>("shallowColor", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<WaterComponent, Vector3, &WaterComponent::deepColor>("deepColor", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::depthFade>("depthFade", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, WaterWaveType, &WaterComponent::waveType>("waveType", PropertyType::Enum, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::waveHeight>("waveHeight", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::waveLength>("waveLength", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::maxWaveLength>("maxWaveLength", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::waveSpeed>("waveSpeed", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::waveDirection>("waveDirection", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::waveSteepness>("waveSteepness", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::waveSpread>("waveSpread", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, unsigned int, &WaterComponent::waveResolution>("waveResolution", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::surfHeight>("surfHeight", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::surfPeriod>("surfPeriod", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, uint32_t, &WaterComponent::groundMask>("groundMask", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<WaterComponent, Texture, &WaterComponent::normalTexture>("normalTexture", PropertyType::Texture, UpdateFlags_Water_Texture),
        makeFastProperty<WaterComponent, float, &WaterComponent::normalScale>("normalScale", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::normalStrength>("normalStrength", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::rippleSpeed>("rippleSpeed", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::reflectivity>("reflectivity", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::specularIntensity>("specularIntensity", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::roughness>("roughness", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, Vector3, &WaterComponent::foamColor>("foamColor", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<WaterComponent, Texture, &WaterComponent::foamTexture>("foamTexture", PropertyType::Texture, UpdateFlags_Water_Texture),
        makeFastProperty<WaterComponent, float, &WaterComponent::foamScale>("foamScale", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::shoreFoam>("shoreFoam", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::crestFoam>("crestFoam", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, bool, &WaterComponent::receiveShadows>("receiveShadows", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<WaterComponent, bool, &WaterComponent::depthEffects>("depthEffects", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<WaterComponent, bool, &WaterComponent::planarReflection>("planarReflection", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<WaterComponent, uint32_t, &WaterComponent::reflectionCullMask>("reflectionCullMask", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::reflectionDistortion>("reflectionDistortion", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, bool, &WaterComponent::refraction>("refraction", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::refractionDistortion>("refractionDistortion", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::caustics>("caustics", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::causticsScale>("causticsScale", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, bool, &WaterComponent::underwater>("underwater", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<WaterComponent, bool, &WaterComponent::buoyancy>("buoyancy", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::buoyancyDepth>("buoyancyDepth", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::wakeArea>("wakeArea", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, float, &WaterComponent::wakeFade>("wakeFade", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterComponent, std::string, &WaterComponent::shader>("shader", PropertyType::String, UpdateFlags_Shader_Reload),
        makeFastProperty<WaterComponent, ShaderUniformValues, &WaterComponent::shaderUniforms>("shaderUniforms", PropertyType::Custom, UpdateFlags_Shader_Uniforms),
    };

    static const FastPropertyDescriptor kWaterExclusionProperties[] = {
        makeFastProperty<WaterExclusionComponent, WaterExclusionShape, &WaterExclusionComponent::shape>("shape", PropertyType::Enum, UpdateFlags_None),
        makeFastProperty<WaterExclusionComponent, Vector3, &WaterExclusionComponent::center>("center", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<WaterExclusionComponent, Vector3, &WaterExclusionComponent::size>("size", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<WaterExclusionComponent, float, &WaterExclusionComponent::wakeFoam>("wakeFoam", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<WaterExclusionComponent, float, &WaterExclusionComponent::wakeWaves>("wakeWaves", PropertyType::Float, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kSkyProperties[] = {
        makeFastProperty<SkyComponent, Texture, &SkyComponent::texture>("texture", PropertyType::Texture, UpdateFlags_Sky_Texture),
        makeFastProperty<SkyComponent, Vector4, &SkyComponent::color>("color", PropertyType::Vector4, UpdateFlags_None),
        makeFastProperty<SkyComponent, float, &SkyComponent::intensity>("intensity", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SkyComponent, float, &SkyComponent::rotation>("rotation", PropertyType::Float, UpdateFlags_Sky),
        makeFastProperty<SkyComponent, bool, &SkyComponent::visible>("visible", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<SkyComponent, std::string, &SkyComponent::shader>("shader", PropertyType::String, UpdateFlags_Shader_Reload),
        makeFastProperty<SkyComponent, ShaderUniformValues, &SkyComponent::shaderUniforms>("shaderUniforms", PropertyType::Custom, UpdateFlags_Shader_Uniforms),
    };

    static const FastPropertyDescriptor kTextProperties[] = {
        makeFastProperty<TextComponent, std::string, &TextComponent::text>("text", PropertyType::String, UpdateFlags_Text),
        makeFastProperty<TextComponent, FontArray, &TextComponent::font>("font", PropertyType::Font, UpdateFlags_Text_Atlas),
        makeFastProperty<TextComponent, unsigned int, &TextComponent::fontSize>("fontSize", PropertyType::UInt, UpdateFlags_Text_Atlas),
        makeFastProperty<TextComponent, bool, &TextComponent::multiline>("multiline", PropertyType::Bool, UpdateFlags_Text),
        makeFastProperty<TextComponent, unsigned int, &TextComponent::maxTextSize>("maxTextSize", PropertyType::UInt, UpdateFlags_Text),
        makeFastProperty<TextComponent, bool, &TextComponent::fixedWidth>("fixedWidth", PropertyType::Bool, UpdateFlags_Text),
        makeFastProperty<TextComponent, bool, &TextComponent::fixedHeight>("fixedHeight", PropertyType::Bool, UpdateFlags_Text),
        makeFastProperty<TextComponent, bool, &TextComponent::pivotBaseline>("pivotBaseline", PropertyType::Bool, UpdateFlags_Text),
        makeFastProperty<TextComponent, bool, &TextComponent::pivotCentered>("pivotCentered", PropertyType::Bool, UpdateFlags_Text),
        makeFastProperty<TextComponent, TextAlign, &TextComponent::align>("align", PropertyType::Enum, UpdateFlags_Text),
        makeFastProperty<TextComponent, int, &TextComponent::visibleCharacters>("visibleCharacters", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<TextComponent, float, &TextComponent::outlineSize>("outlineSize", PropertyType::Float, UpdateFlags_Text),
        makeFastProperty<TextComponent, Vector4, &TextComponent::outlineColor>("outlineColor", PropertyType::Vector4, UpdateFlags_None),
        makeFastProperty<TextComponent, Vector2, &TextComponent::shadowOffset>("shadowOffset", PropertyType::Vector2, UpdateFlags_Text),
        makeFastProperty<TextComponent, Vector4, &TextComponent::shadowColor>("shadowColor", PropertyType::Vector4, UpdateFlags_Text),
        makeFastProperty<TextComponent, bool, &TextComponent::richText>("richText", PropertyType::Bool, UpdateFlags_Text_Atlas),
        makeCustomProperty("boldFont", PropertyType::String, UpdateFlags_Text_Atlas, &getTextRichDef<std::string, &TextRichData::boldFont>, &getTextRichRef<std::string, &TextRichData::boldFont>),
        makeCustomProperty("italicFont", PropertyType::String, UpdateFlags_Text_Atlas, &getTextRichDef<std::string, &TextRichData::italicFont>, &getTextRichRef<std::string, &TextRichData::italicFont>),
        makeCustomProperty("boldItalicFont", PropertyType::String, UpdateFlags_Text_Atlas, &getTextRichDef<std::string, &TextRichData::boldItalicFont>, &getTextRichRef<std::string, &TextRichData::boldItalicFont>),
        makeCustomProperty("iconTexture", PropertyType::Texture, UpdateFlags_Text, &getTextRichDef<Texture, &TextRichData::iconTexture>, &getTextRichRef<Texture, &TextRichData::iconTexture>),
        makeFastProperty<TextComponent, bool, &TextComponent::selectable>("selectable", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<TextComponent, Vector4, &TextComponent::selectionColor>("selectionColor", PropertyType::Vector4, UpdateFlags_Text),
    };

    static const FastPropertyDescriptor kJoint2DProperties[] = {
        makeFastProperty<Joint2DComponent, Joint2DType, &Joint2DComponent::type>("type", PropertyType::Enum, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, Entity, &Joint2DComponent::bodyA>("bodyA", PropertyType::Entity, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, Entity, &Joint2DComponent::bodyB>("bodyB", PropertyType::Entity, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, Vector2, &Joint2DComponent::anchorA>("anchorA", PropertyType::Vector2, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, Vector2, &Joint2DComponent::anchorB>("anchorB", PropertyType::Vector2, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, Vector2, &Joint2DComponent::axis>("axis", PropertyType::Vector2, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, Vector2, &Joint2DComponent::target>("target", PropertyType::Vector2, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, bool, &Joint2DComponent::autoAnchors>("autoAnchors", PropertyType::Bool, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, bool, &Joint2DComponent::rope>("rope", PropertyType::Bool, UpdateFlags_Joint2D),
        makeFastProperty<Joint2DComponent, bool, &Joint2DComponent::limitsEnabled>("limitsEnabled", PropertyType::Bool, UpdateFlags_Joint2D_Motor),
        makeFastProperty<Joint2DComponent, float, &Joint2DComponent::limitsMin>("limitsMin", PropertyType::Float, UpdateFlags_Joint2D_Motor),
        makeFastProperty<Joint2DComponent, float, &Joint2DComponent::limitsMax>("limitsMax", PropertyType::Float, UpdateFlags_Joint2D_Motor),
        makeFastProperty<Joint2DComponent, bool, &Joint2DComponent::motorEnabled>("motorEnabled", PropertyType::Bool, UpdateFlags_Joint2D_Motor),
        makeFastProperty<Joint2DComponent, float, &Joint2DComponent::motorTargetVelocity>("motorTargetVelocity", PropertyType::Float, UpdateFlags_Joint2D_Motor),
        makeFastProperty<Joint2DComponent, float, &Joint2DComponent::motorMaxForce>("motorMaxForce", PropertyType::Float, UpdateFlags_Joint2D_Motor),
    };

    static const FastPropertyDescriptor kJoint3DProperties[] = {
        makeFastProperty<Joint3DComponent, Joint3DType, &Joint3DComponent::type>("type", PropertyType::Enum, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Entity, &Joint3DComponent::bodyA>("bodyA", PropertyType::Entity, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Entity, &Joint3DComponent::bodyB>("bodyB", PropertyType::Entity, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::anchorA>("anchorA", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::anchorB>("anchorB", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::anchor>("anchor", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::axis>("axis", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::normal>("normal", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::twistAxis>("twistAxis", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::planeAxis>("planeAxis", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::axisX>("axisX", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::axisY>("axisY", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::limitsMin>("limitsMin", PropertyType::Float, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::limitsMax>("limitsMax", PropertyType::Float, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::normalHalfConeAngle>("normalHalfConeAngle", PropertyType::Float, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::planeHalfConeAngle>("planeHalfConeAngle", PropertyType::Float, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::twistMinAngle>("twistMinAngle", PropertyType::Float, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::twistMaxAngle>("twistMaxAngle", PropertyType::Float, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::fixedPointA>("fixedPointA", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::fixedPointB>("fixedPointB", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Entity, &Joint3DComponent::hingeA>("hingeA", PropertyType::Entity, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Entity, &Joint3DComponent::hingeB>("hingeB", PropertyType::Entity, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Entity, &Joint3DComponent::hinge>("hinge", PropertyType::Entity, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Entity, &Joint3DComponent::slider>("slider", PropertyType::Entity, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, int, &Joint3DComponent::numTeethGearA>("numTeethGearA", PropertyType::Int, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, int, &Joint3DComponent::numTeethGearB>("numTeethGearB", PropertyType::Int, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, int, &Joint3DComponent::numTeethRack>("numTeethRack", PropertyType::Int, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, int, &Joint3DComponent::numTeethGear>("numTeethGear", PropertyType::Int, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, int, &Joint3DComponent::rackLength>("rackLength", PropertyType::Int, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, Joint3DMotorState, &Joint3DComponent::motorState>("motorState", PropertyType::Enum, UpdateFlags_Joint3D_Motor),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::motorTargetVelocity>("motorTargetVelocity", PropertyType::Float, UpdateFlags_Joint3D_Motor),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::motorTargetPosition>("motorTargetPosition", PropertyType::Float, UpdateFlags_Joint3D_Motor),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::motorFrequency>("motorFrequency", PropertyType::Float, UpdateFlags_Joint3D_Motor),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::motorDamping>("motorDamping", PropertyType::Float, UpdateFlags_Joint3D_Motor),
        makeFastProperty<Joint3DComponent, float, &Joint3DComponent::motorMaxForce>("motorMaxForce", PropertyType::Float, UpdateFlags_Joint3D_Motor),
        makeFastProperty<Joint3DComponent, Vector3, &Joint3DComponent::pathPosition>("pathPosition", PropertyType::Vector3, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, bool, &Joint3DComponent::isLooping>("isLooping", PropertyType::Bool, UpdateFlags_Joint3D),
        makeFastProperty<Joint3DComponent, bool, &Joint3DComponent::autoAnchors>("autoAnchors", PropertyType::Bool, UpdateFlags_Joint3D),
    };

    static const FastPropertyDescriptor kCharacter3DProperties[] = {
        makeFastProperty<Character3DComponent, float, &Character3DComponent::height>("height", PropertyType::Float, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::radius>("radius", PropertyType::Float, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::maxSlopeAngle>("maxSlopeAngle", PropertyType::Float, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::supportAngle>("supportAngle", PropertyType::Float, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::stepUp>("stepUp", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::stepDown>("stepDown", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::mass>("mass", PropertyType::Float, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::maxStrength>("maxStrength", PropertyType::Float, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::padding>("padding", PropertyType::Float, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::gravityFactor>("gravityFactor", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character3DComponent, float, &Character3DComponent::airControl>("airControl", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character3DComponent, bool, &Character3DComponent::innerBody>("innerBody", PropertyType::Bool, UpdateFlags_Character3D),
        makeFastProperty<Character3DComponent, uint16_t, &Character3DComponent::categoryBits>("categoryBits", PropertyType::UInt16, UpdateFlags_None),
        makeFastProperty<Character3DComponent, uint16_t, &Character3DComponent::maskBits>("maskBits", PropertyType::UInt16, UpdateFlags_None),
    };

    // read again each step, nothing to rebuild
    static const FastPropertyDescriptor kCharacter2DProperties[] = {
        makeFastProperty<Character2DComponent, float, &Character2DComponent::height>("height", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character2DComponent, float, &Character2DComponent::radius>("radius", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character2DComponent, float, &Character2DComponent::maxSlopeAngle>("maxSlopeAngle", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character2DComponent, float, &Character2DComponent::stepDown>("stepDown", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character2DComponent, float, &Character2DComponent::gravityFactor>("gravityFactor", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character2DComponent, float, &Character2DComponent::airControl>("airControl", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Character2DComponent, uint16_t, &Character2DComponent::categoryBits>("categoryBits", PropertyType::UInt16, UpdateFlags_None),
        makeFastProperty<Character2DComponent, uint16_t, &Character2DComponent::maskBits>("maskBits", PropertyType::UInt16, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kSoftBody3DProperties[] = {
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::mass>("mass", PropertyType::Float, UpdateFlags_SoftBody3D),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::stiffness>("stiffness", PropertyType::Float, UpdateFlags_SoftBody3D),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::bendStiffness>("bendStiffness", PropertyType::Float, UpdateFlags_SoftBody3D),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::pressure>("pressure", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::damping>("damping", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::friction>("friction", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::restitution>("restitution", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::gravityFactor>("gravityFactor", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::windFactor>("windFactor", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, Vector3, &SoftBody3DComponent::windVelocity>("windVelocity", PropertyType::Vector3, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::windTurbulence>("windTurbulence", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::vertexRadius>("vertexRadius", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, unsigned int, &SoftBody3DComponent::iterations>("iterations", PropertyType::UInt, UpdateFlags_SoftBody3D),
        makeFastProperty<SoftBody3DComponent, bool, &SoftBody3DComponent::tethers>("tethers", PropertyType::Bool, UpdateFlags_SoftBody3D),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::maxDistance>("maxDistance", PropertyType::Float, UpdateFlags_SoftBody3D),
        makeFastProperty<SoftBody3DComponent, float, &SoftBody3DComponent::backstopDistance>("backstopDistance", PropertyType::Float, UpdateFlags_SoftBody3D),
        makeFastProperty<SoftBody3DComponent, uint16_t, &SoftBody3DComponent::categoryBits>("categoryBits", PropertyType::UInt16, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, uint16_t, &SoftBody3DComponent::maskBits>("maskBits", PropertyType::UInt16, UpdateFlags_None),
        makeFastProperty<SoftBody3DComponent, std::vector<uint32_t>, &SoftBody3DComponent::pinnedVertices>("pinnedVertices", PropertyType::Custom, UpdateFlags_SoftBody3D),
    };

    static const FastPropertyDescriptor kRagdoll3DProperties[] = {
        makeFastProperty<Ragdoll3DComponent, Ragdoll3DMode, &Ragdoll3DComponent::mode>("mode", PropertyType::Enum, UpdateFlags_Ragdoll3D_Mode),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::mass>("mass", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::friction>("friction", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::restitution>("restitution", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::linearDamping>("linearDamping", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::angularDamping>("angularDamping", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::gravityFactor>("gravityFactor", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::motorFrequency>("motorFrequency", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::motorDamping>("motorDamping", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::motorMaxTorque>("motorMaxTorque", PropertyType::Float, UpdateFlags_Ragdoll3D),
        makeFastProperty<Ragdoll3DComponent, float, &Ragdoll3DComponent::influence>("influence", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Ragdoll3DComponent, uint16_t, &Ragdoll3DComponent::categoryBits>("categoryBits", PropertyType::UInt16, UpdateFlags_None),
        makeFastProperty<Ragdoll3DComponent, uint16_t, &Ragdoll3DComponent::maskBits>("maskBits", PropertyType::UInt16, UpdateFlags_None),
        makeFastProperty<Ragdoll3DComponent, std::vector<Ragdoll3DPart>, &Ragdoll3DComponent::parts>("parts", PropertyType::Custom, UpdateFlags_Ragdoll3D),
    };

    static const FastPropertyDescriptor kVehicle3DProperties[] = {
        makeFastProperty<Vehicle3DComponent, std::vector<Vehicle3DAxle>, &Vehicle3DComponent::axles>("axles", PropertyType::Custom, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, float, &Vehicle3DComponent::topSpeed>("topSpeed", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, float, &Vehicle3DComponent::acceleration>("acceleration", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, float, &Vehicle3DComponent::braking>("braking", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, int, &Vehicle3DComponent::gears>("gears", PropertyType::Int, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, float, &Vehicle3DComponent::grip>("grip", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, float, &Vehicle3DComponent::steerTime>("steerTime", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, float, &Vehicle3DComponent::bodyRoll>("bodyRoll", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Vehicle3DComponent, float, &Vehicle3DComponent::assist>("assist", PropertyType::Float, UpdateFlags_None)
    };

    static const FastPropertyDescriptor kBone2DProperties[] = {
        makeFastProperty<Bone2DComponent, float, &Bone2DComponent::length>("length", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<Bone2DComponent, Vector3, &Bone2DComponent::restPosition>("restPosition", PropertyType::Vector3, UpdateFlags_Skin2D),
        makeFastProperty<Bone2DComponent, Quaternion, &Bone2DComponent::restRotation>("restRotation", PropertyType::Quat, UpdateFlags_Skin2D),
        makeFastProperty<Bone2DComponent, Vector3, &Bone2DComponent::restScale>("restScale", PropertyType::Vector3, UpdateFlags_Skin2D),
        makeFastProperty<Bone2DComponent, bool, &Bone2DComponent::hasRest>("hasRest", PropertyType::Bool, UpdateFlags_Skin2D),
    };

    static const FastPropertyDescriptor kIK2DProperties[] = {
        makeFastProperty<IK2DComponent, Entity, &IK2DComponent::target>("target", PropertyType::Entity, UpdateFlags_None),
        makeFastProperty<IK2DComponent, unsigned int, &IK2DComponent::chainLength>("chainLength", PropertyType::UInt, UpdateFlags_None),
        makeFastProperty<IK2DComponent, bool, &IK2DComponent::flip>("flip", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<IK2DComponent, float, &IK2DComponent::weight>("weight", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<IK2DComponent, unsigned int, &IK2DComponent::iterations>("iterations", PropertyType::UInt, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kIK3DProperties[] = {
        makeFastProperty<IK3DComponent, std::vector<IK3DChain>, &IK3DComponent::chains>("chains", PropertyType::Custom, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kRagdoll2DProperties[] = {
        makeFastProperty<Ragdoll2DComponent, Ragdoll2DMode, &Ragdoll2DComponent::mode>("mode", PropertyType::Enum, UpdateFlags_Ragdoll2D_Mode),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::mass>("mass", PropertyType::Float, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::friction>("friction", PropertyType::Float, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::restitution>("restitution", PropertyType::Float, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::linearDamping>("linearDamping", PropertyType::Float, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::angularDamping>("angularDamping", PropertyType::Float, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::gravityScale>("gravityScale", PropertyType::Float, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::motorFrequency>("motorFrequency", PropertyType::Float, UpdateFlags_Ragdoll2D_Mode),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::motorDamping>("motorDamping", PropertyType::Float, UpdateFlags_Ragdoll2D_Mode),
        makeFastProperty<Ragdoll2DComponent, float, &Ragdoll2DComponent::jointFriction>("jointFriction", PropertyType::Float, UpdateFlags_Ragdoll2D_Mode),
        makeFastProperty<Ragdoll2DComponent, uint16_t, &Ragdoll2DComponent::categoryBits>("categoryBits", PropertyType::UInt16, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, uint16_t, &Ragdoll2DComponent::maskBits>("maskBits", PropertyType::UInt16, UpdateFlags_Ragdoll2D),
        makeFastProperty<Ragdoll2DComponent, std::vector<Ragdoll2DPart>, &Ragdoll2DComponent::parts>("parts", PropertyType::Custom, UpdateFlags_Ragdoll2D),
    };

    static const FastPropertyDescriptor kSkin2DProperties[] = {
        makeFastProperty<Skin2DComponent, Entity, &Skin2DComponent::skeleton>("skeleton", PropertyType::Entity, UpdateFlags_Skin2D),
        makeFastProperty<Skin2DComponent, std::vector<Skin2DBone>, &Skin2DComponent::bones>("bones", PropertyType::Custom, UpdateFlags_Skin2D),
    };

    static const FastPropertyDescriptor kMeshTopProperties[] = {
        makeFastProperty<MeshComponent, bool, &MeshComponent::receiveLights>("receiveLights", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshComponent, bool, &MeshComponent::receiveIBL>("receiveIBL", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshComponent, bool, &MeshComponent::castShadows>("castShadows", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshComponent, bool, &MeshComponent::receiveShadows>("receiveShadows", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshComponent, bool, &MeshComponent::shadowsBillboard>("shadowsBillboard", PropertyType::Bool, UpdateFlags_None),
        makeFastProperty<MeshComponent, bool, &MeshComponent::lodEnabled>("lodEnabled", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshComponent, float, &MeshComponent::lodBias>("lodBias", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<MeshComponent, bool, &MeshComponent::renderInReflectionProbes>("renderInReflectionProbes", PropertyType::Bool, UpdateFlags_Reflection_Probe_Recapture_All),
        makeFastProperty<MeshComponent, bool, &MeshComponent::transparent>("transparent", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshComponent, bool, &MeshComponent::autoTransparency>("autoTransparency", PropertyType::Bool, UpdateFlags_Mesh_Reload),
        makeFastProperty<MeshComponent, float, &MeshComponent::sortOffset>("sortOffset", PropertyType::Float, UpdateFlags_None),
        makeFastProperty<MeshComponent, float, &MeshComponent::vertexOffsetMax>("vertexOffsetMax", PropertyType::Float, UpdateFlags_Transform),
        makeFastProperty<MeshComponent, unsigned int, &MeshComponent::numSubmeshes>("numSubmeshes", PropertyType::UInt, UpdateFlags_None),
    };

    static const FastPropertyDescriptor kUIContainerTopProperties[] = {
        makeFastProperty<UIContainerComponent, ContainerType, &UIContainerComponent::type>("type", PropertyType::Enum, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, bool, &UIContainerComponent::useAllWrapSpace>("useAllWrapSpace", PropertyType::Bool, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::wrapCellWidth>("wrapCellWidth", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::wrapCellHeight>("wrapCellHeight", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, bool, &UIContainerComponent::fitChildren>("fitChildren", PropertyType::Bool, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::spacing>("spacing", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::lineSpacing>("lineSpacing", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::paddingLeft>("paddingLeft", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::paddingTop>("paddingTop", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::paddingRight>("paddingRight", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::paddingBottom>("paddingBottom", PropertyType::UInt, UpdateFlags_Layout_Sizes),
        makeFastProperty<UIContainerComponent, unsigned int, &UIContainerComponent::numBoxes>("numBoxes", PropertyType::UInt, UpdateFlags_None),
    };

    PropertyData getMeshPropertyFast(MeshComponent* comp, const std::string& propertyName) {
        MeshComponent& def = getDefaultComponent<MeshComponent>();

        if (!comp) {
            return PropertyData();
        }

        // Flat properties
        PropertyData result = resolveDirectProperties(comp, propertyName, kMeshTopProperties);
        if (result.ref) return result;

        // Submeshes: submeshes[N].field
        if (propertyName.compare(0, 10, "submeshes[") != 0) {
            return PropertyData();
        }

        size_t pos = 10;
        size_t submeshIndex = 0;
        if (!parseIndex(propertyName, pos, submeshIndex) || pos >= propertyName.size() || propertyName[pos] != ']') {
            return PropertyData();
        }

        Submesh& sub = comp->submeshes[submeshIndex];
        Submesh& defSub = def.submeshes[0];

        pos++;
        if (pos == propertyName.size()) {
            return {PropertyType::Custom, UpdateFlags_Mesh_Texture, (void*)&defSub, (void*)&sub};
        }
        if (propertyName[pos] != '.') {
            return PropertyData();
        }

        const size_t fieldPos = pos + 1;

        // submeshes[N].material
        if (propertyName.compare(fieldPos, 8, "material") == 0) {
            if (fieldPos + 8 == propertyName.size()) {
                return {PropertyType::Material, UpdateFlags_Mesh_Texture | UpdateFlags_Shader_Uniforms, (void*)&defSub.material, (void*)&sub.material};
            }
            if (propertyName[fieldPos + 8] != '.') {
                return PropertyData();
            }
            const size_t matFieldPos = fieldPos + 9;
            if (propertyName.compare(matFieldPos, 4, "name") == 0 && matFieldPos + 4 == propertyName.size()) {
                return {PropertyType::String, UpdateFlags_None, (void*)&defSub.material.name, (void*)&sub.material.name};
            }
            if (propertyName.compare(matFieldPos, 6, "shader") == 0 && matFieldPos + 6 == propertyName.size()) {
                return {PropertyType::String, UpdateFlags_Shader_Reload, (void*)&defSub.material.shader, (void*)&sub.material.shader};
            }
            if (propertyName.compare(matFieldPos, 14, "shaderUniforms") == 0 && matFieldPos + 14 == propertyName.size()) {
                return {PropertyType::Custom, UpdateFlags_Shader_Uniforms, (void*)&defSub.material.shaderUniforms, (void*)&sub.material.shaderUniforms};
            }
            // shaderTextures[name], an empty entry until it is set
            if (propertyName.compare(matFieldPos, 15, "shaderTextures[") == 0 && propertyName.back() == ']') {
                static Texture defTexture;
                const std::string name = propertyName.substr(matFieldPos + 15, propertyName.size() - matFieldPos - 16);
                for (auto& texture : sub.material.shaderTextures) {
                    if (texture.first == name) {
                        return {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defTexture, (void*)&texture.second};
                    }
                }
                sub.material.shaderTextures.push_back({name, Texture()});
                return {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defTexture, (void*)&sub.material.shaderTextures.back().second};
            }
            if (propertyName.compare(matFieldPos, 15, "baseColorFactor") == 0 && matFieldPos + 15 == propertyName.size()) {
                return {PropertyType::Vector4, UpdateFlags_None, (void*)&defSub.material.baseColorFactor, (void*)&sub.material.baseColorFactor};
            }
            if (propertyName.compare(matFieldPos, 14, "metallicFactor") == 0 && matFieldPos + 14 == propertyName.size()) {
                return {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.metallicFactor, (void*)&sub.material.metallicFactor};
            }
            if (propertyName.compare(matFieldPos, 15, "roughnessFactor") == 0 && matFieldPos + 15 == propertyName.size()) {
                return {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.roughnessFactor, (void*)&sub.material.roughnessFactor};
            }
            if (propertyName.compare(matFieldPos, 11, "alphaCutoff") == 0 && matFieldPos + 11 == propertyName.size()) {
                return {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.alphaCutoff, (void*)&sub.material.alphaCutoff};
            }
            if (propertyName.compare(matFieldPos, 19, "foliageTransmission") == 0 && matFieldPos + 19 == propertyName.size()) {
                return {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.foliageTransmission, (void*)&sub.material.foliageTransmission};
            }
            if (propertyName.compare(matFieldPos, 9, "alphaMode") == 0 && matFieldPos + 9 == propertyName.size()) {
                return {PropertyType::Enum, UpdateFlags_Mesh_Reload, (void*)&defSub.material.alphaMode, (void*)&sub.material.alphaMode};
            }
            if (propertyName.compare(matFieldPos, 14, "emissiveFactor") == 0 && matFieldPos + 14 == propertyName.size()) {
                return {PropertyType::Vector3, UpdateFlags_None, (void*)&defSub.material.emissiveFactor, (void*)&sub.material.emissiveFactor};
            }
            if (propertyName.compare(matFieldPos, 16, "baseColorTexture") == 0 && matFieldPos + 16 == propertyName.size()) {
                return {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.baseColorTexture, (void*)&sub.material.baseColorTexture};
            }
            if (propertyName.compare(matFieldPos, 15, "emissiveTexture") == 0 && matFieldPos + 15 == propertyName.size()) {
                return {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.emissiveTexture, (void*)&sub.material.emissiveTexture};
            }
            if (propertyName.compare(matFieldPos, 24, "metallicRoughnessTexture") == 0 && matFieldPos + 24 == propertyName.size()) {
                return {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.metallicRoughnessTexture, (void*)&sub.material.metallicRoughnessTexture};
            }
            if (propertyName.compare(matFieldPos, 16, "occlusionTexture") == 0 && matFieldPos + 16 == propertyName.size()) {
                return {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.occlusionTexture, (void*)&sub.material.occlusionTexture};
            }
            if (propertyName.compare(matFieldPos, 13, "normalTexture") == 0 && matFieldPos + 13 == propertyName.size()) {
                return {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.normalTexture, (void*)&sub.material.normalTexture};
            }
            return PropertyData();
        }

        // submeshes[N].primitiveType, faceCulling, textureShadow, textureRect
        if (propertyName.compare(fieldPos, 13, "primitiveType") == 0 && fieldPos + 13 == propertyName.size()) {
            return {PropertyType::Enum, UpdateFlags_Mesh_Reload, (void*)&defSub.primitiveType, (void*)&sub.primitiveType};
        }
        if (propertyName.compare(fieldPos, 11, "faceCulling") == 0 && fieldPos + 11 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Mesh_Reload, (void*)&defSub.faceCulling, (void*)&sub.faceCulling};
        }
        if (propertyName.compare(fieldPos, 13, "textureShadow") == 0 && fieldPos + 13 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Mesh_Reload, (void*)&defSub.textureShadow, (void*)&sub.textureShadow};
        }
        if (propertyName.compare(fieldPos, 11, "textureRect") == 0 && fieldPos + 11 == propertyName.size()) {
            return {PropertyType::Vector4, UpdateFlags_None, (void*)&defSub.textureRect, (void*)&sub.textureRect};
        }

        return PropertyData();
    }

    PropertyData getUIContainerPropertyFast(UIContainerComponent* comp, const std::string& propertyName) {
        UIContainerComponent& def = getDefaultComponent<UIContainerComponent>();

        if (!comp) {
            return PropertyData();
        }

        // Flat properties
        PropertyData result = resolveDirectProperties(comp, propertyName, kUIContainerTopProperties);
        if (result.ref) return result;

        // boxes[N].field
        if (propertyName.compare(0, 6, "boxes[") != 0) {
            return PropertyData();
        }

        size_t pos = 6;
        size_t boxIndex = 0;
        if (!parseIndex(propertyName, pos, boxIndex) || pos >= propertyName.size() || propertyName[pos] != ']') {
            return PropertyData();
        }
        if (boxIndex >= comp->boxes.size()) {
            return PropertyData();
        }

        ContainerBox& box = comp->boxes[boxIndex];
        ContainerBox& defBox = def.getBox(0);

        pos++;
        if (pos == propertyName.size()) {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&defBox, (void*)&box};
        }
        if (propertyName[pos] != '.') {
            return PropertyData();
        }

        const size_t fieldPos = pos + 1;

        if (propertyName.compare(fieldPos, 6, "layout") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::UInt, UpdateFlags_None, (void*)&defBox.layout, (void*)&box.layout};
        }
        if (propertyName.compare(fieldPos, 6, "rect.x") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defBox.rect.ptr()[0], (void*)&box.rect.ptr()[0]};
        }
        if (propertyName.compare(fieldPos, 6, "rect.y") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defBox.rect.ptr()[1], (void*)&box.rect.ptr()[1]};
        }
        if (propertyName.compare(fieldPos, 10, "rect.width") == 0 && fieldPos + 10 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defBox.rect.ptr()[2], (void*)&box.rect.ptr()[2]};
        }
        if (propertyName.compare(fieldPos, 11, "rect.height") == 0 && fieldPos + 11 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defBox.rect.ptr()[3], (void*)&box.rect.ptr()[3]};
        }

        return PropertyData();
    }

    PropertyData getScriptPropertyFast(ScriptComponent* comp, const std::string& propertyName) {
        if (!comp) {
            return PropertyData();
        }

        if (propertyName == "scripts") {
            return {PropertyType::Custom, UpdateFlags_None, nullptr, (void*)&comp->scripts};
        }

        // Parse "scripts[N].fieldName"
        if (propertyName.compare(0, 8, "scripts[") != 0) {
            return PropertyData();
        }

        size_t pos = 8;
        size_t index = 0;
        if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
            return PropertyData();
        }
        pos++;
        if (pos >= propertyName.size() || propertyName[pos] != '.') {
            return PropertyData();
        }
        pos++;

        if (index >= comp->scripts.size()) {
            return PropertyData();
        }
        auto& scriptEntry = comp->scripts[index];

        std::string fieldName = propertyName.substr(pos);

        if (fieldName == "enabled") {
            return {PropertyType::Bool, UpdateFlags_None, nullptr, (void*)&scriptEntry.enabled};
        }

        for (auto& prop : scriptEntry.properties) {
            if (prop.type == ScriptPropertyType::Button) continue;
            if (prop.name == fieldName) {
                PropertyData result;
                result.type = Catalog::scriptPropertyTypeToPropertyType(prop.type);
                result.updateFlags = UpdateFlags_None;

                switch (prop.type) {
                    case ScriptPropertyType::Bool:
                        result.ref = &prop.valueRef<bool>();
                        result.def = &prop.defaultValueRef<bool>();
                        break;
                    case ScriptPropertyType::Int:
                        result.ref = &prop.valueRef<int>();
                        result.def = &prop.defaultValueRef<int>();
                        break;
                    case ScriptPropertyType::Float:
                        result.ref = &prop.valueRef<float>();
                        result.def = &prop.defaultValueRef<float>();
                        break;
                    case ScriptPropertyType::String:
                        result.ref = &prop.valueRef<std::string>();
                        result.def = &prop.defaultValueRef<std::string>();
                        break;
                    case ScriptPropertyType::Vector2:
                        result.ref = &prop.valueRef<Vector2>();
                        result.def = &prop.defaultValueRef<Vector2>();
                        break;
                    case ScriptPropertyType::Vector3:
                    case ScriptPropertyType::Color3:
                        result.ref = &prop.valueRef<Vector3>();
                        result.def = &prop.defaultValueRef<Vector3>();
                        break;
                    case ScriptPropertyType::Vector4:
                    case ScriptPropertyType::Color4:
                        result.ref = &prop.valueRef<Vector4>();
                        result.def = &prop.defaultValueRef<Vector4>();
                        break;
                    case ScriptPropertyType::EntityReference:
                        result.ref = &prop.valueRef<EntityReference>().entity;
                        result.def = &prop.defaultValueRef<EntityReference>().entity;
                        break;
                    default:
                        result.ref = nullptr;
                        result.def = nullptr;
                        break;
                }
                return result;
            }

            // Handle "propName.sceneId" for EntityReference properties
            if (prop.type == ScriptPropertyType::EntityReference) {
                std::string sceneIdField = prop.name + ".sceneId";
                if (fieldName == sceneIdField) {
                    static uint32_t defSceneId = 0;
                    return {PropertyType::UInt, UpdateFlags_None, (void*)&defSceneId, (void*)&prop.valueRef<EntityReference>().sceneId};
                }
            }
        }

        return PropertyData();
    }

    PropertyData getBody2DPropertyFast(Body2DComponent* comp, const std::string& propertyName) {
        Body2DComponent& defaultBody2D = getDefaultComponent<Body2DComponent>();

        if (!comp) {
            return PropertyData();
        }

        if (propertyName == "type") {
            return {PropertyType::Enum, UpdateFlags_Body2D, (void*)&defaultBody2D.type, (void*)&comp->type};
        }
        if (propertyName == "linearDamping") {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultBody2D.linearDamping, (void*)&comp->linearDamping};
        }
        if (propertyName == "angularDamping") {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultBody2D.angularDamping, (void*)&comp->angularDamping};
        }
        if (propertyName == "gravityScale") {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultBody2D.gravityScale, (void*)&comp->gravityScale};
        }
        if (propertyName == "fixedRotation") {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultBody2D.fixedRotation, (void*)&comp->fixedRotation};
        }
        if (propertyName == "bullet") {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultBody2D.bullet, (void*)&comp->bullet};
        }
        if (propertyName == "affectedByWind") {
            return {PropertyType::Bool, UpdateFlags_None, (void*)&defaultBody2D.affectedByWind, (void*)&comp->affectedByWind};
        }
        if (propertyName == "windDrag") {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defaultBody2D.windDrag, (void*)&comp->windDrag};
        }
        if (propertyName == "windLift") {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defaultBody2D.windLift, (void*)&comp->windLift};
        }
        if (propertyName == "windWake") {
            return {PropertyType::Bool, UpdateFlags_None, (void*)&defaultBody2D.windWake, (void*)&comp->windWake};
        }
        if (propertyName == "numShapes") {
            return {PropertyType::UInt, UpdateFlags_Body2D, (void*)&defaultBody2D.numShapes, (void*)&comp->numShapes};
        }

        constexpr const char* shapePrefix = "shapes[";
        if (propertyName.compare(0, 7, shapePrefix) != 0) {
            return PropertyData();
        }

        size_t pos = 7;
        size_t shapeIndex = 0;
        if (!parseIndex(propertyName, pos, shapeIndex) || pos >= propertyName.size() || propertyName[pos] != ']') {
            return PropertyData();
        }

        Shape2D& shape = comp->shapes[shapeIndex];
        Shape2D& defaultShape = defaultBody2D.shapes[0];

        pos++;
        if (pos == propertyName.size()) {
            return {PropertyType::Custom, UpdateFlags_Body2D, (void*)&defaultShape, (void*)&shape};
        }

        if (propertyName[pos] != '.') {
            return PropertyData();
        }

        const size_t fieldPos = pos + 1;
        if (propertyName.compare(fieldPos, 4, "type") == 0 && fieldPos + 4 == propertyName.size()) {
            return {PropertyType::Enum, UpdateFlags_Body2D, (void*)&defaultShape.type, (void*)&shape.type};
        }
        if (propertyName.compare(fieldPos, 6, "source") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Enum, UpdateFlags_Body2D, (void*)&defaultShape.source, (void*)&shape.source};
        }
        if (propertyName.compare(fieldPos, 6, "pointA") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Vector2, UpdateFlags_Body2D, (void*)&defaultShape.pointA, (void*)&shape.pointA};
        }
        if (propertyName.compare(fieldPos, 6, "pointB") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Vector2, UpdateFlags_Body2D, (void*)&defaultShape.pointB, (void*)&shape.pointB};
        }
        if (propertyName.compare(fieldPos, 6, "radius") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultShape.radius, (void*)&shape.radius};
        }
        if (propertyName.compare(fieldPos, 4, "loop") == 0 && fieldPos + 4 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultShape.loop, (void*)&shape.loop};
        }
        if (propertyName.compare(fieldPos, 7, "density") == 0 && fieldPos + 7 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultShape.density, (void*)&shape.density};
        }
        if (propertyName.compare(fieldPos, 8, "friction") == 0 && fieldPos + 8 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultShape.friction, (void*)&shape.friction};
        }
        if (propertyName.compare(fieldPos, 11, "restitution") == 0 && fieldPos + 11 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultShape.restitution, (void*)&shape.restitution};
        }
        if (propertyName.compare(fieldPos, 17, "rollingResistance") == 0 && fieldPos + 17 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultShape.rollingResistance, (void*)&shape.rollingResistance};
        }
        if (propertyName.compare(fieldPos, 12, "tangentSpeed") == 0 && fieldPos + 12 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body2D, (void*)&defaultShape.tangentSpeed, (void*)&shape.tangentSpeed};
        }
        if (propertyName.compare(fieldPos, 6, "sensor") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultShape.sensor, (void*)&shape.sensor};
        }
        if (propertyName.compare(fieldPos, 15, "enableHitEvents") == 0 && fieldPos + 15 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultShape.enableHitEvents, (void*)&shape.enableHitEvents};
        }
        if (propertyName.compare(fieldPos, 13, "contactEvents") == 0 && fieldPos + 13 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultShape.contactEvents, (void*)&shape.contactEvents};
        }
        if (propertyName.compare(fieldPos, 14, "preSolveEvents") == 0 && fieldPos + 14 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultShape.preSolveEvents, (void*)&shape.preSolveEvents};
        }
        if (propertyName.compare(fieldPos, 12, "sensorEvents") == 0 && fieldPos + 12 == propertyName.size()) {
            return {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defaultShape.sensorEvents, (void*)&shape.sensorEvents};
        }
        if (propertyName.compare(fieldPos, 12, "categoryBits") == 0 && fieldPos + 12 == propertyName.size()) {
            return {PropertyType::UInt16, UpdateFlags_Body2D, (void*)&defaultShape.categoryBits, (void*)&shape.categoryBits};
        }
        if (propertyName.compare(fieldPos, 8, "maskBits") == 0 && fieldPos + 8 == propertyName.size()) {
            return {PropertyType::UInt16, UpdateFlags_Body2D, (void*)&defaultShape.maskBits, (void*)&shape.maskBits};
        }

        constexpr const char* verticesPrefix = "vertices[";
        if (propertyName.compare(fieldPos, 9, verticesPrefix) == 0) {
            size_t vertexPos = fieldPos + 9;
            size_t vertexIndex = 0;
            if (!parseIndex(propertyName, vertexPos, vertexIndex) || vertexPos >= propertyName.size() || propertyName[vertexPos] != ']') {
                return PropertyData();
            }

            if (vertexPos + 1 != propertyName.size()) {
                return PropertyData();
            }

            return {PropertyType::Vector2, UpdateFlags_Body2D, (void*)&defaultShape.vertices[0], (void*)&shape.vertices[vertexIndex]};
        }

        return PropertyData();
    }

    doriax::editor::PropertyData getBody3DPropertyFast(doriax::Body3DComponent* comp, const std::string& propertyName) {
        Body3DComponent& defaultBody3D = getDefaultComponent<Body3DComponent>();

        if (!comp) {
            return PropertyData();
        }

        if (propertyName == "type") {
            return {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defaultBody3D.type, (void*)&comp->type};
        }
        if (propertyName == "motionQuality") {
            return {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defaultBody3D.motionQuality, (void*)&comp->motionQuality};
        }
        if (propertyName == "sensor") {
            return {PropertyType::Bool, UpdateFlags_Body3D, (void*)&defaultBody3D.sensor, (void*)&comp->sensor};
        }
        if (propertyName == "gravityFactor") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.gravityFactor, (void*)&comp->gravityFactor};
        }
        if (propertyName == "friction") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.friction, (void*)&comp->friction};
        }
        if (propertyName == "restitution") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.restitution, (void*)&comp->restitution};
        }
        if (propertyName == "linearDamping") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.linearDamping, (void*)&comp->linearDamping};
        }
        if (propertyName == "angularDamping") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.angularDamping, (void*)&comp->angularDamping};
        }
        if (propertyName == "maxLinearVelocity") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.maxLinearVelocity, (void*)&comp->maxLinearVelocity};
        }
        if (propertyName == "maxAngularVelocity") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.maxAngularVelocity, (void*)&comp->maxAngularVelocity};
        }
        if (propertyName == "buoyancy") {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defaultBody3D.buoyancy, (void*)&comp->buoyancy};
        }
        if (propertyName == "waterDrag") {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defaultBody3D.waterDrag, (void*)&comp->waterDrag};
        }
        if (propertyName == "waterAngularDrag") {
            return {PropertyType::Float, UpdateFlags_None, (void*)&defaultBody3D.waterAngularDrag, (void*)&comp->waterAngularDrag};
        }
        if (propertyName == "allowedDOFs") {
            return {PropertyType::Custom, UpdateFlags_Body3D, (void*)&defaultBody3D.allowedDOFs, (void*)&comp->allowedDOFs};
        }
        if (propertyName == "categoryBits") {
            return {PropertyType::UInt16, UpdateFlags_None, (void*)&defaultBody3D.categoryBits, (void*)&comp->categoryBits};
        }
        if (propertyName == "maskBits") {
            return {PropertyType::UInt16, UpdateFlags_None, (void*)&defaultBody3D.maskBits, (void*)&comp->maskBits};
        }
        if (propertyName == "numShapes") {
            return {PropertyType::UInt, UpdateFlags_Body3D, (void*)&defaultBody3D.numShapes, (void*)&comp->numShapes};
        }
        if (propertyName == "overrideMassProperties") {
            return {PropertyType::Bool, UpdateFlags_Body3D, (void*)&defaultBody3D.overrideMassProperties, (void*)&comp->overrideMassProperties};
        }
        if (propertyName == "solidBoxSize") {
            return {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&defaultBody3D.solidBoxSize, (void*)&comp->solidBoxSize};
        }
        if (propertyName == "solidBoxDensity") {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultBody3D.solidBoxDensity, (void*)&comp->solidBoxDensity};
        }
        if (propertyName == "overrideCenterOfMass") {
            return {PropertyType::Bool, UpdateFlags_Body3D, (void*)&defaultBody3D.overrideCenterOfMass, (void*)&comp->overrideCenterOfMass};
        }
        if (propertyName == "centerOfMass") {
            return {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&defaultBody3D.centerOfMass, (void*)&comp->centerOfMass};
        }

        constexpr const char* shapePrefix = "shapes[";
        if (propertyName.compare(0, 7, shapePrefix) != 0) {
            return PropertyData();
        }

        size_t pos = 7;
        size_t shapeIndex = 0;
        if (!parseIndex(propertyName, pos, shapeIndex) || pos >= propertyName.size() || propertyName[pos] != ']') {
            return PropertyData();
        }

        Shape3D& shape = comp->shapes[shapeIndex];
        Shape3D& defaultShape = defaultBody3D.shapes[0];

        pos++;
        if (pos == propertyName.size()) {
            return {PropertyType::Custom, UpdateFlags_Body3D, (void*)&defaultShape, (void*)&shape};
        }

        if (propertyName[pos] != '.') {
            return PropertyData();
        }

        const size_t fieldPos = pos + 1;

        if (propertyName.compare(fieldPos, 4, "type") == 0 && fieldPos + 4 == propertyName.size()) {
            return {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defaultShape.type, (void*)&shape.type};
        }
        if (propertyName.compare(fieldPos, 8, "position") == 0 && fieldPos + 8 == propertyName.size()) {
            return {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&defaultShape.position, (void*)&shape.position};
        }
        if (propertyName.compare(fieldPos, 8, "rotation") == 0 && fieldPos + 8 == propertyName.size()) {
            return {PropertyType::Quat, UpdateFlags_Body3D, (void*)&defaultShape.rotation, (void*)&shape.rotation};
        }
        if (propertyName.compare(fieldPos, 5, "width") == 0 && fieldPos + 5 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.width, (void*)&shape.width};
        }
        if (propertyName.compare(fieldPos, 6, "height") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.height, (void*)&shape.height};
        }
        if (propertyName.compare(fieldPos, 5, "depth") == 0 && fieldPos + 5 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.depth, (void*)&shape.depth};
        }
        if (propertyName.compare(fieldPos, 6, "radius") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.radius, (void*)&shape.radius};
        }
        if (propertyName.compare(fieldPos, 10, "halfHeight") == 0 && fieldPos + 10 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.halfHeight, (void*)&shape.halfHeight};
        }
        if (propertyName.compare(fieldPos, 9, "topRadius") == 0 && fieldPos + 9 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.topRadius, (void*)&shape.topRadius};
        }
        if (propertyName.compare(fieldPos, 12, "bottomRadius") == 0 && fieldPos + 12 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.bottomRadius, (void*)&shape.bottomRadius};
        }
        if (propertyName.compare(fieldPos, 7, "density") == 0 && fieldPos + 7 == propertyName.size()) {
            return {PropertyType::Float, UpdateFlags_Body3D, (void*)&defaultShape.density, (void*)&shape.density};
        }
        if (propertyName.compare(fieldPos, 6, "source") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defaultShape.source, (void*)&shape.source};
        }
        if (propertyName.compare(fieldPos, 12, "sourceEntity") == 0 && fieldPos + 12 == propertyName.size()) {
            return {PropertyType::Entity, UpdateFlags_Body3D, (void*)&defaultShape.sourceEntity, (void*)&shape.sourceEntity};
        }
        if (propertyName.compare(fieldPos, 11, "samplesSize") == 0 && fieldPos + 11 == propertyName.size()) {
            return {PropertyType::UInt, UpdateFlags_Body3D, (void*)&defaultShape.samplesSize, (void*)&shape.samplesSize};
        }
        if (propertyName.compare(fieldPos, 13, "bitsPerSample") == 0 && fieldPos + 13 == propertyName.size()) {
            return {PropertyType::UInt, UpdateFlags_Body3D, (void*)&defaultShape.bitsPerSample, (void*)&shape.bitsPerSample};
        }
        if (propertyName.compare(fieldPos, 12, "buildQuality") == 0 && fieldPos + 12 == propertyName.size()) {
            return {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defaultShape.buildQuality, (void*)&shape.buildQuality};
        }
        if (propertyName.compare(fieldPos, 11, "numVertices") == 0 && fieldPos + 11 == propertyName.size()) {
            return {PropertyType::UInt16, UpdateFlags_Body3D, (void*)&defaultShape.numVertices, (void*)&shape.numVertices};
        }
        if (propertyName.compare(fieldPos, 10, "numIndices") == 0 && fieldPos + 10 == propertyName.size()) {
            return {PropertyType::UInt16, UpdateFlags_Body3D, (void*)&defaultShape.numIndices, (void*)&shape.numIndices};
        }

        constexpr const char* verticesPrefix = "vertices[";
        if (propertyName.compare(fieldPos, 9, verticesPrefix) == 0) {
            size_t vertexPos = fieldPos + 9;
            size_t vertexIndex = 0;
            if (!parseIndex(propertyName, vertexPos, vertexIndex) || vertexPos >= propertyName.size() || propertyName[vertexPos] != ']') {
                return PropertyData();
            }

            if (vertexPos + 1 != propertyName.size()) {
                return PropertyData();
            }

            return {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&defaultShape.vertices[0], (void*)&shape.vertices[vertexIndex]};
        }

        return PropertyData();
    }

    // ── Resolve wrappers (single-property lookup) ──

    PropertyData resolveTransformPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Transform*>(comp), propertyName, kTransformProperties);
    }

    PropertyData resolveUIPropertyFast(void* comp, const std::string& propertyName) {
        if (comp && propertyName.compare(0, 15, "shaderTextures[") == 0)
            return resolveShaderTexture(static_cast<UIComponent*>(comp)->shaderTextures, propertyName);
        return resolveDirectProperties(static_cast<UIComponent*>(comp), propertyName, kUIProperties);
    }

    PropertyData resolveUILayoutPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<UILayoutComponent*>(comp), propertyName, kUILayoutProperties);
    }

    PropertyData resolveImagePropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ImageComponent*>(comp), propertyName, kImageProperties);
    }

    PropertyData resolveButtonPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ButtonComponent*>(comp), propertyName, kButtonProperties);
    }

    PropertyData resolveScrollbarPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ScrollbarComponent*>(comp), propertyName, kScrollbarProperties);
    }

    PropertyData resolveScrollViewPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ScrollViewComponent*>(comp), propertyName, kScrollViewProperties);
    }

    PropertyData resolveProgressbarPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ProgressbarComponent*>(comp), propertyName, kProgressbarProperties);
    }

    PropertyData resolveTextEditPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<TextEditComponent*>(comp), propertyName, kTextEditProperties);
    }

    PropertyData resolvePanelPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<PanelComponent*>(comp), propertyName, kPanelProperties);
    }

    PropertyData getSpritePropertyFast(SpriteComponent* comp, const std::string& propertyName) {
        SpriteComponent& def = getDefaultComponent<SpriteComponent>();

        if (!comp) {
            return PropertyData();
        }

        // Flat properties
        PropertyData result = resolveDirectProperties(comp, propertyName, kSpriteTopProperties);
        if (result.ref) return result;

        // numFramesRect
        if (propertyName == "numFramesRect") {
            // Frame definitions are animation metadata. They do not change the
            // sprite quad, so rebuilding it here only causes the texture to be
            // loaded again after applying a large slice operation.
            return {PropertyType::UInt, UpdateFlags_None, (void*)&def.numFramesRect, (void*)&comp->numFramesRect};
        }

        // framesRect[N].field
        if (propertyName.compare(0, 11, "framesRect[") != 0) {
            return PropertyData();
        }

        size_t pos = 11;
        size_t frameIndex = 0;
        if (!parseIndex(propertyName, pos, frameIndex) || pos >= propertyName.size() || propertyName[pos] != ']') {
            return PropertyData();
        }

        SpriteFrameData& frame = comp->framesRect[frameIndex];
        SpriteFrameData& defFrame = def.framesRect[0];

        pos++;
        if (pos == propertyName.size()) {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&defFrame, (void*)&frame};
        }
        if (propertyName[pos] != '.') {
            return PropertyData();
        }

        const size_t fieldPos = pos + 1;

        if (propertyName.compare(fieldPos, 4, "name") == 0 && fieldPos + 4 == propertyName.size()) {
            return {PropertyType::String, UpdateFlags_None, (void*)&defFrame.name, (void*)&frame.name};
        }
        if (propertyName.compare(fieldPos, 4, "rect") == 0 && fieldPos + 4 == propertyName.size()) {
            return {PropertyType::Vector4, UpdateFlags_None, (void*)&defFrame.rect, (void*)&frame.rect};
        }
        if (propertyName.compare(fieldPos, 6, "region") == 0 && fieldPos + 6 == propertyName.size()) {
            return {PropertyType::Vector4, UpdateFlags_None, (void*)&defFrame.region, (void*)&frame.region};
        }

        return PropertyData();
    }

    PropertyData resolveSpritePropertyFast(void* comp, const std::string& propertyName) {
        return getSpritePropertyFast(static_cast<SpriteComponent*>(comp), propertyName);
    }

    PropertyData getTilemapPropertyFast(TilemapComponent* comp, const std::string& propertyName) {
        TilemapComponent& def = getDefaultComponent<TilemapComponent>();

        if (!comp) {
            return PropertyData();
        }

        // Flat properties
        PropertyData result = resolveDirectProperties(comp, propertyName, kTilemapTopProperties);
        if (result.ref) return result;

        // numTilesRect
        if (propertyName == "numTilesRect") {
            return {PropertyType::UInt, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&def.numTilesRect, (void*)&comp->numTilesRect};
        }

        // numTiles
        if (propertyName == "numTiles") {
            return {PropertyType::UInt, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&def.numTiles, (void*)&comp->numTiles};
        }

        // numFrames
        if (propertyName == "numFrames") {
            return {PropertyType::UInt, UpdateFlags_Tilemap, (void*)&def.numFrames, (void*)&comp->numFrames};
        }

        // tilesRect[N].field
        if (propertyName.compare(0, 10, "tilesRect[") == 0) {
            size_t pos = 10;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }

            TileRectData& tileRect = comp->tilesRect[index];
            TileRectData& defTileRect = def.tilesRect[0];

            pos++;
            if (pos == propertyName.size()) {
                return {PropertyType::Custom, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTileRect, (void*)&tileRect};
            }
            if (propertyName[pos] != '.') {
                return PropertyData();
            }

            const size_t fieldPos = pos + 1;

            if (propertyName.compare(fieldPos, 4, "name") == 0 && fieldPos + 4 == propertyName.size()) {
                return {PropertyType::String, UpdateFlags_Tilemap, (void*)&defTileRect.name, (void*)&tileRect.name};
            }
            if (propertyName.compare(fieldPos, 9, "submeshId") == 0 && fieldPos + 9 == propertyName.size()) {
                return {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defTileRect.submeshId, (void*)&tileRect.submeshId};
            }
            if (propertyName.compare(fieldPos, 4, "rect") == 0 && fieldPos + 4 == propertyName.size()) {
                return {PropertyType::Vector4, UpdateFlags_Tilemap, (void*)&defTileRect.rect, (void*)&tileRect.rect};
            }
            if (propertyName.compare(fieldPos, 9, "collision") == 0 && fieldPos + 9 == propertyName.size()) {
                return {PropertyType::Bool, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTileRect.collision, (void*)&tileRect.collision};
            }

            return PropertyData();
        }

        // tiles[N].field
        if (propertyName.compare(0, 6, "tiles[") == 0) {
            size_t pos = 6;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }

            TileData& tile = comp->tiles[index];
            TileData& defTile = def.tiles[0];

            pos++;
            if (pos == propertyName.size()) {
                return {PropertyType::Custom, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile, (void*)&tile};
            }
            if (propertyName[pos] != '.') {
                return PropertyData();
            }

            const size_t fieldPos = pos + 1;

            if (propertyName.compare(fieldPos, 4, "name") == 0 && fieldPos + 4 == propertyName.size()) {
                return {PropertyType::String, UpdateFlags_Tilemap, (void*)&defTile.name, (void*)&tile.name};
            }
            if (propertyName.compare(fieldPos, 6, "rectId") == 0 && fieldPos + 6 == propertyName.size()) {
                return {PropertyType::Int, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.rectId, (void*)&tile.rectId};
            }
            if (propertyName.compare(fieldPos, 8, "position") == 0 && fieldPos + 8 == propertyName.size()) {
                return {PropertyType::Vector2, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.position, (void*)&tile.position};
            }
            if (propertyName.compare(fieldPos, 5, "width") == 0 && fieldPos + 5 == propertyName.size()) {
                return {PropertyType::Float, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.width, (void*)&tile.width};
            }
            if (propertyName.compare(fieldPos, 6, "height") == 0 && fieldPos + 6 == propertyName.size()) {
                return {PropertyType::Float, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.height, (void*)&tile.height};
            }
            if (propertyName.compare(fieldPos, std::string::npos, "flipH") == 0) {
                return {PropertyType::Bool, UpdateFlags_Tilemap, (void*)&defTile.flipH, (void*)&tile.flipH};
            }
            if (propertyName.compare(fieldPos, std::string::npos, "flipV") == 0) {
                return {PropertyType::Bool, UpdateFlags_Tilemap, (void*)&defTile.flipV, (void*)&tile.flipV};
            }
            if (propertyName.compare(fieldPos, std::string::npos, "flipD") == 0) {
                return {PropertyType::Bool, UpdateFlags_Tilemap, (void*)&defTile.flipD, (void*)&tile.flipD};
            }

            return PropertyData();
        }

        // frames[N].field
        if (propertyName.compare(0, 7, "frames[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }

            TileFrameData& frame = comp->frames[index];
            TileFrameData& defFrame = def.frames[0];

            pos++;
            if (propertyName.compare(pos, std::string::npos, ".rectId") == 0) {
                return {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defFrame.rectId, (void*)&frame.rectId};
            }
            if (propertyName.compare(pos, std::string::npos, ".frameId") == 0) {
                return {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defFrame.frameId, (void*)&frame.frameId};
            }
            if (propertyName.compare(pos, std::string::npos, ".time") == 0) {
                return {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defFrame.time, (void*)&frame.time};
            }

            return PropertyData();
        }

        return PropertyData();
    }

    PropertyData resolveTilemapPropertyFast(void* comp, const std::string& propertyName) {
        return getTilemapPropertyFast(static_cast<TilemapComponent*>(comp), propertyName);
    }

    PropertyData getTerrainFoliageLayerPropertyFast(TerrainFoliageLayer& layer, const std::string& fieldName) {
        static TerrainFoliageLayer def;
        if (fieldName == ".meshPath") return {PropertyType::String, UpdateFlags_Terrain_Foliage, &def.meshPath, &layer.meshPath};
        if (fieldName == ".densityMap") return {PropertyType::Texture, UpdateFlags_Terrain_Foliage, &def.densityMap, &layer.densityMap};
        if (fieldName == ".density") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.density, &layer.density};
        if (fieldName == ".minScale") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.minScale, &layer.minScale};
        if (fieldName == ".maxScale") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.maxScale, &layer.maxScale};
        if (fieldName == ".rotationJitter") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.rotationJitter, &layer.rotationJitter};
        if (fieldName == ".alignToNormal") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.alignToNormal, &layer.alignToNormal};
        if (fieldName == ".minSlope") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.minSlope, &layer.minSlope};
        if (fieldName == ".maxSlope") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.maxSlope, &layer.maxSlope};
        if (fieldName == ".minHeight") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.minHeight, &layer.minHeight};
        if (fieldName == ".maxHeight") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.maxHeight, &layer.maxHeight};
        if (fieldName == ".drawDistance") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.drawDistance, &layer.drawDistance};
        if (fieldName == ".minDrawDistance") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.minDrawDistance, &layer.minDrawDistance};
        if (fieldName == ".seed") return {PropertyType::UInt, UpdateFlags_Terrain_Foliage, &def.seed, &layer.seed};
        if (fieldName == ".castShadows") return {PropertyType::Bool, UpdateFlags_Terrain_Foliage, &def.castShadows, &layer.castShadows};
        if (fieldName == ".windSway") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.windSway, &layer.windSway};
        if (fieldName == ".collisionRadius") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.collisionRadius, &layer.collisionRadius};
        if (fieldName == ".collisionHeight") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.collisionHeight, &layer.collisionHeight};
        if (fieldName == ".lodBias") return {PropertyType::Float, UpdateFlags_Terrain_Foliage, &def.lodBias, &layer.lodBias};
        if (fieldName == ".shader") return {PropertyType::String, UpdateFlags_Terrain_Foliage, &def.shader, &layer.shader};
        if (fieldName == ".shaderUniforms") return {PropertyType::Custom, UpdateFlags_Terrain_Foliage, &def.shaderUniforms, &layer.shaderUniforms};

        return PropertyData();
    }

    PropertyData getTerrainSurfaceLayerPropertyFast(TerrainSurfaceLayer& layer, const std::string& fieldName) {
        static TerrainSurfaceLayer def;
        if (fieldName == ".pbr") return {PropertyType::Bool, UpdateFlags_Terrain_Texture, &def.pbr, &layer.pbr};
        if (fieldName == ".colorTexture") return {PropertyType::Texture, UpdateFlags_Terrain_Texture, &def.colorTexture, &layer.colorTexture};
        if (fieldName == ".normalTexture") return {PropertyType::Texture, UpdateFlags_Terrain_Texture, &def.normalTexture, &layer.normalTexture};
        if (fieldName == ".roughnessTexture") return {PropertyType::Texture, UpdateFlags_Terrain_Texture, &def.roughnessTexture, &layer.roughnessTexture};
        if (fieldName == ".metallicTexture") return {PropertyType::Texture, UpdateFlags_Terrain_Texture, &def.metallicTexture, &layer.metallicTexture};
        if (fieldName == ".occlusionTexture") return {PropertyType::Texture, UpdateFlags_Terrain_Texture, &def.occlusionTexture, &layer.occlusionTexture};
        if (fieldName == ".heightTexture") return {PropertyType::Texture, UpdateFlags_Terrain_Texture, &def.heightTexture, &layer.heightTexture};
        if (fieldName == ".colorFactor") return {PropertyType::Vector4, UpdateFlags_Terrain_Texture, &def.colorFactor, &layer.colorFactor};
        if (fieldName == ".normalStrength") return {PropertyType::Float, UpdateFlags_Terrain_Texture, &def.normalStrength, &layer.normalStrength};
        if (fieldName == ".roughnessFactor") return {PropertyType::Float, UpdateFlags_Terrain_Texture, &def.roughnessFactor, &layer.roughnessFactor};
        if (fieldName == ".metallicFactor") return {PropertyType::Float, UpdateFlags_Terrain_Texture, &def.metallicFactor, &layer.metallicFactor};
        if (fieldName == ".occlusionStrength") return {PropertyType::Float, UpdateFlags_Terrain_Texture, &def.occlusionStrength, &layer.occlusionStrength};
        if (fieldName == ".uvScale") return {PropertyType::Vector2, UpdateFlags_Terrain_Texture, &def.uvScale, &layer.uvScale};
        if (fieldName == ".uvOffset") return {PropertyType::Vector2, UpdateFlags_Terrain_Texture, &def.uvOffset, &layer.uvOffset};
        return PropertyData();
    }

    PropertyData getTerrainTexturePropertyFast(std::vector<Texture>& textures, const std::string& propertyName, size_t pos) {
        size_t index = 0;
        if (!parseIndex(propertyName, pos, index) || pos + 1 != propertyName.size() || propertyName[pos] != ']') {
            return PropertyData();
        }
        if (index >= textures.size()) {
            return PropertyData();
        }
        static Texture defTexture;
        return {PropertyType::Texture, UpdateFlags_Terrain_Texture, (void*)&defTexture, (void*)&textures[index]};
    }

    PropertyData resolveTerrainPropertyFast(void* compRef, const std::string& propertyName) {
        TerrainComponent* comp = static_cast<TerrainComponent*>(compRef);
        if (!comp) return PropertyData();

        PropertyData result = resolveDirectProperties(comp, propertyName, kTerrainProperties);
        if (result.ref) return result;

        TerrainComponent& def = getDefaultComponent<TerrainComponent>();

        if (propertyName == "ranges") {
            return {PropertyType::Custom, UpdateFlags_Terrain, (void*)&def.ranges, (void*)&comp->ranges};
        }

        if (propertyName.compare(0, 7, "ranges[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= comp->ranges.size()) {
                return PropertyData();
            }
            static float defValue = 0.0f;
            return {PropertyType::Float, UpdateFlags_Terrain, (void*)&defValue, (void*)&comp->ranges[index]};
        }

        if (propertyName == "blendMaps") {
            return {PropertyType::Custom, UpdateFlags_Terrain_Texture, (void*)&def.blendMaps, (void*)&comp->blendMaps};
        }

        if (propertyName.compare(0, 10, "blendMaps[") == 0) {
            return getTerrainTexturePropertyFast(comp->blendMaps, propertyName, 10);
        }

        if (propertyName == "surfaceLayers") {
            return {PropertyType::Custom, UpdateFlags_Terrain_Texture, (void*)&def.surfaceLayers, (void*)&comp->surfaceLayers};
        }

        if (propertyName.compare(0, 14, "surfaceLayers[") == 0) {
            size_t pos = 14;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (index >= comp->surfaceLayers.size()) {
                return PropertyData();
            }
            return getTerrainSurfaceLayerPropertyFast(comp->surfaceLayers[index], propertyName.substr(pos + 1));
        }

        if (propertyName == "foliageLayers") {
            return {PropertyType::Custom, UpdateFlags_Terrain_Foliage, (void*)&def.foliageLayers, (void*)&comp->foliageLayers};
        }

        if (propertyName.compare(0, 14, "foliageLayers[") == 0) {
            size_t pos = 14;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (index >= comp->foliageLayers.size()) {
                return PropertyData();
            }
            return getTerrainFoliageLayerPropertyFast(comp->foliageLayers[index], propertyName.substr(pos + 1));
        }

        return PropertyData();
    }

    PropertyData resolveLightPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<LightComponent*>(comp), propertyName, kLightProperties);
    }

    PropertyData resolveFogPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<FogComponent*>(comp), propertyName, kFogProperties);
    }

    PropertyData resolveMirrorPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<MirrorComponent*>(comp), propertyName, kMirrorProperties);
    }

    PropertyData resolveNetworkPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<NetworkComponent*>(comp), propertyName, kNetworkProperties);
    }

    PropertyData resolveReflectionProbePropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ReflectionProbeComponent*>(comp), propertyName, kReflectionProbeProperties);
    }

    PropertyData resolveLight2DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Light2DComponent*>(comp), propertyName, kLight2DProperties);
    }

    PropertyData resolveOccluder2DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Occluder2DComponent*>(comp), propertyName, kOccluder2DProperties);
    }

    PropertyData resolveCameraPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<CameraComponent*>(comp), propertyName, kCameraProperties);
    }

    PropertyData resolveAudioPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<SoundComponent*>(comp), propertyName, kSoundProperties);
    }

    PropertyData resolveWaterPropertyFast(void* comp, const std::string& propertyName) {
        if (comp && propertyName.compare(0, 15, "shaderTextures[") == 0)
            return resolveShaderTexture(static_cast<WaterComponent*>(comp)->shaderTextures, propertyName);
        return resolveDirectProperties(static_cast<WaterComponent*>(comp), propertyName, kWaterProperties);
    }

    PropertyData resolveWaterExclusionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<WaterExclusionComponent*>(comp), propertyName, kWaterExclusionProperties);
    }

    PropertyData resolveSkyPropertyFast(void* comp, const std::string& propertyName) {
        if (comp && propertyName.compare(0, 15, "shaderTextures[") == 0)
            return resolveShaderTexture(static_cast<SkyComponent*>(comp)->shaderTextures, propertyName);
        return resolveDirectProperties(static_cast<SkyComponent*>(comp), propertyName, kSkyProperties);
    }

    PropertyData resolveTextPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<TextComponent*>(comp), propertyName, kTextProperties);
    }

    PropertyData resolveJoint2DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Joint2DComponent*>(comp), propertyName, kJoint2DProperties);
    }

    PropertyData resolveJoint3DPropertyFast(void* comp, const std::string& propertyName) {
        Joint3DComponent* joint = static_cast<Joint3DComponent*>(comp);
        if (!joint) return PropertyData();

        // Flat properties from descriptor array
        PropertyData result = resolveDirectProperties(joint, propertyName, kJoint3DProperties);
        if (result.ref) return result;

        Joint3DComponent& def = getDefaultComponent<Joint3DComponent>();

        if (propertyName == "pathPoints") {
            return {PropertyType::Custom, UpdateFlags_Joint3D, (void*)&def.pathPoints, (void*)&joint->pathPoints};
        }

        // pathPoints[N]
        if (propertyName.compare(0, 11, "pathPoints[") == 0) {
            size_t pos = 11;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= joint->pathPoints.size()) {
                return PropertyData();
            }
            return {PropertyType::Vector3, UpdateFlags_Joint3D, (void*)&def.pathPosition, (void*)&joint->pathPoints[index]};
        }

        return PropertyData();
    }

    PropertyData resolveBody2DPropertyFast(void* comp, const std::string& propertyName) {
        return getBody2DPropertyFast(static_cast<Body2DComponent*>(comp), propertyName);
    }

    PropertyData resolveBody3DPropertyFast(void* comp, const std::string& propertyName) {
        return getBody3DPropertyFast(static_cast<Body3DComponent*>(comp), propertyName);
    }

    PropertyData getParticlesPropertyFast(ParticlesComponent* comp, const std::string& propertyName) {
        ParticlesComponent& def = getDefaultComponent<ParticlesComponent>();
        if (!comp) return PropertyData();

        // Top-level properties
        if (propertyName == "maxParticles") return {PropertyType::UInt, UpdateFlags_None, &def.maxParticles, &comp->maxParticles};
        if (propertyName == "emitter") return {PropertyType::Bool, UpdateFlags_None, &def.emitter, &comp->emitter};
        if (propertyName == "loop") return {PropertyType::Bool, UpdateFlags_None, &def.loop, &comp->loop};
        if (propertyName == "localSpace") return {PropertyType::Bool, UpdateFlags_None, &def.localSpace, &comp->localSpace};
        if (propertyName == "rate") return {PropertyType::Int, UpdateFlags_None, &def.rate, &comp->rate};
        if (propertyName == "maxPerUpdate") return {PropertyType::Int, UpdateFlags_None, &def.maxPerUpdate, &comp->maxPerUpdate};
        if (propertyName == "bursts") return {PropertyType::Custom, UpdateFlags_None, &def.bursts, &comp->bursts};

        // Life Initializer
        if (propertyName == "lifeInitializer.minLife") return {PropertyType::Float, UpdateFlags_None, &def.lifeInitializer.minLife, &comp->lifeInitializer.minLife};
        if (propertyName == "lifeInitializer.maxLife") return {PropertyType::Float, UpdateFlags_None, &def.lifeInitializer.maxLife, &comp->lifeInitializer.maxLife};

        // Position Initializer
        if (propertyName == "positionInitializer.shape") return {PropertyType::Enum, UpdateFlags_None, &def.positionInitializer.shape, &comp->positionInitializer.shape};
        if (propertyName == "positionInitializer.minPosition") return {PropertyType::Vector3, UpdateFlags_None, &def.positionInitializer.minPosition, &comp->positionInitializer.minPosition};
        if (propertyName == "positionInitializer.maxPosition") return {PropertyType::Vector3, UpdateFlags_None, &def.positionInitializer.maxPosition, &comp->positionInitializer.maxPosition};
        if (propertyName == "positionInitializer.radius") return {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.radius, &comp->positionInitializer.radius};
        if (propertyName == "positionInitializer.innerRadius") return {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.innerRadius, &comp->positionInitializer.innerRadius};
        if (propertyName == "positionInitializer.coneAngle") return {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.coneAngle, &comp->positionInitializer.coneAngle};
        if (propertyName == "positionInitializer.coneHeight") return {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.coneHeight, &comp->positionInitializer.coneHeight};

        // Position Modifier
        if (propertyName == "positionModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.positionModifier.fromTime, &comp->positionModifier.fromTime};
        if (propertyName == "positionModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.positionModifier.toTime, &comp->positionModifier.toTime};
        if (propertyName == "positionModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.positionModifier.function, &comp->positionModifier.function};
        if (propertyName == "positionModifier.fromPosition") return {PropertyType::Vector3, UpdateFlags_None, &def.positionModifier.fromPosition, &comp->positionModifier.fromPosition};
        if (propertyName == "positionModifier.toPosition") return {PropertyType::Vector3, UpdateFlags_None, &def.positionModifier.toPosition, &comp->positionModifier.toPosition};

        // Velocity Initializer
        if (propertyName == "velocityInitializer.minVelocity") return {PropertyType::Vector3, UpdateFlags_None, &def.velocityInitializer.minVelocity, &comp->velocityInitializer.minVelocity};
        if (propertyName == "velocityInitializer.maxVelocity") return {PropertyType::Vector3, UpdateFlags_None, &def.velocityInitializer.maxVelocity, &comp->velocityInitializer.maxVelocity};

        // Velocity Modifier
        if (propertyName == "velocityModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.velocityModifier.fromTime, &comp->velocityModifier.fromTime};
        if (propertyName == "velocityModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.velocityModifier.toTime, &comp->velocityModifier.toTime};
        if (propertyName == "velocityModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.velocityModifier.function, &comp->velocityModifier.function};
        if (propertyName == "velocityModifier.fromVelocity") return {PropertyType::Vector3, UpdateFlags_None, &def.velocityModifier.fromVelocity, &comp->velocityModifier.fromVelocity};
        if (propertyName == "velocityModifier.toVelocity") return {PropertyType::Vector3, UpdateFlags_None, &def.velocityModifier.toVelocity, &comp->velocityModifier.toVelocity};

        // Acceleration Initializer
        if (propertyName == "accelerationInitializer.minAcceleration") return {PropertyType::Vector3, UpdateFlags_None, &def.accelerationInitializer.minAcceleration, &comp->accelerationInitializer.minAcceleration};
        if (propertyName == "accelerationInitializer.maxAcceleration") return {PropertyType::Vector3, UpdateFlags_None, &def.accelerationInitializer.maxAcceleration, &comp->accelerationInitializer.maxAcceleration};

        // Acceleration Modifier
        if (propertyName == "accelerationModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.accelerationModifier.fromTime, &comp->accelerationModifier.fromTime};
        if (propertyName == "accelerationModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.accelerationModifier.toTime, &comp->accelerationModifier.toTime};
        if (propertyName == "accelerationModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.accelerationModifier.function, &comp->accelerationModifier.function};
        if (propertyName == "accelerationModifier.fromAcceleration") return {PropertyType::Vector3, UpdateFlags_None, &def.accelerationModifier.fromAcceleration, &comp->accelerationModifier.fromAcceleration};
        if (propertyName == "accelerationModifier.toAcceleration") return {PropertyType::Vector3, UpdateFlags_None, &def.accelerationModifier.toAcceleration, &comp->accelerationModifier.toAcceleration};

        // Color Initializer
        if (propertyName == "colorInitializer.minColor") return {PropertyType::Vector3, UpdateFlags_None, &def.colorInitializer.minColor, &comp->colorInitializer.minColor};
        if (propertyName == "colorInitializer.maxColor") return {PropertyType::Vector3, UpdateFlags_None, &def.colorInitializer.maxColor, &comp->colorInitializer.maxColor};
        if (propertyName == "colorInitializer.useSRGB") return {PropertyType::Bool, UpdateFlags_None, &def.colorInitializer.useSRGB, &comp->colorInitializer.useSRGB};

        // Color Modifier
        if (propertyName == "colorModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.colorModifier.fromTime, &comp->colorModifier.fromTime};
        if (propertyName == "colorModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.colorModifier.toTime, &comp->colorModifier.toTime};
        if (propertyName == "colorModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.colorModifier.function, &comp->colorModifier.function};
        if (propertyName == "colorModifier.fromColor") return {PropertyType::Vector3, UpdateFlags_None, &def.colorModifier.fromColor, &comp->colorModifier.fromColor};
        if (propertyName == "colorModifier.toColor") return {PropertyType::Vector3, UpdateFlags_None, &def.colorModifier.toColor, &comp->colorModifier.toColor};
        if (propertyName == "colorModifier.useSRGB") return {PropertyType::Bool, UpdateFlags_None, &def.colorModifier.useSRGB, &comp->colorModifier.useSRGB};

        // Color Gradient (overrides colorModifier when non-empty)
        if (propertyName == "colorGradient") return {PropertyType::Custom, UpdateFlags_None, &def.colorGradient, &comp->colorGradient};

        // Alpha Initializer
        if (propertyName == "alphaInitializer.minAlpha") return {PropertyType::Float, UpdateFlags_None, &def.alphaInitializer.minAlpha, &comp->alphaInitializer.minAlpha};
        if (propertyName == "alphaInitializer.maxAlpha") return {PropertyType::Float, UpdateFlags_None, &def.alphaInitializer.maxAlpha, &comp->alphaInitializer.maxAlpha};

        // Alpha Modifier
        if (propertyName == "alphaModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.fromTime, &comp->alphaModifier.fromTime};
        if (propertyName == "alphaModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.toTime, &comp->alphaModifier.toTime};
        if (propertyName == "alphaModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.alphaModifier.function, &comp->alphaModifier.function};
        if (propertyName == "alphaModifier.fromAlpha") return {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.fromAlpha, &comp->alphaModifier.fromAlpha};
        if (propertyName == "alphaModifier.toAlpha") return {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.toAlpha, &comp->alphaModifier.toAlpha};

        // Size Initializer
        if (propertyName == "sizeInitializer.minSize") return {PropertyType::Float, UpdateFlags_None, &def.sizeInitializer.minSize, &comp->sizeInitializer.minSize};
        if (propertyName == "sizeInitializer.maxSize") return {PropertyType::Float, UpdateFlags_None, &def.sizeInitializer.maxSize, &comp->sizeInitializer.maxSize};

        // Size Modifier
        if (propertyName == "sizeModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.fromTime, &comp->sizeModifier.fromTime};
        if (propertyName == "sizeModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.toTime, &comp->sizeModifier.toTime};
        if (propertyName == "sizeModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.sizeModifier.function, &comp->sizeModifier.function};
        if (propertyName == "sizeModifier.fromSize") return {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.fromSize, &comp->sizeModifier.fromSize};
        if (propertyName == "sizeModifier.toSize") return {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.toSize, &comp->sizeModifier.toSize};

        // Sprite Initializer
        if (propertyName == "spriteInitializer.frames") return {PropertyType::Custom, UpdateFlags_None, &def.spriteInitializer.frames, &comp->spriteInitializer.frames};

        // Sprite Modifier
        if (propertyName == "spriteModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.spriteModifier.fromTime, &comp->spriteModifier.fromTime};
        if (propertyName == "spriteModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.spriteModifier.toTime, &comp->spriteModifier.toTime};
        if (propertyName == "spriteModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.spriteModifier.function, &comp->spriteModifier.function};
        if (propertyName == "spriteModifier.frames") return {PropertyType::Custom, UpdateFlags_None, &def.spriteModifier.frames, &comp->spriteModifier.frames};

        // Rotation Initializer
        if (propertyName == "rotationInitializer.minRotation") return {PropertyType::Quat, UpdateFlags_None, &def.rotationInitializer.minRotation, &comp->rotationInitializer.minRotation};
        if (propertyName == "rotationInitializer.maxRotation") return {PropertyType::Quat, UpdateFlags_None, &def.rotationInitializer.maxRotation, &comp->rotationInitializer.maxRotation};
        if (propertyName == "rotationInitializer.shortestPath") return {PropertyType::Bool, UpdateFlags_None, &def.rotationInitializer.shortestPath, &comp->rotationInitializer.shortestPath};

        // Rotation Modifier
        if (propertyName == "rotationModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.rotationModifier.fromTime, &comp->rotationModifier.fromTime};
        if (propertyName == "rotationModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.rotationModifier.toTime, &comp->rotationModifier.toTime};
        if (propertyName == "rotationModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.rotationModifier.function, &comp->rotationModifier.function};
        if (propertyName == "rotationModifier.fromRotation") return {PropertyType::Quat, UpdateFlags_None, &def.rotationModifier.fromRotation, &comp->rotationModifier.fromRotation};
        if (propertyName == "rotationModifier.toRotation") return {PropertyType::Quat, UpdateFlags_None, &def.rotationModifier.toRotation, &comp->rotationModifier.toRotation};
        if (propertyName == "rotationModifier.shortestPath") return {PropertyType::Bool, UpdateFlags_None, &def.rotationModifier.shortestPath, &comp->rotationModifier.shortestPath};

        // Scale Initializer
        if (propertyName == "scaleInitializer.minScale") return {PropertyType::Vector3, UpdateFlags_None, &def.scaleInitializer.minScale, &comp->scaleInitializer.minScale};
        if (propertyName == "scaleInitializer.maxScale") return {PropertyType::Vector3, UpdateFlags_None, &def.scaleInitializer.maxScale, &comp->scaleInitializer.maxScale};
        if (propertyName == "scaleInitializer.linearSort") return {PropertyType::Bool, UpdateFlags_None, &def.scaleInitializer.linearSort, &comp->scaleInitializer.linearSort};

        // Scale Modifier
        if (propertyName == "scaleModifier.fromTime") return {PropertyType::Float, UpdateFlags_None, &def.scaleModifier.fromTime, &comp->scaleModifier.fromTime};
        if (propertyName == "scaleModifier.toTime") return {PropertyType::Float, UpdateFlags_None, &def.scaleModifier.toTime, &comp->scaleModifier.toTime};
        if (propertyName == "scaleModifier.function") return {PropertyType::Ease, UpdateFlags_None, &def.scaleModifier.function, &comp->scaleModifier.function};
        if (propertyName == "scaleModifier.fromScale") return {PropertyType::Vector3, UpdateFlags_None, &def.scaleModifier.fromScale, &comp->scaleModifier.fromScale};
        if (propertyName == "scaleModifier.toScale") return {PropertyType::Vector3, UpdateFlags_None, &def.scaleModifier.toScale, &comp->scaleModifier.toScale};

        return PropertyData();
    }

    PropertyData resolveParticlesPropertyFast(void* comp, const std::string& propertyName) {
        return getParticlesPropertyFast(static_cast<ParticlesComponent*>(comp), propertyName);
    }

    PropertyData getInstancedMeshPropertyFast(InstancedMeshComponent* comp, const std::string& propertyName) {
        InstancedMeshComponent& def = getDefaultComponent<InstancedMeshComponent>();
        if (propertyName == "maxInstances") return {PropertyType::UInt, UpdateFlags_Mesh_Reload, &def.maxInstances, &comp->maxInstances};
        // distanceFade picks the shader variant, so changing it needs the reload that
        // fadeStart and fadeEnd, which are plain uniforms, do not.
        if (propertyName == "distanceFade") return {PropertyType::Bool, UpdateFlags_Mesh_Reload, &def.distanceFade, &comp->distanceFade};
        if (propertyName == "gpuCulling") return {PropertyType::Bool, UpdateFlags_Instanced_Mesh, &def.gpuCulling, &comp->gpuCulling};
        if (propertyName == "occlusionCulling") return {PropertyType::Bool, UpdateFlags_Instanced_Mesh, &def.occlusionCulling, &comp->occlusionCulling};
        if (propertyName == "cullInstances") return {PropertyType::Bool, UpdateFlags_Instanced_Mesh, &def.cullInstances, &comp->cullInstances};
        if (propertyName == "fadeStart") return {PropertyType::Float, UpdateFlags_None, &def.fadeStart, &comp->fadeStart};
        if (propertyName == "cullDistance") return {PropertyType::Float, UpdateFlags_None, &def.cullDistance, &comp->cullDistance};
        if (propertyName == "fadeEnd") return {PropertyType::Float, UpdateFlags_None, &def.fadeEnd, &comp->fadeEnd};
        if (propertyName == "instancedBillboard") return {PropertyType::Bool, UpdateFlags_Mesh_Reload, &def.instancedBillboard, &comp->instancedBillboard};
        if (propertyName == "instancedCylindricalBillboard") return {PropertyType::Bool, UpdateFlags_Mesh_Reload, &def.instancedCylindricalBillboard, &comp->instancedCylindricalBillboard};

        if (propertyName == "instances") {
            static std::vector<InstanceData> defInstances;
            return {PropertyType::Custom, UpdateFlags_Instanced_Mesh, (void*)&defInstances, (void*)&comp->instances};
        }

        if (propertyName.compare(0, 10, "instances[") == 0) {
            size_t pos = 10;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') return PropertyData();
            if (pos + 1 >= propertyName.size()) return PropertyData();
            std::string fieldName = propertyName.substr(pos + 1);
            if (index >= comp->instances.size()) return PropertyData();
            if (fieldName == ".position") {
                static Vector3 defPos = Vector3(0.0f, 0.0f, 0.0f);
                return {PropertyType::Vector3, UpdateFlags_Instanced_Mesh, (void*)&defPos, (void*)&comp->instances[index].position};
            }
            if (fieldName == ".rotation") {
                static Quaternion defRot;
                return {PropertyType::Quat, UpdateFlags_Instanced_Mesh, (void*)&defRot, (void*)&comp->instances[index].rotation};
            }
            if (fieldName == ".scale") {
                static Vector3 defScale = Vector3(1.0f, 1.0f, 1.0f);
                return {PropertyType::Vector3, UpdateFlags_Instanced_Mesh, (void*)&defScale, (void*)&comp->instances[index].scale};
            }
            if (fieldName == ".color") {
                static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
                return {PropertyType::Vector4, UpdateFlags_Instanced_Mesh, (void*)&defColor, (void*)&comp->instances[index].color};
            }
            if (fieldName == ".custom") {
                static Vector4 defCustom = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
                return {PropertyType::Vector4, UpdateFlags_Instanced_Mesh, (void*)&defCustom, (void*)&comp->instances[index].custom};
            }
            if (fieldName == ".visible") {
                static bool defVisible = true;
                return {PropertyType::Bool, UpdateFlags_Instanced_Mesh, (void*)&defVisible, (void*)&comp->instances[index].visible};
            }
        }

        return PropertyData();
    }

    PropertyData resolveInstancedMeshPropertyFast(void* comp, const std::string& propertyName) {
        return getInstancedMeshPropertyFast(static_cast<InstancedMeshComponent*>(comp), propertyName);
    }

    void enumerateInstancedMeshProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        InstancedMeshComponent* comp = static_cast<InstancedMeshComponent*>(compRef);
        InstancedMeshComponent& def = getDefaultComponent<InstancedMeshComponent>();
        ps["maxInstances"] = {PropertyType::UInt, UpdateFlags_Mesh_Reload, &def.maxInstances, comp ? &comp->maxInstances : nullptr};
        ps["distanceFade"] = {PropertyType::Bool, UpdateFlags_Mesh_Reload, &def.distanceFade, comp ? &comp->distanceFade : nullptr};
        ps["gpuCulling"] = {PropertyType::Bool, UpdateFlags_Instanced_Mesh, &def.gpuCulling, comp ? &comp->gpuCulling : nullptr};
        ps["occlusionCulling"] = {PropertyType::Bool, UpdateFlags_Instanced_Mesh, &def.occlusionCulling, comp ? &comp->occlusionCulling : nullptr};
        ps["cullInstances"] = {PropertyType::Bool, UpdateFlags_Instanced_Mesh, &def.cullInstances, comp ? &comp->cullInstances : nullptr};
        ps["fadeStart"] = {PropertyType::Float, UpdateFlags_None, &def.fadeStart, comp ? &comp->fadeStart : nullptr};
        ps["cullDistance"] = {PropertyType::Float, UpdateFlags_None, &def.cullDistance, comp ? &comp->cullDistance : nullptr};
        ps["fadeEnd"] = {PropertyType::Float, UpdateFlags_None, &def.fadeEnd, comp ? &comp->fadeEnd : nullptr};
        ps["instancedBillboard"] = {PropertyType::Bool, UpdateFlags_Mesh_Reload, &def.instancedBillboard, comp ? &comp->instancedBillboard : nullptr};
        ps["instancedCylindricalBillboard"] = {PropertyType::Bool, UpdateFlags_Mesh_Reload, &def.instancedCylindricalBillboard, comp ? &comp->instancedCylindricalBillboard : nullptr};
        static std::vector<InstanceData> defInstances;
        ps["instances"] = {PropertyType::Custom, UpdateFlags_Instanced_Mesh, (void*)&defInstances, comp ? (void*)&comp->instances : nullptr};
        if (comp) {
            static Vector3 defPos = Vector3(0.0f, 0.0f, 0.0f);
            static Quaternion defRot;
            static Vector3 defScale = Vector3(1.0f, 1.0f, 1.0f);
            static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
            static Vector4 defCustom = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
            static bool defVisible = true;
            for (size_t i = 0; i < comp->instances.size(); i++) {
                std::string prefix = "instances[" + std::to_string(i) + "]";
                ps[prefix + ".position"] = {PropertyType::Vector3, UpdateFlags_Instanced_Mesh, (void*)&defPos, (void*)&comp->instances[i].position};
                ps[prefix + ".rotation"] = {PropertyType::Quat, UpdateFlags_Instanced_Mesh, (void*)&defRot, (void*)&comp->instances[i].rotation};
                ps[prefix + ".scale"] = {PropertyType::Vector3, UpdateFlags_Instanced_Mesh, (void*)&defScale, (void*)&comp->instances[i].scale};
                ps[prefix + ".color"] = {PropertyType::Vector4, UpdateFlags_Instanced_Mesh, (void*)&defColor, (void*)&comp->instances[i].color};
                ps[prefix + ".custom"] = {PropertyType::Vector4, UpdateFlags_Instanced_Mesh, (void*)&defCustom, (void*)&comp->instances[i].custom};
                ps[prefix + ".visible"] = {PropertyType::Bool, UpdateFlags_Instanced_Mesh, (void*)&defVisible, (void*)&comp->instances[i].visible};
            }
        }
    }

    PropertyData resolveActionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ActionComponent*>(comp), propertyName, kActionProperties);
    }

    PropertyData resolveTimedActionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<TimedActionComponent*>(comp), propertyName, kTimedActionProperties);
    }

    PropertyData resolvePositionActionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<PositionActionComponent*>(comp), propertyName, kPositionActionProperties);
    }

    PropertyData resolveRotationActionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<RotationActionComponent*>(comp), propertyName, kRotationActionProperties);
    }

    PropertyData resolveScaleActionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ScaleActionComponent*>(comp), propertyName, kScaleActionProperties);
    }

    PropertyData resolveColorActionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<ColorActionComponent*>(comp), propertyName, kColorActionProperties);
    }

    PropertyData resolveAlphaActionPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<AlphaActionComponent*>(comp), propertyName, kAlphaActionProperties);
    }

    PropertyData resolveSpriteAnimationPropertyFast(void* compRef, const std::string& propertyName) {
        SpriteAnimationComponent* comp = static_cast<SpriteAnimationComponent*>(compRef);
        if (!comp) return PropertyData();

        PropertyData result = resolveDirectProperties(comp, propertyName, kSpriteAnimationProperties);
        if (result.ref) return result;

        SpriteAnimationComponent& def = getDefaultComponent<SpriteAnimationComponent>();

        if (propertyName.compare(0, 7, "frames[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') return PropertyData();
            // the editor's arrays grow, the export sizes them
            if (comp->frames.validIndex(index)) {
                return {PropertyType::Int, UpdateFlags_None, (void*)&def.frames[0], (void*)&comp->frames[index]};
            }
        }
        if (propertyName.compare(0, 11, "framesTime[") == 0) {
            size_t pos = 11;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') return PropertyData();
            if (comp->framesTime.validIndex(index)) {
                return {PropertyType::Int, UpdateFlags_None, (void*)&def.framesTime[0], (void*)&comp->framesTime[index]};
            }
        }
        return PropertyData();
    }

    PropertyData resolveAnimationPropertyFast(void* compRef, const std::string& propertyName) {
        AnimationComponent* comp = static_cast<AnimationComponent*>(compRef);
        if (!comp) return PropertyData();

        PropertyData result = resolveDirectProperties(comp, propertyName, kAnimationProperties);
        if (result.ref) return result;

        AnimationComponent& def = getDefaultComponent<AnimationComponent>();

        if (propertyName == "actions") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.actions, (void*)&comp->actions};
        }

        if (propertyName.compare(0, 8, "actions[") == 0) {
            size_t pos = 8;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index)) return PropertyData();
            if (pos + 1 >= propertyName.length() || propertyName[pos] != ']') return PropertyData();
            if (index < comp->actions.size()) {
                std::string fieldName = propertyName.substr(pos + 1);
                if (fieldName == ".startTime") {
                    static float defStartTime = 0;
                    return {PropertyType::Float, UpdateFlags_None, (void*)&defStartTime, (void*)&comp->actions[index].startTime};
                }
                if (fieldName == ".duration") {
                    static float defDuration = 0;
                    return {PropertyType::Float, UpdateFlags_None, (void*)&defDuration, (void*)&comp->actions[index].duration};
                }
                if (fieldName == ".action") {
                    static Entity defAction = NULL_ENTITY;
                    return {PropertyType::Entity, UpdateFlags_None, (void*)&defAction, (void*)&comp->actions[index].action};
                }
                if (fieldName == ".track") {
                    static uint32_t defTrack = 0;
                    return {PropertyType::UInt, UpdateFlags_None, (void*)&defTrack, (void*)&comp->actions[index].track};
                }
            }
        }

        return PropertyData();
    }

    PropertyData resolveModelPropertyFast(void* compRef, const std::string& propertyName) {
        ModelComponent* comp = static_cast<ModelComponent*>(compRef);
        if (!comp) return PropertyData();

        ModelComponent& def = getDefaultComponent<ModelComponent>();

        if (propertyName == "filename") {
            return {PropertyType::String, UpdateFlags_Model, (void*)&def.filename, (void*)&comp->filename};
        }

        if (propertyName == "mergeStaticMeshes") {
            return {PropertyType::Bool, UpdateFlags_Model, (void*)&def.mergeStaticMeshes, (void*)&comp->mergeStaticMeshes};
        }

        if (propertyName == "skeleton") {
            return {PropertyType::Entity, UpdateFlags_Mesh_Reload, (void*)&def.skeleton, (void*)&comp->skeleton};
        }

        if (propertyName == "animations") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.animations, (void*)&comp->animations};
        }

        if (propertyName.compare(0, 11, "animations[") == 0) {
            size_t pos = 11;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= comp->animations.size()) {
                return PropertyData();
            }
            static Entity defEntity = NULL_ENTITY;
            return {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&comp->animations[index]};
        }

        return PropertyData();
    }

    PropertyData resolveMeshPropertyFast(void* comp, const std::string& propertyName) {
        return getMeshPropertyFast(static_cast<MeshComponent*>(comp), propertyName);
    }

    PropertyData resolveUIContainerPropertyFast(void* comp, const std::string& propertyName) {
        return getUIContainerPropertyFast(static_cast<UIContainerComponent*>(comp), propertyName);
    }

    PropertyData resolveScriptPropertyFast(void* comp, const std::string& propertyName) {
        return getScriptPropertyFast(static_cast<ScriptComponent*>(comp), propertyName);
    }

    PropertyData resolveBundlePropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<BundleComponent*>(comp), propertyName, kBundleProperties);
    }

    PropertyData resolveBonePropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<BoneComponent*>(comp), propertyName, kBoneProperties);
    }

    PropertyData resolveSkinPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<SkinComponent*>(comp), propertyName, kSkinProperties);
    }

    PropertyData resolveCharacter3DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Character3DComponent*>(comp), propertyName, kCharacter3DProperties);
    }

    PropertyData resolveCharacter2DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Character2DComponent*>(comp), propertyName, kCharacter2DProperties);
    }

    PropertyData resolveSoftBody3DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<SoftBody3DComponent*>(comp), propertyName, kSoftBody3DProperties);
    }

    // a field of one part, as "parts[2].radius"
    PropertyData resolveRagdoll3DPartProperty(Ragdoll3DPart& part, const std::string& field) {
        static Ragdoll3DPart def;
        if (field == "bone") return {PropertyType::String, UpdateFlags_Ragdoll3D, (void*)&def.bone, (void*)&part.bone};
        if (field == "shape") return {PropertyType::Enum, UpdateFlags_Ragdoll3D, (void*)&def.shape, (void*)&part.shape};
        if (field == "position") return {PropertyType::Vector3, UpdateFlags_Ragdoll3D, (void*)&def.position, (void*)&part.position};
        if (field == "rotation") return {PropertyType::Quat, UpdateFlags_Ragdoll3D, (void*)&def.rotation, (void*)&part.rotation};
        if (field == "radius") return {PropertyType::Float, UpdateFlags_Ragdoll3D, (void*)&def.radius, (void*)&part.radius};
        if (field == "halfHeight") return {PropertyType::Float, UpdateFlags_Ragdoll3D, (void*)&def.halfHeight, (void*)&part.halfHeight};
        if (field == "size") return {PropertyType::Vector3, UpdateFlags_Ragdoll3D, (void*)&def.size, (void*)&part.size};
        if (field == "twistAxis") return {PropertyType::Vector3, UpdateFlags_Ragdoll3D, (void*)&def.twistAxis, (void*)&part.twistAxis};
        if (field == "planeAxis") return {PropertyType::Vector3, UpdateFlags_Ragdoll3D, (void*)&def.planeAxis, (void*)&part.planeAxis};
        if (field == "normalHalfConeAngle") return {PropertyType::Float, UpdateFlags_Ragdoll3D, (void*)&def.normalHalfConeAngle, (void*)&part.normalHalfConeAngle};
        if (field == "planeHalfConeAngle") return {PropertyType::Float, UpdateFlags_Ragdoll3D, (void*)&def.planeHalfConeAngle, (void*)&part.planeHalfConeAngle};
        if (field == "twistMinAngle") return {PropertyType::Float, UpdateFlags_Ragdoll3D, (void*)&def.twistMinAngle, (void*)&part.twistMinAngle};
        if (field == "twistMaxAngle") return {PropertyType::Float, UpdateFlags_Ragdoll3D, (void*)&def.twistMaxAngle, (void*)&part.twistMaxAngle};
        if (field == "kinematic") return {PropertyType::Bool, UpdateFlags_Ragdoll3D_Mode, (void*)&def.kinematic, (void*)&part.kinematic};
        return PropertyData();
    }

    PropertyData resolveBone2DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Bone2DComponent*>(comp), propertyName, kBone2DProperties);
    }

    PropertyData resolveIK2DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<IK2DComponent*>(comp), propertyName, kIK2DProperties);
    }

    PropertyData resolveIK3DChainProperty(IK3DChain& chain, const std::string& field) {
        static IK3DChain def;
        if (field == "bone") return {PropertyType::String, UpdateFlags_None, (void*)&def.bone, (void*)&chain.bone};
        if (field == "type") return {PropertyType::Enum, UpdateFlags_None, (void*)&def.type, (void*)&chain.type};
        if (field == "target") return {PropertyType::Entity, UpdateFlags_None, (void*)&def.target, (void*)&chain.target};
        if (field == "pole") return {PropertyType::Entity, UpdateFlags_None, (void*)&def.pole, (void*)&chain.pole};
        if (field == "chainLength") return {PropertyType::UInt, UpdateFlags_None, (void*)&def.chainLength, (void*)&chain.chainLength};
        if (field == "weight") return {PropertyType::Float, UpdateFlags_None, (void*)&def.weight, (void*)&chain.weight};
        if (field == "matchRotation") return {PropertyType::Bool, UpdateFlags_None, (void*)&def.matchRotation, (void*)&chain.matchRotation};
        if (field == "axis") return {PropertyType::Vector3, UpdateFlags_None, (void*)&def.axis, (void*)&chain.axis};
        if (field == "iterations") return {PropertyType::UInt, UpdateFlags_None, (void*)&def.iterations, (void*)&chain.iterations};
        return PropertyData();
    }

    PropertyData resolveIK3DPropertyFast(void* compRef, const std::string& propertyName) {
        IK3DComponent* comp = static_cast<IK3DComponent*>(compRef);
        if (!comp) {
            return PropertyData();
        }

        constexpr const char* chainPrefix = "chains[";
        if (propertyName.compare(0, 7, chainPrefix) != 0) {
            return resolveDirectProperties(comp, propertyName, kIK3DProperties);
        }

        size_t pos = 7;
        size_t chainIndex = 0;
        if (!parseIndex(propertyName, pos, chainIndex) || pos >= propertyName.size() || propertyName[pos] != ']' || chainIndex >= comp->chains.size()) {
            return PropertyData();
        }

        pos++;
        if (pos >= propertyName.size() || propertyName[pos] != '.') {
            return PropertyData();
        }

        return resolveIK3DChainProperty(comp->chains[chainIndex], propertyName.substr(pos + 1));
    }

    PropertyData resolveSkin2DPropertyFast(void* comp, const std::string& propertyName) {
        return resolveDirectProperties(static_cast<Skin2DComponent*>(comp), propertyName, kSkin2DProperties);
    }

    PropertyData resolveRagdoll2DPartProperty(Ragdoll2DPart& part, const std::string& field) {
        static Ragdoll2DPart def;
        if (field == "bone") return {PropertyType::String, UpdateFlags_Ragdoll2D, (void*)&def.bone, (void*)&part.bone};
        if (field == "shape") return {PropertyType::Enum, UpdateFlags_Ragdoll2D, (void*)&def.shape, (void*)&part.shape};
        if (field == "position") return {PropertyType::Vector2, UpdateFlags_Ragdoll2D, (void*)&def.position, (void*)&part.position};
        if (field == "rotation") return {PropertyType::Float, UpdateFlags_Ragdoll2D, (void*)&def.rotation, (void*)&part.rotation};
        if (field == "radius") return {PropertyType::Float, UpdateFlags_Ragdoll2D, (void*)&def.radius, (void*)&part.radius};
        if (field == "halfLength") return {PropertyType::Float, UpdateFlags_Ragdoll2D, (void*)&def.halfLength, (void*)&part.halfLength};
        if (field == "size") return {PropertyType::Vector2, UpdateFlags_Ragdoll2D, (void*)&def.size, (void*)&part.size};
        if (field == "lowerAngle") return {PropertyType::Float, UpdateFlags_Ragdoll2D, (void*)&def.lowerAngle, (void*)&part.lowerAngle};
        if (field == "upperAngle") return {PropertyType::Float, UpdateFlags_Ragdoll2D, (void*)&def.upperAngle, (void*)&part.upperAngle};
        if (field == "kinematic") return {PropertyType::Bool, UpdateFlags_Ragdoll2D_Mode, (void*)&def.kinematic, (void*)&part.kinematic};
        return PropertyData();
    }

    PropertyData resolveRagdoll2DPropertyFast(void* compRef, const std::string& propertyName) {
        Ragdoll2DComponent* comp = static_cast<Ragdoll2DComponent*>(compRef);
        if (!comp) {
            return PropertyData();
        }

        constexpr const char* partPrefix = "parts[";
        if (propertyName.compare(0, 6, partPrefix) != 0) {
            return resolveDirectProperties(comp, propertyName, kRagdoll2DProperties);
        }

        size_t pos = 6;
        size_t partIndex = 0;
        if (!parseIndex(propertyName, pos, partIndex) || pos >= propertyName.size() || propertyName[pos] != ']' || partIndex >= comp->parts.size()) {
            return PropertyData();
        }

        pos++;
        if (pos >= propertyName.size() || propertyName[pos] != '.') {
            return PropertyData();
        }

        return resolveRagdoll2DPartProperty(comp->parts[partIndex], propertyName.substr(pos + 1));
    }

    PropertyData resolveRagdoll3DPropertyFast(void* compRef, const std::string& propertyName) {
        Ragdoll3DComponent* comp = static_cast<Ragdoll3DComponent*>(compRef);
        if (!comp) {
            return PropertyData();
        }

        constexpr const char* partPrefix = "parts[";
        if (propertyName.compare(0, 6, partPrefix) != 0) {
            return resolveDirectProperties(comp, propertyName, kRagdoll3DProperties);
        }

        size_t pos = 6;
        size_t partIndex = 0;
        if (!parseIndex(propertyName, pos, partIndex) || pos >= propertyName.size() || propertyName[pos] != ']' || partIndex >= comp->parts.size()) {
            return PropertyData();
        }

        pos++;
        if (pos >= propertyName.size() || propertyName[pos] != '.') {
            return PropertyData();
        }

        return resolveRagdoll3DPartProperty(comp->parts[partIndex], propertyName.substr(pos + 1));
    }

    // a field of one axle, as "axles[0].grip"
    PropertyData resolveVehicle3DAxleProperty(Vehicle3DAxle& axle, const std::string& field) {
        static Vehicle3DAxle def;
        if (field == "leftWheel") return {PropertyType::Entity, UpdateFlags_None, (void*)&def.leftWheel, (void*)&axle.leftWheel};
        if (field == "rightWheel") return {PropertyType::Entity, UpdateFlags_None, (void*)&def.rightWheel, (void*)&axle.rightWheel};
        if (field == "wheelRadius") return {PropertyType::Float, UpdateFlags_None, (void*)&def.wheelRadius, (void*)&axle.wheelRadius};
        if (field == "wheelWidth") return {PropertyType::Float, UpdateFlags_None, (void*)&def.wheelWidth, (void*)&axle.wheelWidth};
        if (field == "steerAngle") return {PropertyType::Float, UpdateFlags_None, (void*)&def.steerAngle, (void*)&axle.steerAngle};
        if (field == "driven") return {PropertyType::Bool, UpdateFlags_None, (void*)&def.driven, (void*)&axle.driven};
        if (field == "handbrake") return {PropertyType::Bool, UpdateFlags_None, (void*)&def.handbrake, (void*)&axle.handbrake};
        if (field == "grip") return {PropertyType::Float, UpdateFlags_None, (void*)&def.grip, (void*)&axle.grip};
        if (field == "suspensionTravel") return {PropertyType::Float, UpdateFlags_None, (void*)&def.suspensionTravel, (void*)&axle.suspensionTravel};
        if (field == "suspensionFrequency") return {PropertyType::Float, UpdateFlags_None, (void*)&def.suspensionFrequency, (void*)&axle.suspensionFrequency};
        if (field == "suspensionDamping") return {PropertyType::Float, UpdateFlags_None, (void*)&def.suspensionDamping, (void*)&axle.suspensionDamping};
        return PropertyData();
    }

    PropertyData resolveVehicle3DPropertyFast(void* compRef, const std::string& propertyName) {
        Vehicle3DComponent* comp = static_cast<Vehicle3DComponent*>(compRef);
        if (!comp) {
            return PropertyData();
        }

        constexpr const char* axlePrefix = "axles[";
        if (propertyName.compare(0, 6, axlePrefix) != 0) {
            return resolveDirectProperties(comp, propertyName, kVehicle3DProperties);
        }

        size_t pos = 6;
        size_t axleIndex = 0;
        if (!parseIndex(propertyName, pos, axleIndex) || pos >= propertyName.size() || propertyName[pos] != ']' || axleIndex >= comp->axles.size()) {
            return PropertyData();
        }

        pos++;
        if (pos >= propertyName.size() || propertyName[pos] != '.') {
            return PropertyData();
        }

        return resolveVehicle3DAxleProperty(comp->axles[axleIndex], propertyName.substr(pos + 1));
    }

    PropertyData resolveKeyframeTracksPropertyFast(void* comp, const std::string& propertyName) {
        KeyframeTracksComponent* trackComp = static_cast<KeyframeTracksComponent*>(comp);
        if (!trackComp) return PropertyData();

        PropertyData result = resolveDirectProperties(trackComp, propertyName, kKeyframeTracksProperties);
        if (result.ref) return result;

        KeyframeTracksComponent& def = getDefaultComponent<KeyframeTracksComponent>();

        if (propertyName == "times") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.times, (void*)&trackComp->times};
        }

        if (propertyName.compare(0, 6, "times[") == 0) {
            size_t pos = 6;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= trackComp->times.size()) {
                return PropertyData();
            }
            static float defValue = 0.0f;
            return {PropertyType::Float, UpdateFlags_None, (void*)&defValue, (void*)&trackComp->times[index]};
        }

        if (propertyName == "easings") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.easings, (void*)&trackComp->easings};
        }

        if (propertyName.compare(0, 8, "easings[") == 0) {
            size_t pos = 8;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= trackComp->easings.size()) {
                return PropertyData();
            }
            static EaseType defValue = EaseType::LINEAR;
            return {PropertyType::Enum, UpdateFlags_None, (void*)&defValue, (void*)&trackComp->easings[index]};
        }

        return PropertyData();
    }

    PropertyData resolveTranslateTracksPropertyFast(void* comp, const std::string& propertyName) {
        TranslateTracksComponent* trackComp = static_cast<TranslateTracksComponent*>(comp);
        if (!trackComp) return PropertyData();

        TranslateTracksComponent& def = getDefaultComponent<TranslateTracksComponent>();

        if (propertyName == "values") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, (void*)&trackComp->values};
        }

        // Hermite tangents (GLTF CUBICSPLINE), kept mirrored with values by key-edit commands
        if (propertyName == "inTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, (void*)&trackComp->inTangents};
        }
        if (propertyName == "outTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, (void*)&trackComp->outTangents};
        }

        if (propertyName.compare(0, 7, "values[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= trackComp->values.size()) {
                return PropertyData();
            }
            static Vector3 defValue = Vector3::ZERO;
            return {PropertyType::Vector3, UpdateFlags_None, (void*)&defValue, (void*)&trackComp->values[index]};
        }

        return PropertyData();
    }

    PropertyData resolveRotateTracksPropertyFast(void* comp, const std::string& propertyName) {
        RotateTracksComponent* trackComp = static_cast<RotateTracksComponent*>(comp);
        if (!trackComp) return PropertyData();

        RotateTracksComponent& def = getDefaultComponent<RotateTracksComponent>();

        if (propertyName == "values") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, (void*)&trackComp->values};
        }

        // Hermite tangents (GLTF CUBICSPLINE), kept mirrored with values by key-edit commands
        if (propertyName == "inTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, (void*)&trackComp->inTangents};
        }
        if (propertyName == "outTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, (void*)&trackComp->outTangents};
        }

        if (propertyName.compare(0, 7, "values[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= trackComp->values.size()) {
                return PropertyData();
            }
            static Quaternion defValue = Quaternion::IDENTITY;
            return {PropertyType::Quat, UpdateFlags_None, (void*)&defValue, (void*)&trackComp->values[index]};
        }

        return PropertyData();
    }

    PropertyData resolveScaleTracksPropertyFast(void* comp, const std::string& propertyName) {
        ScaleTracksComponent* trackComp = static_cast<ScaleTracksComponent*>(comp);
        if (!trackComp) return PropertyData();

        ScaleTracksComponent& def = getDefaultComponent<ScaleTracksComponent>();

        if (propertyName == "values") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, (void*)&trackComp->values};
        }

        // Hermite tangents (GLTF CUBICSPLINE), kept mirrored with values by key-edit commands
        if (propertyName == "inTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, (void*)&trackComp->inTangents};
        }
        if (propertyName == "outTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, (void*)&trackComp->outTangents};
        }

        if (propertyName.compare(0, 7, "values[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= trackComp->values.size()) {
                return PropertyData();
            }
            static Vector3 defValue = Vector3::ZERO;
            return {PropertyType::Vector3, UpdateFlags_None, (void*)&defValue, (void*)&trackComp->values[index]};
        }

        return PropertyData();
    }

    PropertyData resolveMorphTracksPropertyFast(void* comp, const std::string& propertyName) {
        MorphTracksComponent* trackComp = static_cast<MorphTracksComponent*>(comp);
        if (!trackComp) return PropertyData();

        MorphTracksComponent& def = getDefaultComponent<MorphTracksComponent>();

        if (propertyName == "values") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, (void*)&trackComp->values};
        }

        // Hermite tangents (GLTF CUBICSPLINE), kept mirrored with values by key-edit commands
        if (propertyName == "inTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, (void*)&trackComp->inTangents};
        }
        if (propertyName == "outTangents") {
            return {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, (void*)&trackComp->outTangents};
        }

        if (propertyName.compare(0, 7, "values[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            if (pos + 1 != propertyName.size() || index >= trackComp->values.size()) {
                return PropertyData();
            }
            static std::vector<float> defValue;
            return {PropertyType::Custom, UpdateFlags_None, (void*)&defValue, (void*)&trackComp->values[index]};
        }

        return PropertyData();
    }

    // ── Enumerate functions (build full property map) ──

    void enumerateActionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kActionProperties);
    }

    void enumerateTimedActionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kTimedActionProperties);
    }

    void enumeratePositionActionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kPositionActionProperties);
    }

    void enumerateRotationActionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kRotationActionProperties);
    }

    void enumerateScaleActionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kScaleActionProperties);
    }

    void enumerateColorActionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kColorActionProperties);
    }

    void enumerateAlphaActionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kAlphaActionProperties);
    }

    void enumerateModelProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        ModelComponent* comp = static_cast<ModelComponent*>(compRef);
        ModelComponent& def = getDefaultComponent<ModelComponent>();

        ps["filename"] = {PropertyType::String, UpdateFlags_Model, (void*)&def.filename, compRef ? (void*)&comp->filename : nullptr};
        ps["mergeStaticMeshes"] = {PropertyType::Bool, UpdateFlags_Model, (void*)&def.mergeStaticMeshes, compRef ? (void*)&comp->mergeStaticMeshes : nullptr};
        ps["skeleton"] = {PropertyType::Entity, UpdateFlags_Mesh_Reload, (void*)&def.skeleton, compRef ? (void*)&comp->skeleton : nullptr};
        ps["animations"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.animations, compRef ? (void*)&comp->animations : nullptr};

        for (size_t i = 0; i < (compRef ? comp->animations.size() : 0); i++) {
            std::string idx = std::to_string(i);
            static Entity defEntity = NULL_ENTITY;
            ps["animations[" + idx + "]"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&comp->animations[i]};
        }

        if (compRef) {
            static Entity defEntity = NULL_ENTITY;
            for (auto& [boneId, boneEntity] : comp->bonesIdMapping) {
                ps["bonesIdMapping[" + std::to_string(boneId) + "]"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&boneEntity};
            }
            for (auto& [boneName, boneEntity] : comp->bonesNameMapping) {
                ps["bonesNameMapping[" + boneName + "]"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&boneEntity};
            }
            // The per-node child mesh entities are entity references too: they must be remapped
            // when the model is duplicated so the copy points at its own generated children
            // rather than sharing (and reloading into) the source model's meshes.
            for (auto& [nodeIdx, nodeEntity] : comp->meshNodesMapping) {
                ps["meshNodesMapping[" + std::to_string(nodeIdx) + "]"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&nodeEntity};
            }
            for (auto& [nodeIdx, nodeEntity] : comp->nodesIdMapping) {
                ps["nodesIdMapping[" + std::to_string(nodeIdx) + "]"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&nodeEntity};
            }
            for (auto& [nodeIdx, nodeEntity] : comp->emptyNodesMapping) {
                ps["emptyNodesMapping[" + std::to_string(nodeIdx) + "]"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&nodeEntity};
            }
            // by position, names can hold any character
            size_t trackIndex = 0;
            for (auto& [source, track] : comp->animationTracksMapping) {
                ps["animationTracksMapping[" + std::to_string(trackIndex++) + "]"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&track.entity};
            }
        }
    }

    void enumerateBundleProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kBundleProperties);
    }

    void enumerateBoneProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kBoneProperties);
    }

    void enumerateSkinProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kSkinProperties);
    }

    void enumerateKeyframeTracksProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        KeyframeTracksComponent* comp = static_cast<KeyframeTracksComponent*>(compRef);
        KeyframeTracksComponent& def = getDefaultComponent<KeyframeTracksComponent>();

        enumerateFromDescriptors(compRef, ps, kKeyframeTracksProperties);

        ps["times"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.times, compRef ? (void*)&comp->times : nullptr};

        static float defValue = 0.0f;
        for (size_t i = 0; i < (compRef ? comp->times.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["times[" + idx + "]"] = {PropertyType::Float, UpdateFlags_None, (void*)&defValue, compRef ? (void*)&comp->times[i] : nullptr};
        }

        ps["easings"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.easings, compRef ? (void*)&comp->easings : nullptr};

        static EaseType defEase = EaseType::LINEAR;
        for (size_t i = 0; i < (compRef ? comp->easings.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["easings[" + idx + "]"] = {PropertyType::Enum, UpdateFlags_None, (void*)&defEase, compRef ? (void*)&comp->easings[i] : nullptr};
        }
    }

    void enumerateTranslateTracksProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        TranslateTracksComponent* comp = static_cast<TranslateTracksComponent*>(compRef);
        TranslateTracksComponent& def = getDefaultComponent<TranslateTracksComponent>();

        ps["values"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, compRef ? (void*)&comp->values : nullptr};
        ps["inTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, compRef ? (void*)&comp->inTangents : nullptr};
        ps["outTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, compRef ? (void*)&comp->outTangents : nullptr};

        static Vector3 defValue = Vector3::ZERO;
        for (size_t i = 0; i < (compRef ? comp->values.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["values[" + idx + "]"] = {PropertyType::Vector3, UpdateFlags_None, (void*)&defValue, compRef ? (void*)&comp->values[i] : nullptr};
        }
    }

    void enumerateRotateTracksProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        RotateTracksComponent* comp = static_cast<RotateTracksComponent*>(compRef);
        RotateTracksComponent& def = getDefaultComponent<RotateTracksComponent>();

        ps["values"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, compRef ? (void*)&comp->values : nullptr};
        ps["inTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, compRef ? (void*)&comp->inTangents : nullptr};
        ps["outTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, compRef ? (void*)&comp->outTangents : nullptr};

        static Quaternion defValue = Quaternion::IDENTITY;
        for (size_t i = 0; i < (compRef ? comp->values.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["values[" + idx + "]"] = {PropertyType::Quat, UpdateFlags_None, (void*)&defValue, compRef ? (void*)&comp->values[i] : nullptr};
        }
    }

    void enumerateScaleTracksProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        ScaleTracksComponent* comp = static_cast<ScaleTracksComponent*>(compRef);
        ScaleTracksComponent& def = getDefaultComponent<ScaleTracksComponent>();

        ps["values"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, compRef ? (void*)&comp->values : nullptr};
        ps["inTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, compRef ? (void*)&comp->inTangents : nullptr};
        ps["outTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, compRef ? (void*)&comp->outTangents : nullptr};

        static Vector3 defValue = Vector3::ZERO;
        for (size_t i = 0; i < (compRef ? comp->values.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["values[" + idx + "]"] = {PropertyType::Vector3, UpdateFlags_None, (void*)&defValue, compRef ? (void*)&comp->values[i] : nullptr};
        }
    }

    void enumerateMorphTracksProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        MorphTracksComponent* comp = static_cast<MorphTracksComponent*>(compRef);
        MorphTracksComponent& def = getDefaultComponent<MorphTracksComponent>();

        ps["values"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.values, compRef ? (void*)&comp->values : nullptr};
        ps["inTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.inTangents, compRef ? (void*)&comp->inTangents : nullptr};
        ps["outTangents"] = {PropertyType::Custom, UpdateFlags_None, (void*)&def.outTangents, compRef ? (void*)&comp->outTangents : nullptr};

        static std::vector<float> defValue;
        for (size_t i = 0; i < (compRef ? comp->values.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["values[" + idx + "]"] = {PropertyType::Custom, UpdateFlags_None, (void*)&defValue, compRef ? (void*)&comp->values[i] : nullptr};
        }
    }

    void enumerateSpriteAnimationProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(compRef, ps, kSpriteAnimationProperties);

        // the frame lists, as far as their sizes go
        if (SpriteAnimationComponent* comp = static_cast<SpriteAnimationComponent*>(compRef)) {
            reachSlots(comp->frames, comp->framesSize);
            for (unsigned int i = 0; i < comp->framesSize; i++) {
                std::string name = "frames[" + std::to_string(i) + "]";
                ps[name] = resolveSpriteAnimationPropertyFast(compRef, name);
            }
            reachSlots(comp->framesTime, comp->framesTimeSize);
            for (unsigned int i = 0; i < comp->framesTimeSize; i++) {
                std::string name = "framesTime[" + std::to_string(i) + "]";
                ps[name] = resolveSpriteAnimationPropertyFast(compRef, name);
            }
        }
    }

    void enumerateAnimationProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        AnimationComponent* comp = static_cast<AnimationComponent*>(compRef);

        enumerateFromDescriptors(compRef, ps, kAnimationProperties);

        if (compRef) {
            static Entity defEntity = NULL_ENTITY;
            static float defTime = 0;
            static uint32_t defTrack = 0;
            for (size_t i = 0; i < comp->actions.size(); i++) {
                std::string frame = "actions[" + std::to_string(i) + "]";
                ps[frame + ".action"] = {PropertyType::Entity, UpdateFlags_None, (void*)&defEntity, (void*)&comp->actions[i].action};
                ps[frame + ".startTime"] = {PropertyType::Float, UpdateFlags_None, (void*)&defTime, (void*)&comp->actions[i].startTime};
                ps[frame + ".duration"] = {PropertyType::Float, UpdateFlags_None, (void*)&defTime, (void*)&comp->actions[i].duration};
                ps[frame + ".track"] = {PropertyType::UInt, UpdateFlags_None, (void*)&defTrack, (void*)&comp->actions[i].track};
            }
        }
    }

    void enumerateTransformProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kTransformProperties);
    }

    void enumerateUIProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kUIProperties);
        enumerateShaderTextures(comp ? &static_cast<UIComponent*>(comp)->shaderTextures : nullptr, ps);
    }

    void enumerateUILayoutProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kUILayoutProperties);
    }

    void enumerateImageProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kImageProperties);
    }

    void enumerateButtonProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kButtonProperties);
    }

    void enumerateScrollbarProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kScrollbarProperties);
    }

    void enumerateScrollViewProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kScrollViewProperties);
    }

    void enumerateProgressbarProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kProgressbarProperties);
    }

    void enumerateTextEditProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kTextEditProperties);
    }

    void enumeratePanelProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kPanelProperties);
    }

    void enumerateSpriteProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        SpriteComponent* comp = static_cast<SpriteComponent*>(compRef);
        SpriteComponent& def = getDefaultComponent<SpriteComponent>();

        enumerateFromDescriptors(compRef, ps, kSpriteTopProperties);

        ps["numFramesRect"] = {PropertyType::UInt, UpdateFlags_None, (void*)&def.numFramesRect, compRef ? (void*)&comp->numFramesRect : nullptr};

        if (compRef) reachSlots(comp->framesRect, comp->numFramesRect);
        for (unsigned int i = 0; i < (compRef ? comp->numFramesRect : 0); i++) {
            std::string idx = std::to_string(i);

            SpriteFrameData& frame = comp->framesRect[i];
            SpriteFrameData& defFrame = def.framesRect[0];

            ps["framesRect[" + idx + "].name"] = {PropertyType::String, UpdateFlags_None, (void*)&defFrame.name, (void*)&frame.name};
            ps["framesRect[" + idx + "].rect"] = {PropertyType::Vector4, UpdateFlags_None, (void*)&defFrame.rect, (void*)&frame.rect};
            ps["framesRect[" + idx + "].region"] = {PropertyType::Vector4, UpdateFlags_None, (void*)&defFrame.region, (void*)&frame.region};
        }
    }

    void enumerateTilemapProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        TilemapComponent* comp = static_cast<TilemapComponent*>(compRef);
        TilemapComponent& def = getDefaultComponent<TilemapComponent>();

        enumerateFromDescriptors(compRef, ps, kTilemapTopProperties);

        ps["numTilesRect"] = {PropertyType::UInt, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&def.numTilesRect, compRef ? (void*)&comp->numTilesRect : nullptr};
        ps["numTiles"] = {PropertyType::UInt, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&def.numTiles, compRef ? (void*)&comp->numTiles : nullptr};
        ps["numFrames"] = {PropertyType::UInt, UpdateFlags_Tilemap, (void*)&def.numFrames, compRef ? (void*)&comp->numFrames : nullptr};

        if (compRef) reachSlots(comp->tilesRect, comp->numTilesRect);
        for (unsigned int i = 0; i < (compRef ? comp->numTilesRect : 0); i++) {
            std::string idx = std::to_string(i);

            TileRectData& tileRect = comp->tilesRect[i];
            TileRectData& defTileRect = def.tilesRect[0];

            ps["tilesRect[" + idx + "].name"] = {PropertyType::String, UpdateFlags_Tilemap, (void*)&defTileRect.name, (void*)&tileRect.name};
            ps["tilesRect[" + idx + "].submeshId"] = {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defTileRect.submeshId, (void*)&tileRect.submeshId};
            ps["tilesRect[" + idx + "].rect"] = {PropertyType::Vector4, UpdateFlags_Tilemap, (void*)&defTileRect.rect, (void*)&tileRect.rect};
            ps["tilesRect[" + idx + "].collision"] = {PropertyType::Bool, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTileRect.collision, (void*)&tileRect.collision};
        }

        if (compRef) reachSlots(comp->tiles, comp->numTiles);
        for (unsigned int i = 0; i < (compRef ? comp->numTiles : 0); i++) {
            std::string idx = std::to_string(i);

            TileData& tile = comp->tiles[i];
            TileData& defTile = def.tiles[0];

            ps["tiles[" + idx + "].name"] = {PropertyType::String, UpdateFlags_Tilemap, (void*)&defTile.name, (void*)&tile.name};
            ps["tiles[" + idx + "].rectId"] = {PropertyType::Int, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.rectId, (void*)&tile.rectId};
            ps["tiles[" + idx + "].position"] = {PropertyType::Vector2, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.position, (void*)&tile.position};
            ps["tiles[" + idx + "].width"] = {PropertyType::Float, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.width, (void*)&tile.width};
            ps["tiles[" + idx + "].height"] = {PropertyType::Float, UpdateFlags_Tilemap | UpdateFlags_Body2D_Shapes, (void*)&defTile.height, (void*)&tile.height};
            ps["tiles[" + idx + "].flipH"] = {PropertyType::Bool, UpdateFlags_Tilemap, (void*)&defTile.flipH, (void*)&tile.flipH};
            ps["tiles[" + idx + "].flipV"] = {PropertyType::Bool, UpdateFlags_Tilemap, (void*)&defTile.flipV, (void*)&tile.flipV};
            ps["tiles[" + idx + "].flipD"] = {PropertyType::Bool, UpdateFlags_Tilemap, (void*)&defTile.flipD, (void*)&tile.flipD};
        }

        if (compRef) reachSlots(comp->frames, comp->numFrames);
        for (unsigned int i = 0; i < (compRef ? comp->numFrames : 0); i++) {
            std::string idx = std::to_string(i);

            TileFrameData& frame = comp->frames[i];
            TileFrameData& defFrame = def.frames[0];

            ps["frames[" + idx + "].rectId"] = {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defFrame.rectId, (void*)&frame.rectId};
            ps["frames[" + idx + "].frameId"] = {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defFrame.frameId, (void*)&frame.frameId};
            ps["frames[" + idx + "].time"] = {PropertyType::Int, UpdateFlags_Tilemap, (void*)&defFrame.time, (void*)&frame.time};
        }
    }

    void enumerateTerrainProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        TerrainComponent* comp = static_cast<TerrainComponent*>(compRef);
        TerrainComponent& def = getDefaultComponent<TerrainComponent>();

        enumerateFromDescriptors(compRef, ps, kTerrainProperties);

        ps["ranges"] = {PropertyType::Custom, UpdateFlags_Terrain, (void*)&def.ranges, compRef ? (void*)&comp->ranges : nullptr};

        static float defValue = 0.0f;
        for (size_t i = 0; i < (compRef ? comp->ranges.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["ranges[" + idx + "]"] = {PropertyType::Float, UpdateFlags_Terrain, (void*)&defValue, compRef ? (void*)&comp->ranges[i] : nullptr};
        }

        ps["blendMaps"] = {PropertyType::Custom, UpdateFlags_Terrain_Texture, (void*)&def.blendMaps, compRef ? (void*)&comp->blendMaps : nullptr};
        ps["surfaceLayers"] = {PropertyType::Custom, UpdateFlags_Terrain_Texture, (void*)&def.surfaceLayers, compRef ? (void*)&comp->surfaceLayers : nullptr};

        static Texture defTexture;
        for (size_t i = 0; i < (compRef ? comp->blendMaps.size() : 1); i++) {
            std::string idx = compRef ? std::to_string(i) : "";
            ps["blendMaps[" + idx + "]"] = {PropertyType::Texture, UpdateFlags_Terrain_Texture, (void*)&defTexture, compRef ? (void*)&comp->blendMaps[i] : nullptr};
        }

        static TerrainSurfaceLayer defSurfaceLayer;
        for (size_t i = 0; i < (compRef ? comp->surfaceLayers.size() : 1); i++) {
            std::string prefix = "surfaceLayers[" + (compRef ? std::to_string(i) : "") + "]";
            TerrainSurfaceLayer* layer = compRef ? &comp->surfaceLayers[i] : nullptr;
            auto field = [&](const char* name, PropertyType type, void* defRef, void* ref) {
                ps[prefix + name] = {type, UpdateFlags_Terrain_Texture, defRef, layer ? ref : nullptr};
            };
            field(".pbr", PropertyType::Bool, (void*)&defSurfaceLayer.pbr, layer ? (void*)&layer->pbr : nullptr);
            field(".colorTexture", PropertyType::Texture, (void*)&defSurfaceLayer.colorTexture, layer ? (void*)&layer->colorTexture : nullptr);
            field(".normalTexture", PropertyType::Texture, (void*)&defSurfaceLayer.normalTexture, layer ? (void*)&layer->normalTexture : nullptr);
            field(".roughnessTexture", PropertyType::Texture, (void*)&defSurfaceLayer.roughnessTexture, layer ? (void*)&layer->roughnessTexture : nullptr);
            field(".metallicTexture", PropertyType::Texture, (void*)&defSurfaceLayer.metallicTexture, layer ? (void*)&layer->metallicTexture : nullptr);
            field(".occlusionTexture", PropertyType::Texture, (void*)&defSurfaceLayer.occlusionTexture, layer ? (void*)&layer->occlusionTexture : nullptr);
            field(".heightTexture", PropertyType::Texture, (void*)&defSurfaceLayer.heightTexture, layer ? (void*)&layer->heightTexture : nullptr);
            field(".colorFactor", PropertyType::Vector4, (void*)&defSurfaceLayer.colorFactor, layer ? (void*)&layer->colorFactor : nullptr);
            field(".normalStrength", PropertyType::Float, (void*)&defSurfaceLayer.normalStrength, layer ? (void*)&layer->normalStrength : nullptr);
            field(".roughnessFactor", PropertyType::Float, (void*)&defSurfaceLayer.roughnessFactor, layer ? (void*)&layer->roughnessFactor : nullptr);
            field(".metallicFactor", PropertyType::Float, (void*)&defSurfaceLayer.metallicFactor, layer ? (void*)&layer->metallicFactor : nullptr);
            field(".occlusionStrength", PropertyType::Float, (void*)&defSurfaceLayer.occlusionStrength, layer ? (void*)&layer->occlusionStrength : nullptr);
            field(".uvScale", PropertyType::Vector2, (void*)&defSurfaceLayer.uvScale, layer ? (void*)&layer->uvScale : nullptr);
            field(".uvOffset", PropertyType::Vector2, (void*)&defSurfaceLayer.uvOffset, layer ? (void*)&layer->uvOffset : nullptr);
        }

        ps["foliageLayers"] = {PropertyType::Custom, UpdateFlags_Terrain_Foliage, (void*)&def.foliageLayers, compRef ? (void*)&comp->foliageLayers : nullptr};

        static TerrainFoliageLayer defLayer;
        for (size_t i = 0; i < (compRef ? comp->foliageLayers.size() : 1); i++) {
            std::string prefix = "foliageLayers[" + (compRef ? std::to_string(i) : "") + "]";
            TerrainFoliageLayer* layer = compRef ? &comp->foliageLayers[i] : nullptr;
            auto field = [&](const char* name, PropertyType type, void* defRef, void* ref) {
                ps[prefix + name] = {type, UpdateFlags_Terrain_Foliage, defRef, layer ? ref : nullptr};
            };
            field(".meshPath", PropertyType::String, (void*)&defLayer.meshPath, layer ? (void*)&layer->meshPath : nullptr);
            field(".densityMap", PropertyType::Texture, (void*)&defLayer.densityMap, layer ? (void*)&layer->densityMap : nullptr);
            field(".density", PropertyType::Float, (void*)&defLayer.density, layer ? (void*)&layer->density : nullptr);
            field(".minScale", PropertyType::Float, (void*)&defLayer.minScale, layer ? (void*)&layer->minScale : nullptr);
            field(".maxScale", PropertyType::Float, (void*)&defLayer.maxScale, layer ? (void*)&layer->maxScale : nullptr);
            field(".rotationJitter", PropertyType::Float, (void*)&defLayer.rotationJitter, layer ? (void*)&layer->rotationJitter : nullptr);
            field(".alignToNormal", PropertyType::Float, (void*)&defLayer.alignToNormal, layer ? (void*)&layer->alignToNormal : nullptr);
            field(".minSlope", PropertyType::Float, (void*)&defLayer.minSlope, layer ? (void*)&layer->minSlope : nullptr);
            field(".maxSlope", PropertyType::Float, (void*)&defLayer.maxSlope, layer ? (void*)&layer->maxSlope : nullptr);
            field(".minHeight", PropertyType::Float, (void*)&defLayer.minHeight, layer ? (void*)&layer->minHeight : nullptr);
            field(".maxHeight", PropertyType::Float, (void*)&defLayer.maxHeight, layer ? (void*)&layer->maxHeight : nullptr);
            field(".drawDistance", PropertyType::Float, (void*)&defLayer.drawDistance, layer ? (void*)&layer->drawDistance : nullptr);
            field(".minDrawDistance", PropertyType::Float, (void*)&defLayer.minDrawDistance, layer ? (void*)&layer->minDrawDistance : nullptr);
            field(".seed", PropertyType::UInt, (void*)&defLayer.seed, layer ? (void*)&layer->seed : nullptr);
            field(".castShadows", PropertyType::Bool, (void*)&defLayer.castShadows, layer ? (void*)&layer->castShadows : nullptr);
            field(".windSway", PropertyType::Float, (void*)&defLayer.windSway, layer ? (void*)&layer->windSway : nullptr);
            field(".collisionRadius", PropertyType::Float, (void*)&defLayer.collisionRadius, layer ? (void*)&layer->collisionRadius : nullptr);
            field(".collisionHeight", PropertyType::Float, (void*)&defLayer.collisionHeight, layer ? (void*)&layer->collisionHeight : nullptr);
            field(".lodBias", PropertyType::Float, (void*)&defLayer.lodBias, layer ? (void*)&layer->lodBias : nullptr);
            field(".shader", PropertyType::String, (void*)&defLayer.shader, layer ? (void*)&layer->shader : nullptr);
            field(".shaderUniforms", PropertyType::Custom, (void*)&defLayer.shaderUniforms, layer ? (void*)&layer->shaderUniforms : nullptr);
        }
    }

    void enumerateLightProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kLightProperties);
    }

    void enumerateFogProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kFogProperties);
    }

    void enumerateMirrorProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kMirrorProperties);
    }

    void enumerateNetworkProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kNetworkProperties);
    }

    void enumerateReflectionProbeProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kReflectionProbeProperties);
    }

    void enumerateLight2DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kLight2DProperties);
    }

    void enumerateOccluder2DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kOccluder2DProperties);
    }

    void enumerateCameraProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kCameraProperties);
    }

    void enumerateAudioProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kSoundProperties);
    }

    void enumerateWaterProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kWaterProperties);
        enumerateShaderTextures(comp ? &static_cast<WaterComponent*>(comp)->shaderTextures : nullptr, ps);
    }

    void enumerateWaterExclusionProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kWaterExclusionProperties);
    }

    void enumerateSkyProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kSkyProperties);
        enumerateShaderTextures(comp ? &static_cast<SkyComponent*>(comp)->shaderTextures : nullptr, ps);
    }

    void enumerateTextProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kTextProperties);
    }

    void enumerateJoint2DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kJoint2DProperties);
    }

    void enumerateCharacter3DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kCharacter3DProperties);
    }

    void enumerateCharacter2DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kCharacter2DProperties);
    }

    void enumerateSoftBody3DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kSoftBody3DProperties);
    }

    void enumerateBone2DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kBone2DProperties);
    }

    void enumerateIK2DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kIK2DProperties);
    }

    void enumerateSkin2DProperties(void* comp, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(comp, ps, kSkin2DProperties);
    }

    void enumerateRagdoll2DProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(compRef, ps, kRagdoll2DProperties);

        Ragdoll2DComponent* comp = static_cast<Ragdoll2DComponent*>(compRef);
        static Ragdoll2DPart def;
        const char* fields[] = {"bone", "shape", "position", "rotation", "radius", "halfLength", "size", "lowerAngle", "upperAngle", "kinematic"};
        for (size_t p = 0; p < (comp ? comp->parts.size() : 1); p++) {
            const std::string prefix = "parts[" + (comp ? std::to_string(p) : std::string()) + "]";
            Ragdoll2DPart& part = comp ? comp->parts[p] : def;
            for (const char* field : fields) {
                PropertyData data = resolveRagdoll2DPartProperty(part, field);
                if (!comp) {
                    data.ref = nullptr;
                }
                ps[prefix + "." + field] = data;
            }
        }
    }

    void enumerateIK3DProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(compRef, ps, kIK3DProperties);

        IK3DComponent* comp = static_cast<IK3DComponent*>(compRef);
        static IK3DChain def;
        const char* fields[] = {"bone", "type", "target", "pole", "chainLength", "weight", "matchRotation", "axis", "iterations"};
        for (size_t c = 0; c < (comp ? comp->chains.size() : 1); c++) {
            const std::string prefix = "chains[" + (comp ? std::to_string(c) : std::string()) + "]";
            IK3DChain& chain = comp ? comp->chains[c] : def;
            for (const char* field : fields) {
                PropertyData data = resolveIK3DChainProperty(chain, field);
                if (!comp) {
                    data.ref = nullptr;
                }
                ps[prefix + "." + field] = data;
            }
        }
    }

    void enumerateRagdoll3DProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(compRef, ps, kRagdoll3DProperties);

        Ragdoll3DComponent* comp = static_cast<Ragdoll3DComponent*>(compRef);
        static Ragdoll3DPart def;
        const char* fields[] = {"bone", "shape", "position", "rotation", "radius", "halfHeight", "size", "twistAxis", "planeAxis",
            "normalHalfConeAngle", "planeHalfConeAngle", "twistMinAngle", "twistMaxAngle", "kinematic"};
        for (size_t p = 0; p < (comp ? comp->parts.size() : 1); p++) {
            const std::string prefix = "parts[" + (comp ? std::to_string(p) : std::string()) + "]";
            Ragdoll3DPart& part = comp ? comp->parts[p] : def;
            for (const char* field : fields) {
                PropertyData data = resolveRagdoll3DPartProperty(part, field);
                if (!comp) {
                    data.ref = nullptr;
                }
                ps[prefix + "." + field] = data;
            }
        }
    }

    void enumerateVehicle3DProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        enumerateFromDescriptors(compRef, ps, kVehicle3DProperties);

        Vehicle3DComponent* comp = static_cast<Vehicle3DComponent*>(compRef);
        static Vehicle3DAxle def;
        const char* fields[] = {"leftWheel", "rightWheel", "wheelRadius", "wheelWidth", "steerAngle", "driven", "handbrake",
            "grip", "suspensionTravel", "suspensionFrequency", "suspensionDamping"};
        for (size_t a = 0; a < (comp ? comp->axles.size() : 1); a++) {
            const std::string prefix = "axles[" + (comp ? std::to_string(a) : std::string()) + "]";
            Vehicle3DAxle& axle = comp ? comp->axles[a] : def;
            for (const char* field : fields) {
                PropertyData data = resolveVehicle3DAxleProperty(axle, field);
                if (!comp) {
                    data.ref = nullptr;
                }
                ps[prefix + "." + field] = data;
            }
        }
    }

    void enumerateJoint3DProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        Joint3DComponent* comp = static_cast<Joint3DComponent*>(compRef);
        Joint3DComponent& def = getDefaultComponent<Joint3DComponent>();

        enumerateFromDescriptors(compRef, ps, kJoint3DProperties);

        ps["pathPoints"] = {PropertyType::Custom, UpdateFlags_Joint3D, (void*)&def.pathPoints, compRef ? (void*)&comp->pathPoints : nullptr};

        for (size_t p = 0; p < (compRef ? comp->pathPoints.size() : 1); p++) {
            std::string idx = compRef ? std::to_string(p) : "";
            ps["pathPoints[" + idx + "]"] = {PropertyType::Vector3, UpdateFlags_Joint3D, (void*)&def.pathPosition, compRef ? (void*)&comp->pathPoints[p] : nullptr};
        }
    }

    void enumerateBody2DProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        Body2DComponent* comp = static_cast<Body2DComponent*>(compRef);
        Body2DComponent& def = getDefaultComponent<Body2DComponent>();

        ps["type"] = {PropertyType::Enum, UpdateFlags_Body2D, (void*)&def.type, compRef ? (void*)&comp->type : nullptr};
        ps["linearDamping"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&def.linearDamping, compRef ? (void*)&comp->linearDamping : nullptr};
        ps["angularDamping"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&def.angularDamping, compRef ? (void*)&comp->angularDamping : nullptr};
        ps["gravityScale"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&def.gravityScale, compRef ? (void*)&comp->gravityScale : nullptr};
        ps["fixedRotation"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&def.fixedRotation, compRef ? (void*)&comp->fixedRotation : nullptr};
        ps["bullet"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&def.bullet, compRef ? (void*)&comp->bullet : nullptr};
        ps["affectedByWind"] = {PropertyType::Bool, UpdateFlags_None, (void*)&def.affectedByWind, compRef ? (void*)&comp->affectedByWind : nullptr};
        ps["windDrag"] = {PropertyType::Float, UpdateFlags_None, (void*)&def.windDrag, compRef ? (void*)&comp->windDrag : nullptr};
        ps["windLift"] = {PropertyType::Float, UpdateFlags_None, (void*)&def.windLift, compRef ? (void*)&comp->windLift : nullptr};
        ps["windWake"] = {PropertyType::Bool, UpdateFlags_None, (void*)&def.windWake, compRef ? (void*)&comp->windWake : nullptr};
        ps["numShapes"] = {PropertyType::UInt, UpdateFlags_Body2D, (void*)&def.numShapes, compRef ? (void*)&comp->numShapes : nullptr};

        if (compRef) reachSlots(comp->shapes, comp->numShapes);
        for (int s = 0; s < (compRef ? (int)comp->numShapes : 1); s++) {
            std::string idx = compRef ? std::to_string(s) : "";

            Shape2D& shape = compRef ? comp->shapes[s] : def.shapes[0];
            Shape2D& defShape = def.shapes[0];

            ps["shapes[" + idx + "]"] = {PropertyType::Custom, UpdateFlags_Body2D, (void*)&defShape, compRef ? (void*)&shape : nullptr};
            ps["shapes[" + idx + "].type"] = {PropertyType::Enum, UpdateFlags_Body2D, (void*)&defShape.type, compRef ? (void*)&shape.type : nullptr};
            ps["shapes[" + idx + "].source"] = {PropertyType::Enum, UpdateFlags_Body2D, (void*)&defShape.source, compRef ? (void*)&shape.source : nullptr};
            ps["shapes[" + idx + "].pointA"] = {PropertyType::Vector2, UpdateFlags_Body2D, (void*)&defShape.pointA, compRef ? (void*)&shape.pointA : nullptr};
            ps["shapes[" + idx + "].pointB"] = {PropertyType::Vector2, UpdateFlags_Body2D, (void*)&defShape.pointB, compRef ? (void*)&shape.pointB : nullptr};
            ps["shapes[" + idx + "].radius"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&defShape.radius, compRef ? (void*)&shape.radius : nullptr};
            ps["shapes[" + idx + "].loop"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defShape.loop, compRef ? (void*)&shape.loop : nullptr};
            ps["shapes[" + idx + "].density"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&defShape.density, compRef ? (void*)&shape.density : nullptr};
            ps["shapes[" + idx + "].friction"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&defShape.friction, compRef ? (void*)&shape.friction : nullptr};
            ps["shapes[" + idx + "].restitution"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&defShape.restitution, compRef ? (void*)&shape.restitution : nullptr};
            ps["shapes[" + idx + "].rollingResistance"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&defShape.rollingResistance, compRef ? (void*)&shape.rollingResistance : nullptr};
            ps["shapes[" + idx + "].tangentSpeed"] = {PropertyType::Float, UpdateFlags_Body2D, (void*)&defShape.tangentSpeed, compRef ? (void*)&shape.tangentSpeed : nullptr};
            ps["shapes[" + idx + "].sensor"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defShape.sensor, compRef ? (void*)&shape.sensor : nullptr};
            ps["shapes[" + idx + "].enableHitEvents"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defShape.enableHitEvents, compRef ? (void*)&shape.enableHitEvents : nullptr};
            ps["shapes[" + idx + "].contactEvents"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defShape.contactEvents, compRef ? (void*)&shape.contactEvents : nullptr};
            ps["shapes[" + idx + "].preSolveEvents"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defShape.preSolveEvents, compRef ? (void*)&shape.preSolveEvents : nullptr};
            ps["shapes[" + idx + "].sensorEvents"] = {PropertyType::Bool, UpdateFlags_Body2D, (void*)&defShape.sensorEvents, compRef ? (void*)&shape.sensorEvents : nullptr};
            ps["shapes[" + idx + "].categoryBits"] = {PropertyType::UInt16, UpdateFlags_Body2D, (void*)&defShape.categoryBits, compRef ? (void*)&shape.categoryBits : nullptr};
            ps["shapes[" + idx + "].maskBits"] = {PropertyType::UInt16, UpdateFlags_Body2D, (void*)&defShape.maskBits, compRef ? (void*)&shape.maskBits : nullptr};

            for (int v = 0; v < (compRef ? (int)shape.numVertices : 1); v++) {
                std::string vidx = compRef ? std::to_string(v) : "";
                ps["shapes[" + idx + "].vertices[" + vidx + "]"] = {PropertyType::Vector2, UpdateFlags_Body2D, (void*)&defShape.vertices[0], compRef ? (void*)&shape.vertices[v] : nullptr};
            }
        }
    }

    void enumerateBody3DProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        Body3DComponent* comp = static_cast<Body3DComponent*>(compRef);
        Body3DComponent& def = getDefaultComponent<Body3DComponent>();

        ps["type"] = {PropertyType::Enum, UpdateFlags_Body3D, (void*)&def.type, compRef ? (void*)&comp->type : nullptr};
        ps["motionQuality"] = {PropertyType::Enum, UpdateFlags_Body3D, (void*)&def.motionQuality, compRef ? (void*)&comp->motionQuality : nullptr};
        ps["sensor"] = {PropertyType::Bool, UpdateFlags_Body3D, (void*)&def.sensor, compRef ? (void*)&comp->sensor : nullptr};
        ps["gravityFactor"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.gravityFactor, compRef ? (void*)&comp->gravityFactor : nullptr};
        ps["friction"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.friction, compRef ? (void*)&comp->friction : nullptr};
        ps["restitution"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.restitution, compRef ? (void*)&comp->restitution : nullptr};
        ps["linearDamping"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.linearDamping, compRef ? (void*)&comp->linearDamping : nullptr};
        ps["angularDamping"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.angularDamping, compRef ? (void*)&comp->angularDamping : nullptr};
        ps["maxLinearVelocity"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.maxLinearVelocity, compRef ? (void*)&comp->maxLinearVelocity : nullptr};
        ps["maxAngularVelocity"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.maxAngularVelocity, compRef ? (void*)&comp->maxAngularVelocity : nullptr};
        ps["buoyancy"] = {PropertyType::Float, UpdateFlags_None, (void*)&def.buoyancy, compRef ? (void*)&comp->buoyancy : nullptr};
        ps["waterDrag"] = {PropertyType::Float, UpdateFlags_None, (void*)&def.waterDrag, compRef ? (void*)&comp->waterDrag : nullptr};
        ps["waterAngularDrag"] = {PropertyType::Float, UpdateFlags_None, (void*)&def.waterAngularDrag, compRef ? (void*)&comp->waterAngularDrag : nullptr};
        ps["allowedDOFs"] = {PropertyType::Custom, UpdateFlags_Body3D, (void*)&def.allowedDOFs, compRef ? (void*)&comp->allowedDOFs : nullptr};
        ps["categoryBits"] = {PropertyType::UInt16, UpdateFlags_None, (void*)&def.categoryBits, compRef ? (void*)&comp->categoryBits : nullptr};
        ps["maskBits"] = {PropertyType::UInt16, UpdateFlags_None, (void*)&def.maskBits, compRef ? (void*)&comp->maskBits : nullptr};
        ps["numShapes"] = {PropertyType::UInt, UpdateFlags_Body3D, (void*)&def.numShapes, compRef ? (void*)&comp->numShapes : nullptr};
        ps["overrideMassProperties"] = {PropertyType::Bool, UpdateFlags_Body3D, (void*)&def.overrideMassProperties, compRef ? (void*)&comp->overrideMassProperties : nullptr};
        ps["solidBoxSize"] = {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&def.solidBoxSize, compRef ? (void*)&comp->solidBoxSize : nullptr};
        ps["solidBoxDensity"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&def.solidBoxDensity, compRef ? (void*)&comp->solidBoxDensity : nullptr};
        ps["overrideCenterOfMass"] = {PropertyType::Bool, UpdateFlags_Body3D, (void*)&def.overrideCenterOfMass, compRef ? (void*)&comp->overrideCenterOfMass : nullptr};
        ps["centerOfMass"] = {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&def.centerOfMass, compRef ? (void*)&comp->centerOfMass : nullptr};

        if (compRef) reachSlots(comp->shapes, comp->numShapes);
        for (int s = 0; s < (compRef ? (int)comp->numShapes : 1); s++) {
            std::string idx = compRef ? std::to_string(s) : "";

            Shape3D& shape = compRef ? comp->shapes[s] : def.shapes[0];
            Shape3D& defShape = def.shapes[0];

            ps["shapes[" + idx + "]"] = {PropertyType::Custom, UpdateFlags_Body3D, (void*)&defShape, compRef ? (void*)&shape : nullptr};
            ps["shapes[" + idx + "].type"] = {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defShape.type, compRef ? (void*)&shape.type : nullptr};
            ps["shapes[" + idx + "].position"] = {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&defShape.position, compRef ? (void*)&shape.position : nullptr};
            ps["shapes[" + idx + "].rotation"] = {PropertyType::Quat, UpdateFlags_Body3D, (void*)&defShape.rotation, compRef ? (void*)&shape.rotation : nullptr};
            ps["shapes[" + idx + "].width"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.width, compRef ? (void*)&shape.width : nullptr};
            ps["shapes[" + idx + "].height"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.height, compRef ? (void*)&shape.height : nullptr};
            ps["shapes[" + idx + "].depth"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.depth, compRef ? (void*)&shape.depth : nullptr};
            ps["shapes[" + idx + "].radius"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.radius, compRef ? (void*)&shape.radius : nullptr};
            ps["shapes[" + idx + "].halfHeight"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.halfHeight, compRef ? (void*)&shape.halfHeight : nullptr};
            ps["shapes[" + idx + "].topRadius"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.topRadius, compRef ? (void*)&shape.topRadius : nullptr};
            ps["shapes[" + idx + "].bottomRadius"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.bottomRadius, compRef ? (void*)&shape.bottomRadius : nullptr};
            ps["shapes[" + idx + "].density"] = {PropertyType::Float, UpdateFlags_Body3D, (void*)&defShape.density, compRef ? (void*)&shape.density : nullptr};
            ps["shapes[" + idx + "].source"] = {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defShape.source, compRef ? (void*)&shape.source : nullptr};
            ps["shapes[" + idx + "].sourceEntity"] = {PropertyType::Entity, UpdateFlags_Body3D, (void*)&defShape.sourceEntity, compRef ? (void*)&shape.sourceEntity : nullptr};
            ps["shapes[" + idx + "].samplesSize"] = {PropertyType::UInt, UpdateFlags_Body3D, (void*)&defShape.samplesSize, compRef ? (void*)&shape.samplesSize : nullptr};
            ps["shapes[" + idx + "].bitsPerSample"] = {PropertyType::UInt, UpdateFlags_Body3D, (void*)&defShape.bitsPerSample, compRef ? (void*)&shape.bitsPerSample : nullptr};
            ps["shapes[" + idx + "].buildQuality"] = {PropertyType::Enum, UpdateFlags_Body3D, (void*)&defShape.buildQuality, compRef ? (void*)&shape.buildQuality : nullptr};
            ps["shapes[" + idx + "].numVertices"] = {PropertyType::UInt16, UpdateFlags_Body3D, (void*)&defShape.numVertices, compRef ? (void*)&shape.numVertices : nullptr};
            ps["shapes[" + idx + "].numIndices"] = {PropertyType::UInt16, UpdateFlags_Body3D, (void*)&defShape.numIndices, compRef ? (void*)&shape.numIndices : nullptr};

            for (int v = 0; v < (compRef ? (int)shape.numVertices : 1); v++) {
                std::string vidx = compRef ? std::to_string(v) : "";
                ps["shapes[" + idx + "].vertices[" + vidx + "]"] = {PropertyType::Vector3, UpdateFlags_Body3D, (void*)&defShape.vertices[0], compRef ? (void*)&shape.vertices[v] : nullptr};
            }
        }
    }

    void enumerateMeshProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        MeshComponent* comp = static_cast<MeshComponent*>(compRef);
        MeshComponent& def = getDefaultComponent<MeshComponent>();

        enumerateFromDescriptors(compRef, ps, kMeshTopProperties);

        for (int s = 0; s < (compRef ? (int)comp->submeshes.size() : 1); s++) {
            std::string idx = compRef ? std::to_string(s) : "";

            Submesh& sub = compRef ? comp->submeshes[s] : def.submeshes[0];
            Submesh& defSub = def.submeshes[0];

            ps["submeshes[" + idx + "].material"] = {PropertyType::Material, UpdateFlags_Mesh_Texture | UpdateFlags_Shader_Uniforms, (void*)&defSub.material, compRef ? (void*)&sub.material : nullptr};
            ps["submeshes[" + idx + "].material.name"] = {PropertyType::String, UpdateFlags_None, (void*)&defSub.material.name, compRef ? (void*)&sub.material.name : nullptr};
            ps["submeshes[" + idx + "].material.shader"] = {PropertyType::String, UpdateFlags_Shader_Reload, (void*)&defSub.material.shader, compRef ? (void*)&sub.material.shader : nullptr};
            ps["submeshes[" + idx + "].material.shaderUniforms"] = {PropertyType::Custom, UpdateFlags_Shader_Uniforms, (void*)&defSub.material.shaderUniforms, compRef ? (void*)&sub.material.shaderUniforms : nullptr};
            static Texture defTexture;
            for (auto& texture : sub.material.shaderTextures) {
                ps["submeshes[" + idx + "].material.shaderTextures[" + texture.first + "]"] = {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defTexture, compRef ? (void*)&texture.second : nullptr};
            }
            ps["submeshes[" + idx + "].material.baseColorFactor"] = {PropertyType::Vector4, UpdateFlags_None, (void*)&defSub.material.baseColorFactor, compRef ? (void*)&sub.material.baseColorFactor : nullptr};
            ps["submeshes[" + idx + "].material.metallicFactor"] = {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.metallicFactor, compRef ? (void*)&sub.material.metallicFactor : nullptr};
            ps["submeshes[" + idx + "].material.roughnessFactor"] = {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.roughnessFactor, compRef ? (void*)&sub.material.roughnessFactor : nullptr};
            ps["submeshes[" + idx + "].material.alphaCutoff"] = {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.alphaCutoff, compRef ? (void*)&sub.material.alphaCutoff : nullptr};
            ps["submeshes[" + idx + "].material.foliageTransmission"] = {PropertyType::Float, UpdateFlags_None, (void*)&defSub.material.foliageTransmission, compRef ? (void*)&sub.material.foliageTransmission : nullptr};
            ps["submeshes[" + idx + "].material.alphaMode"] = {PropertyType::Enum, UpdateFlags_Mesh_Reload, (void*)&defSub.material.alphaMode, compRef ? (void*)&sub.material.alphaMode : nullptr};
            ps["submeshes[" + idx + "].material.emissiveFactor"] = {PropertyType::Vector3, UpdateFlags_None, (void*)&defSub.material.emissiveFactor, compRef ? (void*)&sub.material.emissiveFactor : nullptr};
            ps["submeshes[" + idx + "].material.baseColorTexture"] = {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.baseColorTexture, compRef ? (void*)&sub.material.baseColorTexture : nullptr};
            ps["submeshes[" + idx + "].material.emissiveTexture"] = {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.emissiveTexture, compRef ? (void*)&sub.material.emissiveTexture : nullptr};
            ps["submeshes[" + idx + "].material.metallicRoughnessTexture"] = {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.metallicRoughnessTexture, compRef ? (void*)&sub.material.metallicRoughnessTexture : nullptr};
            ps["submeshes[" + idx + "].material.occlusionTexture"] = {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.occlusionTexture, compRef ? (void*)&sub.material.occlusionTexture : nullptr};
            ps["submeshes[" + idx + "].material.normalTexture"] = {PropertyType::Texture, UpdateFlags_Mesh_Texture, (void*)&defSub.material.normalTexture, compRef ? (void*)&sub.material.normalTexture : nullptr};

            ps["submeshes[" + idx + "].primitiveType"] = {PropertyType::Enum, UpdateFlags_Mesh_Reload, (void*)&defSub.primitiveType, compRef ? (void*)&sub.primitiveType : nullptr};
            ps["submeshes[" + idx + "].faceCulling"] = {PropertyType::Bool, UpdateFlags_Mesh_Reload, (void*)&defSub.faceCulling, compRef ? (void*)&sub.faceCulling : nullptr};
            ps["submeshes[" + idx + "].textureShadow"] = {PropertyType::Bool, UpdateFlags_Mesh_Reload, (void*)&defSub.textureShadow, compRef ? (void*)&sub.textureShadow : nullptr};
            ps["submeshes[" + idx + "].textureRect"] = {PropertyType::Vector4, UpdateFlags_None, (void*)&defSub.textureRect, compRef ? (void*)&sub.textureRect : nullptr};
        }
    }

    void enumerateUIContainerProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        UIContainerComponent* comp = static_cast<UIContainerComponent*>(compRef);
        UIContainerComponent& def = getDefaultComponent<UIContainerComponent>();

        enumerateFromDescriptors(compRef, ps, kUIContainerTopProperties);

        ContainerBox& defBox = def.getBox(0);
        for (size_t b = 0; b < (compRef ? comp->boxes.size() : 1); b++) {
            std::string idx = compRef ? std::to_string(b) : "";

            ContainerBox& box = compRef ? comp->boxes[b] : defBox;
            float* defRect = defBox.rect.ptr();
            float* boxRect = compRef ? box.rect.ptr() : nullptr;

            ps["boxes[" + idx + "].layout"] = {PropertyType::UInt, UpdateFlags_None, (void*)&defBox.layout, compRef ? (void*)&box.layout : nullptr};
            ps["boxes[" + idx + "].rect.x"] = {PropertyType::Float, UpdateFlags_None, (void*)&defRect[0], compRef ? (void*)&boxRect[0] : nullptr};
            ps["boxes[" + idx + "].rect.y"] = {PropertyType::Float, UpdateFlags_None, (void*)&defRect[1], compRef ? (void*)&boxRect[1] : nullptr};
            ps["boxes[" + idx + "].rect.width"] = {PropertyType::Float, UpdateFlags_None, (void*)&defRect[2], compRef ? (void*)&boxRect[2] : nullptr};
            ps["boxes[" + idx + "].rect.height"] = {PropertyType::Float, UpdateFlags_None, (void*)&defRect[3], compRef ? (void*)&boxRect[3] : nullptr};
        }
    }

    void enumerateScriptProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        ScriptComponent* comp = static_cast<ScriptComponent*>(compRef);

        ps["scripts"] = {PropertyType::Custom, UpdateFlags_None, nullptr, compRef ? (void*)&comp->scripts : nullptr};

        if (compRef && comp) {
            for (size_t i = 0; i < comp->scripts.size(); i++) {
                auto& script = comp->scripts[i];

                std::string enabledKey = "scripts[" + std::to_string(i) + "].enabled";
                ps[enabledKey] = {PropertyType::Bool, UpdateFlags_None, nullptr, (void*)&script.enabled};

                for (auto& prop : script.properties) {
                    if (prop.type == ScriptPropertyType::Button) continue;
                    std::string key = "scripts[" + std::to_string(i) + "]." + prop.name;
                    PropertyData propData;
                    propData.type = Catalog::scriptPropertyTypeToPropertyType(prop.type);
                    propData.updateFlags = UpdateFlags_None;

                    switch (prop.type) {
                        case ScriptPropertyType::Bool:
                            propData.ref = &prop.valueRef<bool>();
                            propData.def = &prop.defaultValueRef<bool>();
                            break;
                        case ScriptPropertyType::Int:
                            propData.ref = &prop.valueRef<int>();
                            propData.def = &prop.defaultValueRef<int>();
                            break;
                        case ScriptPropertyType::Float:
                            propData.ref = &prop.valueRef<float>();
                            propData.def = &prop.defaultValueRef<float>();
                            break;
                        case ScriptPropertyType::String:
                            propData.ref = &prop.valueRef<std::string>();
                            propData.def = &prop.defaultValueRef<std::string>();
                            break;
                        case ScriptPropertyType::Vector2:
                            propData.ref = &prop.valueRef<Vector2>();
                            propData.def = &prop.defaultValueRef<Vector2>();
                            break;
                        case ScriptPropertyType::Vector3:
                        case ScriptPropertyType::Color3:
                            propData.ref = &prop.valueRef<Vector3>();
                            propData.def = &prop.defaultValueRef<Vector3>();
                            break;
                        case ScriptPropertyType::Vector4:
                        case ScriptPropertyType::Color4:
                            propData.ref = &prop.valueRef<Vector4>();
                            propData.def = &prop.defaultValueRef<Vector4>();
                            break;
                        case ScriptPropertyType::EntityReference:
                            propData.ref = &prop.valueRef<EntityReference>().entity;
                            propData.def = &prop.defaultValueRef<EntityReference>().entity;
                            break;
                        default:
                            propData.ref = nullptr;
                            propData.def = nullptr;
                            break;
                    }

                    ps[key] = propData;

                    // Also expose sceneId for EntityReference properties
                    if (prop.type == ScriptPropertyType::EntityReference) {
                        static uint32_t defSceneId = 0;
                        std::string sceneIdKey = key + ".sceneId";
                        ps[sceneIdKey] = {PropertyType::UInt, UpdateFlags_None, (void*)&defSceneId, (void*)&prop.valueRef<EntityReference>().sceneId};
                    }
                }
            }
        }
    }

    void enumerateParticlesProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        ParticlesComponent* comp = static_cast<ParticlesComponent*>(compRef);
        ParticlesComponent& def = getDefaultComponent<ParticlesComponent>();

        ps["maxParticles"] = {PropertyType::UInt, UpdateFlags_None, &def.maxParticles, comp ? &comp->maxParticles : nullptr};
        ps["emitter"] = {PropertyType::Bool, UpdateFlags_None, &def.emitter, comp ? &comp->emitter : nullptr};
        ps["loop"] = {PropertyType::Bool, UpdateFlags_None, &def.loop, comp ? &comp->loop : nullptr};
        ps["localSpace"] = {PropertyType::Bool, UpdateFlags_None, &def.localSpace, comp ? &comp->localSpace : nullptr};
        ps["rate"] = {PropertyType::Int, UpdateFlags_None, &def.rate, comp ? &comp->rate : nullptr};
        ps["maxPerUpdate"] = {PropertyType::Int, UpdateFlags_None, &def.maxPerUpdate, comp ? &comp->maxPerUpdate : nullptr};
        ps["bursts"] = {PropertyType::Custom, UpdateFlags_None, &def.bursts, comp ? &comp->bursts : nullptr};

        ps["lifeInitializer.minLife"] = {PropertyType::Float, UpdateFlags_None, &def.lifeInitializer.minLife, comp ? &comp->lifeInitializer.minLife : nullptr};
        ps["lifeInitializer.maxLife"] = {PropertyType::Float, UpdateFlags_None, &def.lifeInitializer.maxLife, comp ? &comp->lifeInitializer.maxLife : nullptr};

        ps["positionInitializer.shape"] = {PropertyType::Enum, UpdateFlags_None, &def.positionInitializer.shape, comp ? &comp->positionInitializer.shape : nullptr};
        ps["positionInitializer.minPosition"] = {PropertyType::Vector3, UpdateFlags_None, &def.positionInitializer.minPosition, comp ? &comp->positionInitializer.minPosition : nullptr};
        ps["positionInitializer.maxPosition"] = {PropertyType::Vector3, UpdateFlags_None, &def.positionInitializer.maxPosition, comp ? &comp->positionInitializer.maxPosition : nullptr};
        ps["positionInitializer.radius"] = {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.radius, comp ? &comp->positionInitializer.radius : nullptr};
        ps["positionInitializer.innerRadius"] = {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.innerRadius, comp ? &comp->positionInitializer.innerRadius : nullptr};
        ps["positionInitializer.coneAngle"] = {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.coneAngle, comp ? &comp->positionInitializer.coneAngle : nullptr};
        ps["positionInitializer.coneHeight"] = {PropertyType::Float, UpdateFlags_None, &def.positionInitializer.coneHeight, comp ? &comp->positionInitializer.coneHeight : nullptr};
        ps["positionModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.positionModifier.fromTime, comp ? &comp->positionModifier.fromTime : nullptr};
        ps["positionModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.positionModifier.toTime, comp ? &comp->positionModifier.toTime : nullptr};
        ps["positionModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.positionModifier.function, comp ? &comp->positionModifier.function : nullptr};
        ps["positionModifier.fromPosition"] = {PropertyType::Vector3, UpdateFlags_None, &def.positionModifier.fromPosition, comp ? &comp->positionModifier.fromPosition : nullptr};
        ps["positionModifier.toPosition"] = {PropertyType::Vector3, UpdateFlags_None, &def.positionModifier.toPosition, comp ? &comp->positionModifier.toPosition : nullptr};

        ps["velocityInitializer.minVelocity"] = {PropertyType::Vector3, UpdateFlags_None, &def.velocityInitializer.minVelocity, comp ? &comp->velocityInitializer.minVelocity : nullptr};
        ps["velocityInitializer.maxVelocity"] = {PropertyType::Vector3, UpdateFlags_None, &def.velocityInitializer.maxVelocity, comp ? &comp->velocityInitializer.maxVelocity : nullptr};
        ps["velocityModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.velocityModifier.fromTime, comp ? &comp->velocityModifier.fromTime : nullptr};
        ps["velocityModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.velocityModifier.toTime, comp ? &comp->velocityModifier.toTime : nullptr};
        ps["velocityModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.velocityModifier.function, comp ? &comp->velocityModifier.function : nullptr};
        ps["velocityModifier.fromVelocity"] = {PropertyType::Vector3, UpdateFlags_None, &def.velocityModifier.fromVelocity, comp ? &comp->velocityModifier.fromVelocity : nullptr};
        ps["velocityModifier.toVelocity"] = {PropertyType::Vector3, UpdateFlags_None, &def.velocityModifier.toVelocity, comp ? &comp->velocityModifier.toVelocity : nullptr};

        ps["accelerationInitializer.minAcceleration"] = {PropertyType::Vector3, UpdateFlags_None, &def.accelerationInitializer.minAcceleration, comp ? &comp->accelerationInitializer.minAcceleration : nullptr};
        ps["accelerationInitializer.maxAcceleration"] = {PropertyType::Vector3, UpdateFlags_None, &def.accelerationInitializer.maxAcceleration, comp ? &comp->accelerationInitializer.maxAcceleration : nullptr};
        ps["accelerationModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.accelerationModifier.fromTime, comp ? &comp->accelerationModifier.fromTime : nullptr};
        ps["accelerationModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.accelerationModifier.toTime, comp ? &comp->accelerationModifier.toTime : nullptr};
        ps["accelerationModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.accelerationModifier.function, comp ? &comp->accelerationModifier.function : nullptr};
        ps["accelerationModifier.fromAcceleration"] = {PropertyType::Vector3, UpdateFlags_None, &def.accelerationModifier.fromAcceleration, comp ? &comp->accelerationModifier.fromAcceleration : nullptr};
        ps["accelerationModifier.toAcceleration"] = {PropertyType::Vector3, UpdateFlags_None, &def.accelerationModifier.toAcceleration, comp ? &comp->accelerationModifier.toAcceleration : nullptr};

        ps["colorInitializer.minColor"] = {PropertyType::Vector3, UpdateFlags_None, &def.colorInitializer.minColor, comp ? &comp->colorInitializer.minColor : nullptr};
        ps["colorInitializer.maxColor"] = {PropertyType::Vector3, UpdateFlags_None, &def.colorInitializer.maxColor, comp ? &comp->colorInitializer.maxColor : nullptr};
        ps["colorInitializer.useSRGB"] = {PropertyType::Bool, UpdateFlags_None, &def.colorInitializer.useSRGB, comp ? &comp->colorInitializer.useSRGB : nullptr};
        ps["colorModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.colorModifier.fromTime, comp ? &comp->colorModifier.fromTime : nullptr};
        ps["colorModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.colorModifier.toTime, comp ? &comp->colorModifier.toTime : nullptr};
        ps["colorModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.colorModifier.function, comp ? &comp->colorModifier.function : nullptr};
        ps["colorModifier.fromColor"] = {PropertyType::Vector3, UpdateFlags_None, &def.colorModifier.fromColor, comp ? &comp->colorModifier.fromColor : nullptr};
        ps["colorModifier.toColor"] = {PropertyType::Vector3, UpdateFlags_None, &def.colorModifier.toColor, comp ? &comp->colorModifier.toColor : nullptr};
        ps["colorModifier.useSRGB"] = {PropertyType::Bool, UpdateFlags_None, &def.colorModifier.useSRGB, comp ? &comp->colorModifier.useSRGB : nullptr};

        ps["colorGradient"] = {PropertyType::Custom, UpdateFlags_None, &def.colorGradient, comp ? &comp->colorGradient : nullptr};

        ps["alphaInitializer.minAlpha"] = {PropertyType::Float, UpdateFlags_None, &def.alphaInitializer.minAlpha, comp ? &comp->alphaInitializer.minAlpha : nullptr};
        ps["alphaInitializer.maxAlpha"] = {PropertyType::Float, UpdateFlags_None, &def.alphaInitializer.maxAlpha, comp ? &comp->alphaInitializer.maxAlpha : nullptr};
        ps["alphaModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.fromTime, comp ? &comp->alphaModifier.fromTime : nullptr};
        ps["alphaModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.toTime, comp ? &comp->alphaModifier.toTime : nullptr};
        ps["alphaModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.alphaModifier.function, comp ? &comp->alphaModifier.function : nullptr};
        ps["alphaModifier.fromAlpha"] = {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.fromAlpha, comp ? &comp->alphaModifier.fromAlpha : nullptr};
        ps["alphaModifier.toAlpha"] = {PropertyType::Float, UpdateFlags_None, &def.alphaModifier.toAlpha, comp ? &comp->alphaModifier.toAlpha : nullptr};

        ps["sizeInitializer.minSize"] = {PropertyType::Float, UpdateFlags_None, &def.sizeInitializer.minSize, comp ? &comp->sizeInitializer.minSize : nullptr};
        ps["sizeInitializer.maxSize"] = {PropertyType::Float, UpdateFlags_None, &def.sizeInitializer.maxSize, comp ? &comp->sizeInitializer.maxSize : nullptr};
        ps["sizeModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.fromTime, comp ? &comp->sizeModifier.fromTime : nullptr};
        ps["sizeModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.toTime, comp ? &comp->sizeModifier.toTime : nullptr};
        ps["sizeModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.sizeModifier.function, comp ? &comp->sizeModifier.function : nullptr};
        ps["sizeModifier.fromSize"] = {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.fromSize, comp ? &comp->sizeModifier.fromSize : nullptr};
        ps["sizeModifier.toSize"] = {PropertyType::Float, UpdateFlags_None, &def.sizeModifier.toSize, comp ? &comp->sizeModifier.toSize : nullptr};

        ps["spriteInitializer.frames"] = {PropertyType::Custom, UpdateFlags_None, &def.spriteInitializer.frames, comp ? &comp->spriteInitializer.frames : nullptr};
        ps["spriteModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.spriteModifier.fromTime, comp ? &comp->spriteModifier.fromTime : nullptr};
        ps["spriteModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.spriteModifier.toTime, comp ? &comp->spriteModifier.toTime : nullptr};
        ps["spriteModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.spriteModifier.function, comp ? &comp->spriteModifier.function : nullptr};
        ps["spriteModifier.frames"] = {PropertyType::Custom, UpdateFlags_None, &def.spriteModifier.frames, comp ? &comp->spriteModifier.frames : nullptr};

        ps["rotationInitializer.minRotation"] = {PropertyType::Quat, UpdateFlags_None, &def.rotationInitializer.minRotation, comp ? &comp->rotationInitializer.minRotation : nullptr};
        ps["rotationInitializer.maxRotation"] = {PropertyType::Quat, UpdateFlags_None, &def.rotationInitializer.maxRotation, comp ? &comp->rotationInitializer.maxRotation : nullptr};
        ps["rotationInitializer.shortestPath"] = {PropertyType::Bool, UpdateFlags_None, &def.rotationInitializer.shortestPath, comp ? &comp->rotationInitializer.shortestPath : nullptr};
        ps["rotationModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.rotationModifier.fromTime, comp ? &comp->rotationModifier.fromTime : nullptr};
        ps["rotationModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.rotationModifier.toTime, comp ? &comp->rotationModifier.toTime : nullptr};
        ps["rotationModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.rotationModifier.function, comp ? &comp->rotationModifier.function : nullptr};
        ps["rotationModifier.fromRotation"] = {PropertyType::Quat, UpdateFlags_None, &def.rotationModifier.fromRotation, comp ? &comp->rotationModifier.fromRotation : nullptr};
        ps["rotationModifier.toRotation"] = {PropertyType::Quat, UpdateFlags_None, &def.rotationModifier.toRotation, comp ? &comp->rotationModifier.toRotation : nullptr};
        ps["rotationModifier.shortestPath"] = {PropertyType::Bool, UpdateFlags_None, &def.rotationModifier.shortestPath, comp ? &comp->rotationModifier.shortestPath : nullptr};

        ps["scaleInitializer.minScale"] = {PropertyType::Vector3, UpdateFlags_None, &def.scaleInitializer.minScale, comp ? &comp->scaleInitializer.minScale : nullptr};
        ps["scaleInitializer.maxScale"] = {PropertyType::Vector3, UpdateFlags_None, &def.scaleInitializer.maxScale, comp ? &comp->scaleInitializer.maxScale : nullptr};
        ps["scaleInitializer.linearSort"] = {PropertyType::Bool, UpdateFlags_None, &def.scaleInitializer.linearSort, comp ? &comp->scaleInitializer.linearSort : nullptr};
        ps["scaleModifier.fromTime"] = {PropertyType::Float, UpdateFlags_None, &def.scaleModifier.fromTime, comp ? &comp->scaleModifier.fromTime : nullptr};
        ps["scaleModifier.toTime"] = {PropertyType::Float, UpdateFlags_None, &def.scaleModifier.toTime, comp ? &comp->scaleModifier.toTime : nullptr};
        ps["scaleModifier.function"] = {PropertyType::Ease, UpdateFlags_None, &def.scaleModifier.function, comp ? &comp->scaleModifier.function : nullptr};
        ps["scaleModifier.fromScale"] = {PropertyType::Vector3, UpdateFlags_None, &def.scaleModifier.fromScale, comp ? &comp->scaleModifier.fromScale : nullptr};
        ps["scaleModifier.toScale"] = {PropertyType::Vector3, UpdateFlags_None, &def.scaleModifier.toScale, comp ? &comp->scaleModifier.toScale : nullptr};
    }

    PropertyData getPointsPropertyFast(PointsComponent* comp, const std::string& propertyName) {
        PointsComponent& def = getDefaultComponent<PointsComponent>();
        if (!comp) return PropertyData();

        if (propertyName == "maxPoints") return {PropertyType::UInt, UpdateFlags_None, &def.maxPoints, &comp->maxPoints};
        if (propertyName == "transparent") return {PropertyType::Bool, UpdateFlags_None, &def.transparent, &comp->transparent};
        if (propertyName == "autoTransparency") return {PropertyType::Bool, UpdateFlags_None, &def.autoTransparency, &comp->autoTransparency};
        if (propertyName == "texture") return {PropertyType::Texture, UpdateFlags_Points_Texture, &def.texture, &comp->texture};
        if (propertyName == "shader") return {PropertyType::String, UpdateFlags_Shader_Reload, &def.shader, &comp->shader};
        if (propertyName == "shaderUniforms") return {PropertyType::Custom, UpdateFlags_Shader_Uniforms, &def.shaderUniforms, &comp->shaderUniforms};
        if (propertyName.compare(0, 15, "shaderTextures[") == 0) return resolveShaderTexture(comp->shaderTextures, propertyName);

        if (propertyName == "numFramesRect") {
            return {PropertyType::UInt, UpdateFlags_None, (void*)&def.numFramesRect, (void*)&comp->numFramesRect};
        }

        if (propertyName.compare(0, 11, "framesRect[") == 0) {
            size_t pos = 11;
            size_t frameIndex = 0;
            if (!parseIndex(propertyName, pos, frameIndex) || pos >= propertyName.size() || propertyName[pos] != ']') {
                return PropertyData();
            }
            SpriteFrameData& frame = comp->framesRect[frameIndex];
            SpriteFrameData& defFrame = def.framesRect[0];
            pos++;
            if (pos == propertyName.size()) {
                return {PropertyType::Custom, UpdateFlags_None, (void*)&defFrame, (void*)&frame};
            }
            if (propertyName[pos] != '.') return PropertyData();
            const size_t fieldPos = pos + 1;
            if (propertyName.compare(fieldPos, 4, "name") == 0 && fieldPos + 4 == propertyName.size()) {
                return {PropertyType::String, UpdateFlags_None, (void*)&defFrame.name, (void*)&frame.name};
            }
            if (propertyName.compare(fieldPos, 4, "rect") == 0 && fieldPos + 4 == propertyName.size()) {
                return {PropertyType::Vector4, UpdateFlags_None, (void*)&defFrame.rect, (void*)&frame.rect};
            }
            return PropertyData();
        }

        if (propertyName == "points") {
            static std::vector<PointData> defPoints;
            return {PropertyType::Custom, UpdateFlags_Points, (void*)&defPoints, (void*)&comp->points};
        }

        if (propertyName.compare(0, 7, "points[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') return PropertyData();
            if (index >= comp->points.size()) return PropertyData();
            if (pos + 1 >= propertyName.size()) return PropertyData();
            std::string fieldName = propertyName.substr(pos + 1);
            if (fieldName == ".position") {
                static Vector3 defPos = Vector3(0.0f, 0.0f, 0.0f);
                return {PropertyType::Vector3, UpdateFlags_Points, (void*)&defPos, (void*)&comp->points[index].position};
            }
            if (fieldName == ".color") {
                static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
                return {PropertyType::Vector4, UpdateFlags_Points, (void*)&defColor, (void*)&comp->points[index].color};
            }
            if (fieldName == ".size") {
                static float defSize = 1.0f;
                return {PropertyType::Float, UpdateFlags_Points, (void*)&defSize, (void*)&comp->points[index].size};
            }
            if (fieldName == ".rotation") {
                static float defRotation = 0.0f;
                return {PropertyType::Float, UpdateFlags_Points, (void*)&defRotation, (void*)&comp->points[index].rotation};
            }
            if (fieldName == ".textureRect") {
                static Rect defRect = Rect(0.0f, 0.0f, 1.0f, 1.0f);
                return {PropertyType::Vector4, UpdateFlags_Points, (void*)&defRect, (void*)&comp->points[index].textureRect};
            }
            if (fieldName == ".visible") {
                static bool defVisible = true;
                return {PropertyType::Bool, UpdateFlags_Points, (void*)&defVisible, (void*)&comp->points[index].visible};
            }
        }

        return PropertyData();
    }

    PropertyData resolvePointsPropertyFast(void* comp, const std::string& propertyName) {
        return getPointsPropertyFast(static_cast<PointsComponent*>(comp), propertyName);
    }

    void enumeratePointsProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        PointsComponent* comp = static_cast<PointsComponent*>(compRef);
        PointsComponent& def = getDefaultComponent<PointsComponent>();

        ps["maxPoints"] = {PropertyType::UInt, UpdateFlags_None, &def.maxPoints, comp ? &comp->maxPoints : nullptr};
        ps["transparent"] = {PropertyType::Bool, UpdateFlags_None, &def.transparent, comp ? &comp->transparent : nullptr};
        ps["autoTransparency"] = {PropertyType::Bool, UpdateFlags_None, &def.autoTransparency, comp ? &comp->autoTransparency : nullptr};
        ps["texture"] = {PropertyType::Texture, UpdateFlags_Points_Texture, &def.texture, comp ? &comp->texture : nullptr};
        ps["shader"] = {PropertyType::String, UpdateFlags_Shader_Reload, &def.shader, comp ? &comp->shader : nullptr};
        ps["shaderUniforms"] = {PropertyType::Custom, UpdateFlags_Shader_Uniforms, &def.shaderUniforms, comp ? &comp->shaderUniforms : nullptr};
        enumerateShaderTextures(comp ? &comp->shaderTextures : nullptr, ps);

        static std::vector<PointData> defPoints;
        ps["points"] = {PropertyType::Custom, UpdateFlags_Points, (void*)&defPoints, comp ? (void*)&comp->points : nullptr};

        if (comp) {
            ps["numFramesRect"] = {PropertyType::UInt, UpdateFlags_None, (void*)&def.numFramesRect, (void*)&comp->numFramesRect};
            reachSlots(comp->framesRect, comp->numFramesRect);
            for (unsigned int i = 0; i < comp->numFramesRect; i++) {
                std::string idx = std::to_string(i);
                ps["framesRect[" + idx + "].name"] = {PropertyType::String, UpdateFlags_None, (void*)&def.framesRect[0].name, (void*)&comp->framesRect[i].name};
                ps["framesRect[" + idx + "].rect"] = {PropertyType::Vector4, UpdateFlags_None, (void*)&def.framesRect[0].rect, (void*)&comp->framesRect[i].rect};
            }
            static Vector3 defPos = Vector3(0.0f, 0.0f, 0.0f);
            static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
            static float defSize = 1.0f;
            static float defRotation = 0.0f;
            static Rect defRect = Rect(0.0f, 0.0f, 1.0f, 1.0f);
            static bool defVisible = true;
            for (size_t i = 0; i < comp->points.size(); i++) {
                std::string idx = std::to_string(i);
                ps["points[" + idx + "].position"] = {PropertyType::Vector3, UpdateFlags_Points, (void*)&defPos, (void*)&comp->points[i].position};
                ps["points[" + idx + "].color"] = {PropertyType::Vector4, UpdateFlags_Points, (void*)&defColor, (void*)&comp->points[i].color};
                ps["points[" + idx + "].size"] = {PropertyType::Float, UpdateFlags_Points, (void*)&defSize, (void*)&comp->points[i].size};
                ps["points[" + idx + "].rotation"] = {PropertyType::Float, UpdateFlags_Points, (void*)&defRotation, (void*)&comp->points[i].rotation};
                ps["points[" + idx + "].textureRect"] = {PropertyType::Vector4, UpdateFlags_Points, (void*)&defRect, (void*)&comp->points[i].textureRect};
                ps["points[" + idx + "].visible"] = {PropertyType::Bool, UpdateFlags_Points, (void*)&defVisible, (void*)&comp->points[i].visible};
            }
        }
    }

    PropertyData getLinesPropertyFast(LinesComponent* comp, const std::string& propertyName) {
        LinesComponent& def = getDefaultComponent<LinesComponent>();
        if (!comp) return PropertyData();

        if (propertyName == "maxLines") return {PropertyType::UInt, UpdateFlags_Lines_Reload, &def.maxLines, &comp->maxLines};
        if (propertyName == "shader") return {PropertyType::String, UpdateFlags_Shader_Reload, &def.shader, &comp->shader};
        if (propertyName == "shaderUniforms") return {PropertyType::Custom, UpdateFlags_Shader_Uniforms, &def.shaderUniforms, &comp->shaderUniforms};
        if (propertyName.compare(0, 15, "shaderTextures[") == 0) return resolveShaderTexture(comp->shaderTextures, propertyName);

        if (propertyName == "lines") {
            static std::vector<LineData> defLines;
            return {PropertyType::Custom, UpdateFlags_Lines, (void*)&defLines, (void*)&comp->lines};
        }

        if (propertyName.compare(0, 6, "lines[") == 0) {
            size_t pos = 6;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') return PropertyData();
            if (index >= comp->lines.size()) return PropertyData();
            if (pos + 1 >= propertyName.size()) return PropertyData();

            std::string fieldName = propertyName.substr(pos + 1);
            if (fieldName == ".pointA") {
                static Vector3 defPoint = Vector3(0.0f, 0.0f, 0.0f);
                return {PropertyType::Vector3, UpdateFlags_Lines, (void*)&defPoint, (void*)&comp->lines[index].pointA};
            }
            if (fieldName == ".colorA") {
                static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
                return {PropertyType::Vector4, UpdateFlags_Lines, (void*)&defColor, (void*)&comp->lines[index].colorA};
            }
            if (fieldName == ".pointB") {
                static Vector3 defPoint = Vector3(0.0f, 0.0f, 0.0f);
                return {PropertyType::Vector3, UpdateFlags_Lines, (void*)&defPoint, (void*)&comp->lines[index].pointB};
            }
            if (fieldName == ".colorB") {
                static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
                return {PropertyType::Vector4, UpdateFlags_Lines, (void*)&defColor, (void*)&comp->lines[index].colorB};
            }
        }

        return PropertyData();
    }

    PropertyData resolveLinesPropertyFast(void* comp, const std::string& propertyName) {
        return getLinesPropertyFast(static_cast<LinesComponent*>(comp), propertyName);
    }

    void enumerateLinesProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        LinesComponent* comp = static_cast<LinesComponent*>(compRef);
        LinesComponent& def = getDefaultComponent<LinesComponent>();

        ps["maxLines"] = {PropertyType::UInt, UpdateFlags_Lines_Reload, &def.maxLines, comp ? &comp->maxLines : nullptr};
        ps["shader"] = {PropertyType::String, UpdateFlags_Shader_Reload, &def.shader, comp ? &comp->shader : nullptr};
        ps["shaderUniforms"] = {PropertyType::Custom, UpdateFlags_Shader_Uniforms, &def.shaderUniforms, comp ? &comp->shaderUniforms : nullptr};
        enumerateShaderTextures(comp ? &comp->shaderTextures : nullptr, ps);

        static std::vector<LineData> defLines;
        ps["lines"] = {PropertyType::Custom, UpdateFlags_Lines, (void*)&defLines, comp ? (void*)&comp->lines : nullptr};

        if (comp) {
            static Vector3 defPoint = Vector3(0.0f, 0.0f, 0.0f);
            static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
            for (size_t i = 0; i < comp->lines.size(); i++) {
                std::string idx = std::to_string(i);
                ps["lines[" + idx + "].pointA"] = {PropertyType::Vector3, UpdateFlags_Lines, (void*)&defPoint, (void*)&comp->lines[i].pointA};
                ps["lines[" + idx + "].colorA"] = {PropertyType::Vector4, UpdateFlags_Lines, (void*)&defColor, (void*)&comp->lines[i].colorA};
                ps["lines[" + idx + "].pointB"] = {PropertyType::Vector3, UpdateFlags_Lines, (void*)&defPoint, (void*)&comp->lines[i].pointB};
                ps["lines[" + idx + "].colorB"] = {PropertyType::Vector4, UpdateFlags_Lines, (void*)&defColor, (void*)&comp->lines[i].colorB};
            }
        }
    }

    PropertyData getPolygonPropertyFast(PolygonComponent* comp, const std::string& propertyName) {
        PolygonComponent& def = getDefaultComponent<PolygonComponent>();
        if (!comp) return PropertyData();

        if (propertyName == "points") {
            static std::vector<PolygonPoint> defPoints;
            return {PropertyType::Custom, UpdateFlags_UI_Reload, (void*)&defPoints, (void*)&comp->points};
        }

        if (propertyName.compare(0, 7, "points[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') return PropertyData();
            if (index >= comp->points.size()) return PropertyData();
            if (pos + 1 >= propertyName.size()) return PropertyData();

            std::string fieldName = propertyName.substr(pos + 1);
            if (fieldName == ".position") {
                static Vector3 defPosition = Vector3(0.0f, 0.0f, 0.0f);
                return {PropertyType::Vector3, UpdateFlags_UI_Reload, (void*)&defPosition, (void*)&comp->points[index].position};
            }
            if (fieldName == ".color") {
                static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
                return {PropertyType::Vector4, UpdateFlags_UI_Reload, (void*)&defColor, (void*)&comp->points[index].color};
            }
        }

        return PropertyData();
    }

    PropertyData resolvePolygonPropertyFast(void* comp, const std::string& propertyName) {
        return getPolygonPropertyFast(static_cast<PolygonComponent*>(comp), propertyName);
    }

    void enumeratePolygonProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        PolygonComponent* comp = static_cast<PolygonComponent*>(compRef);
        PolygonComponent& def = getDefaultComponent<PolygonComponent>();

        static std::vector<PolygonPoint> defPoints;
        ps["points"] = {PropertyType::Custom, UpdateFlags_UI_Reload, (void*)&defPoints, comp ? (void*)&comp->points : nullptr};

        if (comp) {
            static Vector3 defPosition = Vector3(0.0f, 0.0f, 0.0f);
            static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
            for (size_t i = 0; i < comp->points.size(); i++) {
                std::string idx = std::to_string(i);
                ps["points[" + idx + "].position"] = {PropertyType::Vector3, UpdateFlags_UI_Reload, (void*)&defPosition, (void*)&comp->points[i].position};
                ps["points[" + idx + "].color"] = {PropertyType::Vector4, UpdateFlags_UI_Reload, (void*)&defColor, (void*)&comp->points[i].color};
            }
        }
    }

    PropertyData getMeshPolygonPropertyFast(MeshPolygonComponent* comp, const std::string& propertyName) {
        if (!comp) return PropertyData();

        PropertyData result = resolveDirectProperties(comp, propertyName, kMeshPolygonTopProperties);
        if (result.ref) return result;

        if (propertyName == "points") {
            static std::vector<PolygonPoint> defPoints;
            return {PropertyType::Custom, UpdateFlags_Mesh_Reload, (void*)&defPoints, (void*)&comp->points};
        }

        if (propertyName.compare(0, 7, "points[") == 0) {
            size_t pos = 7;
            size_t index = 0;
            if (!parseIndex(propertyName, pos, index) || pos >= propertyName.size() || propertyName[pos] != ']') return PropertyData();
            if (index >= comp->points.size()) return PropertyData();
            if (pos + 1 >= propertyName.size()) return PropertyData();

            std::string fieldName = propertyName.substr(pos + 1);
            if (fieldName == ".position") {
                static Vector3 defPosition = Vector3(0.0f, 0.0f, 0.0f);
                return {PropertyType::Vector3, UpdateFlags_Mesh_Reload, (void*)&defPosition, (void*)&comp->points[index].position};
            }
            if (fieldName == ".color") {
                static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
                return {PropertyType::Vector4, UpdateFlags_Mesh_Reload, (void*)&defColor, (void*)&comp->points[index].color};
            }
        }

        return PropertyData();
    }

    PropertyData resolveMeshPolygonPropertyFast(void* comp, const std::string& propertyName) {
        return getMeshPolygonPropertyFast(static_cast<MeshPolygonComponent*>(comp), propertyName);
    }

    void enumerateMeshPolygonProperties(void* compRef, std::map<std::string, PropertyData>& ps) {
        MeshPolygonComponent* comp = static_cast<MeshPolygonComponent*>(compRef);

        enumerateFromDescriptors(compRef, ps, kMeshPolygonTopProperties);

        static std::vector<PolygonPoint> defPoints;
        ps["points"] = {PropertyType::Custom, UpdateFlags_Mesh_Reload, (void*)&defPoints, comp ? (void*)&comp->points : nullptr};

        if (comp) {
            static Vector3 defPosition = Vector3(0.0f, 0.0f, 0.0f);
            static Vector4 defColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
            for (size_t i = 0; i < comp->points.size(); i++) {
                std::string idx = std::to_string(i);
                ps["points[" + idx + "].position"] = {PropertyType::Vector3, UpdateFlags_Mesh_Reload, (void*)&defPosition, (void*)&comp->points[i].position};
                ps["points[" + idx + "].color"] = {PropertyType::Vector4, UpdateFlags_Mesh_Reload, (void*)&defColor, (void*)&comp->points[i].color};
            }
        }
    }

    // ── Resolver dispatch table ──

    static const FastComponentResolver kFastComponentResolvers[] = {
        {ComponentType::Transform, &findComponentPtr<Transform>, &resolveTransformPropertyFast, &enumerateTransformProperties},
        {ComponentType::MeshComponent, &findComponentPtr<MeshComponent>, &resolveMeshPropertyFast, &enumerateMeshProperties},
        {ComponentType::UIComponent, &findComponentPtr<UIComponent>, &resolveUIPropertyFast, &enumerateUIProperties},
        {ComponentType::UILayoutComponent, &findComponentPtr<UILayoutComponent>, &resolveUILayoutPropertyFast, &enumerateUILayoutProperties},
        {ComponentType::UIContainerComponent, &findComponentPtr<UIContainerComponent>, &resolveUIContainerPropertyFast, &enumerateUIContainerProperties},
        {ComponentType::ImageComponent, &findComponentPtr<ImageComponent>, &resolveImagePropertyFast, &enumerateImageProperties},
        {ComponentType::ButtonComponent, &findComponentPtr<ButtonComponent>, &resolveButtonPropertyFast, &enumerateButtonProperties},
        {ComponentType::ScrollbarComponent, &findComponentPtr<ScrollbarComponent>, &resolveScrollbarPropertyFast, &enumerateScrollbarProperties},
        {ComponentType::ScrollViewComponent, &findComponentPtr<ScrollViewComponent>, &resolveScrollViewPropertyFast, &enumerateScrollViewProperties},
        {ComponentType::ProgressbarComponent, &findComponentPtr<ProgressbarComponent>, &resolveProgressbarPropertyFast, &enumerateProgressbarProperties},
        {ComponentType::TextEditComponent, &findComponentPtr<TextEditComponent>, &resolveTextEditPropertyFast, &enumerateTextEditProperties},
        {ComponentType::PanelComponent, &findComponentPtr<PanelComponent>, &resolvePanelPropertyFast, &enumeratePanelProperties},
        {ComponentType::PolygonComponent, &findComponentPtr<PolygonComponent>, &resolvePolygonPropertyFast, &enumeratePolygonProperties},
        {ComponentType::MeshPolygonComponent, &findComponentPtr<MeshPolygonComponent>, &resolveMeshPolygonPropertyFast, &enumerateMeshPolygonProperties},
        {ComponentType::SpriteComponent, &findComponentPtr<SpriteComponent>, &resolveSpritePropertyFast, &enumerateSpriteProperties},
        {ComponentType::TilemapComponent, &findComponentPtr<TilemapComponent>, &resolveTilemapPropertyFast, &enumerateTilemapProperties},
        {ComponentType::TerrainComponent, &findComponentPtr<TerrainComponent>, &resolveTerrainPropertyFast, &enumerateTerrainProperties},
        {ComponentType::LightComponent, &findComponentPtr<LightComponent>, &resolveLightPropertyFast, &enumerateLightProperties},
        {ComponentType::FogComponent, &findComponentPtr<FogComponent>, &resolveFogPropertyFast, &enumerateFogProperties},
        {ComponentType::MirrorComponent, &findComponentPtr<MirrorComponent>, &resolveMirrorPropertyFast, &enumerateMirrorProperties},
        {ComponentType::NetworkComponent, &findComponentPtr<NetworkComponent>, &resolveNetworkPropertyFast, &enumerateNetworkProperties},
        {ComponentType::ReflectionProbeComponent, &findComponentPtr<ReflectionProbeComponent>, &resolveReflectionProbePropertyFast, &enumerateReflectionProbeProperties},
        {ComponentType::Light2DComponent, &findComponentPtr<Light2DComponent>, &resolveLight2DPropertyFast, &enumerateLight2DProperties},
        {ComponentType::Occluder2DComponent, &findComponentPtr<Occluder2DComponent>, &resolveOccluder2DPropertyFast, &enumerateOccluder2DProperties},
        {ComponentType::CameraComponent, &findComponentPtr<CameraComponent>, &resolveCameraPropertyFast, &enumerateCameraProperties},
        {ComponentType::SoundComponent, &findComponentPtr<SoundComponent>, &resolveAudioPropertyFast, &enumerateAudioProperties},
        {ComponentType::SkyComponent, &findComponentPtr<SkyComponent>, &resolveSkyPropertyFast, &enumerateSkyProperties},
        {ComponentType::WaterComponent, &findComponentPtr<WaterComponent>, &resolveWaterPropertyFast, &enumerateWaterProperties},
        {ComponentType::WaterExclusionComponent, &findComponentPtr<WaterExclusionComponent>, &resolveWaterExclusionPropertyFast, &enumerateWaterExclusionProperties},
        {ComponentType::TextComponent, &findComponentPtr<TextComponent>, &resolveTextPropertyFast, &enumerateTextProperties},
        {ComponentType::ScriptComponent, &findComponentPtr<ScriptComponent>, &resolveScriptPropertyFast, &enumerateScriptProperties},
        {ComponentType::Joint2DComponent, &findComponentPtr<Joint2DComponent>, &resolveJoint2DPropertyFast, &enumerateJoint2DProperties},
        {ComponentType::Joint3DComponent, &findComponentPtr<Joint3DComponent>, &resolveJoint3DPropertyFast, &enumerateJoint3DProperties},
        {ComponentType::Character3DComponent, &findComponentPtr<Character3DComponent>, &resolveCharacter3DPropertyFast, &enumerateCharacter3DProperties},
        {ComponentType::Character2DComponent, &findComponentPtr<Character2DComponent>, &resolveCharacter2DPropertyFast, &enumerateCharacter2DProperties},
        {ComponentType::SoftBody3DComponent, &findComponentPtr<SoftBody3DComponent>, &resolveSoftBody3DPropertyFast, &enumerateSoftBody3DProperties},
        {ComponentType::Ragdoll3DComponent, &findComponentPtr<Ragdoll3DComponent>, &resolveRagdoll3DPropertyFast, &enumerateRagdoll3DProperties},
        {ComponentType::Vehicle3DComponent, &findComponentPtr<Vehicle3DComponent>, &resolveVehicle3DPropertyFast, &enumerateVehicle3DProperties},
        {ComponentType::Bone2DComponent, &findComponentPtr<Bone2DComponent>, &resolveBone2DPropertyFast, &enumerateBone2DProperties},
        {ComponentType::IK2DComponent, &findComponentPtr<IK2DComponent>, &resolveIK2DPropertyFast, &enumerateIK2DProperties},
        {ComponentType::Ragdoll2DComponent, &findComponentPtr<Ragdoll2DComponent>, &resolveRagdoll2DPropertyFast, &enumerateRagdoll2DProperties},
        {ComponentType::Skin2DComponent, &findComponentPtr<Skin2DComponent>, &resolveSkin2DPropertyFast, &enumerateSkin2DProperties},
        {ComponentType::IK3DComponent, &findComponentPtr<IK3DComponent>, &resolveIK3DPropertyFast, &enumerateIK3DProperties},
        {ComponentType::Body2DComponent, &findComponentPtr<Body2DComponent>, &resolveBody2DPropertyFast, &enumerateBody2DProperties},
        {ComponentType::Body3DComponent, &findComponentPtr<Body3DComponent>, &resolveBody3DPropertyFast, &enumerateBody3DProperties},
        {ComponentType::InstancedMeshComponent, &findComponentPtr<InstancedMeshComponent>, &resolveInstancedMeshPropertyFast, &enumerateInstancedMeshProperties},
        {ComponentType::ParticlesComponent, &findComponentPtr<ParticlesComponent>, &resolveParticlesPropertyFast, &enumerateParticlesProperties},
        {ComponentType::PointsComponent, &findComponentPtr<PointsComponent>, &resolvePointsPropertyFast, &enumeratePointsProperties},
        {ComponentType::LinesComponent, &findComponentPtr<LinesComponent>, &resolveLinesPropertyFast, &enumerateLinesProperties},
        {ComponentType::ActionComponent, &findComponentPtr<ActionComponent>, &resolveActionPropertyFast, &enumerateActionProperties},
        {ComponentType::TimedActionComponent, &findComponentPtr<TimedActionComponent>, &resolveTimedActionPropertyFast, &enumerateTimedActionProperties},
        {ComponentType::PositionActionComponent, &findComponentPtr<PositionActionComponent>, &resolvePositionActionPropertyFast, &enumeratePositionActionProperties},
        {ComponentType::RotationActionComponent, &findComponentPtr<RotationActionComponent>, &resolveRotationActionPropertyFast, &enumerateRotationActionProperties},
        {ComponentType::ScaleActionComponent, &findComponentPtr<ScaleActionComponent>, &resolveScaleActionPropertyFast, &enumerateScaleActionProperties},
        {ComponentType::ColorActionComponent, &findComponentPtr<ColorActionComponent>, &resolveColorActionPropertyFast, &enumerateColorActionProperties},
        {ComponentType::AlphaActionComponent, &findComponentPtr<AlphaActionComponent>, &resolveAlphaActionPropertyFast, &enumerateAlphaActionProperties},
        {ComponentType::SpriteAnimationComponent, &findComponentPtr<SpriteAnimationComponent>, &resolveSpriteAnimationPropertyFast, &enumerateSpriteAnimationProperties},
        {ComponentType::AnimationComponent, &findComponentPtr<AnimationComponent>, &resolveAnimationPropertyFast, &enumerateAnimationProperties},
        {ComponentType::ModelComponent, &findComponentPtr<ModelComponent>, &resolveModelPropertyFast, &enumerateModelProperties},
        {ComponentType::BundleComponent, &findComponentPtr<BundleComponent>, &resolveBundlePropertyFast, &enumerateBundleProperties},
        {ComponentType::BoneComponent, &findComponentPtr<BoneComponent>, &resolveBonePropertyFast, &enumerateBoneProperties},
        {ComponentType::SkinComponent, &findComponentPtr<SkinComponent>, &resolveSkinPropertyFast, &enumerateSkinProperties},
        {ComponentType::KeyframeTracksComponent, &findComponentPtr<KeyframeTracksComponent>, &resolveKeyframeTracksPropertyFast, &enumerateKeyframeTracksProperties},
        {ComponentType::TranslateTracksComponent, &findComponentPtr<TranslateTracksComponent>, &resolveTranslateTracksPropertyFast, &enumerateTranslateTracksProperties},
        {ComponentType::RotateTracksComponent, &findComponentPtr<RotateTracksComponent>, &resolveRotateTracksPropertyFast, &enumerateRotateTracksProperties},
        {ComponentType::ScaleTracksComponent, &findComponentPtr<ScaleTracksComponent>, &resolveScaleTracksPropertyFast, &enumerateScaleTracksProperties},
        {ComponentType::MorphTracksComponent, &findComponentPtr<MorphTracksComponent>, &resolveMorphTracksPropertyFast, &enumerateMorphTracksProperties},
    };

    PropertyData tryGetFastProperty(EntityRegistry* registry, Entity entity, ComponentType component, const std::string& propertyName) {
        for (const FastComponentResolver& resolver : kFastComponentResolvers) {
            if (resolver.component != component) {
                continue;
            }

            void* comp = resolver.findComponent(registry, entity);
            if (!comp) {
                return PropertyData();
            }

            return resolver.resolve(comp, propertyName);
        }

        return PropertyData();
    }

    bool tryEnumerateProperties(ComponentType component, void* compRef, std::map<std::string, PropertyData>& ps) {
        for (const FastComponentResolver& resolver : kFastComponentResolvers) {
            if (resolver.component == component) {
                resolver.enumerate(compRef, ps);
                return true;
            }
        }
        return false;
    }

    bool tryEnumerateEntityProperties(EntityRegistry* registry, Entity entity, ComponentType component, std::map<std::string, PropertyData>& ps) {
        for (const FastComponentResolver& resolver : kFastComponentResolvers) {
            if (resolver.component == component) {
                void* comp = resolver.findComponent(registry, entity);
                if (!comp) return false;
                resolver.enumerate(comp, ps);
                return true;
            }
        }
        return false;
    }

}

using namespace doriax;

editor::Catalog::Catalog(){
}

std::string editor::Catalog::removeComponentSuffix(std::string str) {
    // Convert to lowercase first
    std::transform(str.begin(), str.end(), str.begin(), 
                   [](unsigned char c) { return std::tolower(c); });

    // Check if string ends with "component"
    const std::string suffix = "component";
    if (str.length() >= suffix.length() && 
        str.substr(str.length() - suffix.length()) == suffix) {
        str.erase(str.length() - suffix.length());
    }

    return str;
}

std::string editor::Catalog::getComponentName(ComponentType component, bool removeSuffix){
    std::string name;

    if(component == ComponentType::ActionComponent){
        name = "ActionComponent";
    }else if(component == ComponentType::AlphaActionComponent){
        name = "AlphaActionComponent";
    }else if(component == ComponentType::AnimationComponent){
        name = "AnimationComponent";
    }else if(component == ComponentType::SoundComponent){
        name = "SoundComponent";
    }else if(component == ComponentType::Body2DComponent){
        name = "Body2DComponent";
    }else if(component == ComponentType::Body3DComponent){
        name = "Body3DComponent";
    }else if(component == ComponentType::BoneComponent){
        name = "BoneComponent";
    }else if(component == ComponentType::SkinComponent){
        name = "SkinComponent";
    }else if(component == ComponentType::BundleComponent){
        name = "BundleComponent";
    }else if(component == ComponentType::ButtonComponent){
        name = "ButtonComponent";
    }else if(component == ComponentType::CameraComponent){
        name = "CameraComponent";
    }else if(component == ComponentType::ColorActionComponent){
        name = "ColorActionComponent";
    }else if(component == ComponentType::FogComponent){
        name = "FogComponent";
    }else if(component == ComponentType::MirrorComponent){
        name = "MirrorComponent";
    }else if(component == ComponentType::NetworkComponent){
        name = "NetworkComponent";
    }else if(component == ComponentType::ReflectionProbeComponent){
        name = "ReflectionProbeComponent";
    }else if(component == ComponentType::WaterComponent){
        name = "WaterComponent";
    }else if(component == ComponentType::WaterExclusionComponent){
        name = "WaterExclusionComponent";
    }else if(component == ComponentType::Light2DComponent){
        name = "Light2DComponent";
    }else if(component == ComponentType::Occluder2DComponent){
        name = "Occluder2DComponent";
    }else if(component == ComponentType::ImageComponent){
        name = "ImageComponent";
    }else if(component == ComponentType::InstancedMeshComponent){
        name = "InstancedMeshComponent";
    }else if(component == ComponentType::Joint2DComponent){
        name = "Joint2DComponent";
    }else if(component == ComponentType::Joint3DComponent){
        name = "Joint3DComponent";
    }else if(component == ComponentType::Character3DComponent){
        name = "Character3DComponent";
    }else if(component == ComponentType::Character2DComponent){
        name = "Character2DComponent";
    }else if(component == ComponentType::SoftBody3DComponent){
        name = "SoftBody3DComponent";
    }else if(component == ComponentType::Ragdoll3DComponent){
        name = "Ragdoll3DComponent";
    }else if(component == ComponentType::Vehicle3DComponent){
        name = "Vehicle3DComponent";
    }else if(component == ComponentType::Bone2DComponent){
        name = "Bone2DComponent";
    }else if(component == ComponentType::IK2DComponent){
        name = "IK2DComponent";
    }else if(component == ComponentType::Ragdoll2DComponent){
        name = "Ragdoll2DComponent";
    }else if(component == ComponentType::Skin2DComponent){
        name = "Skin2DComponent";
    }else if(component == ComponentType::IK3DComponent){
        name = "IK3DComponent";
    }else if(component == ComponentType::KeyframeTracksComponent){
        name = "KeyframeTracksComponent";
    }else if(component == ComponentType::LightComponent){
        name = "LightComponent";
    }else if(component == ComponentType::LinesComponent){
        name = "LinesComponent";
    }else if(component == ComponentType::MeshComponent){
        name = "MeshComponent";
    }else if(component == ComponentType::MeshPolygonComponent){
        name = "MeshPolygonComponent";
    }else if(component == ComponentType::ModelComponent){
        name = "ModelComponent";
    }else if(component == ComponentType::MorphTracksComponent){
        name = "MorphTracksComponent";
    }else if(component == ComponentType::PanelComponent){
        name = "PanelComponent";
    }else if(component == ComponentType::ParticlesComponent){
        name = "ParticlesComponent";
    }else if(component == ComponentType::PointsComponent){
        name = "PointsComponent";
    }else if(component == ComponentType::PolygonComponent){
        name = "PolygonComponent";
    }else if(component == ComponentType::PositionActionComponent){
        name = "PositionActionComponent";
    }else if(component == ComponentType::ProgressbarComponent){
        name = "ProgressbarComponent";
    }else if(component == ComponentType::RotateTracksComponent){
        name = "RotateTracksComponent";
    }else if(component == ComponentType::RotationActionComponent){
        name = "RotationActionComponent";
    }else if(component == ComponentType::ScaleActionComponent){
        name = "ScaleActionComponent";
    }else if(component == ComponentType::ScaleTracksComponent){
        name = "ScaleTracksComponent";
    }else if(component == ComponentType::ScriptComponent){
        name = "ScriptComponent";
    }else if(component == ComponentType::ScrollbarComponent){
        name = "ScrollbarComponent";
    }else if(component == ComponentType::ScrollViewComponent){
        name = "ScrollViewComponent";
    }else if(component == ComponentType::SkyComponent){
        name = "SkyComponent";
    }else if(component == ComponentType::SpriteAnimationComponent){
        name = "SpriteAnimationComponent";
    }else if(component == ComponentType::SpriteComponent){
        name = "SpriteComponent";
    }else if(component == ComponentType::TerrainComponent){
        name = "TerrainComponent";
    }else if(component == ComponentType::TextComponent){
        name = "TextComponent";
    }else if(component == ComponentType::TextEditComponent){
        name = "TextEditComponent";
    }else if(component == ComponentType::TilemapComponent){
        name = "TilemapComponent";

    }else if(component == ComponentType::TimedActionComponent){
        name = "TimedActionComponent";
    }else if(component == ComponentType::Transform){
        name = "Transform";
    }else if(component == ComponentType::TranslateTracksComponent){
        name = "TranslateTracksComponent";
    }else if(component == ComponentType::UIComponent){
        name = "UIComponent";
    }else if(component == ComponentType::UIContainerComponent){
        name = "UIContainerComponent";
    }else if(component == ComponentType::UILayoutComponent){
        name = "UILayoutComponent";
    }else{
        return "";
    }

    if(removeSuffix){
        return removeComponentSuffix(name);
    }

    return name;
}

ComponentId editor::Catalog::getComponentId(const EntityRegistry* registry, ComponentType compType) {
    using namespace doriax;
    switch (compType) {
        case ComponentType::Transform:
            return registry->getComponentId<Transform>();
        case ComponentType::MeshComponent:
            return registry->getComponentId<MeshComponent>();
        case ComponentType::UIComponent:
            return registry->getComponentId<UIComponent>();
        case ComponentType::UILayoutComponent:
            return registry->getComponentId<UILayoutComponent>();
        case ComponentType::ActionComponent:
            return registry->getComponentId<ActionComponent>();
        case ComponentType::AlphaActionComponent:
            return registry->getComponentId<AlphaActionComponent>();
        case ComponentType::AnimationComponent:
            return registry->getComponentId<AnimationComponent>();
        case ComponentType::SoundComponent:
            return registry->getComponentId<SoundComponent>();
        case ComponentType::Body2DComponent:
            return registry->getComponentId<Body2DComponent>();
        case ComponentType::Body3DComponent:
            return registry->getComponentId<Body3DComponent>();
        case ComponentType::BoneComponent:
            return registry->getComponentId<BoneComponent>();
        case ComponentType::SkinComponent:
            return registry->getComponentId<SkinComponent>();
        case ComponentType::BundleComponent:
            return registry->getComponentId<BundleComponent>();
        case ComponentType::ButtonComponent:
            return registry->getComponentId<ButtonComponent>();
        case ComponentType::CameraComponent:
            return registry->getComponentId<CameraComponent>();
        case ComponentType::ColorActionComponent:
            return registry->getComponentId<ColorActionComponent>();
        case ComponentType::FogComponent:
            return registry->getComponentId<FogComponent>();
        case ComponentType::MirrorComponent:
            return registry->getComponentId<MirrorComponent>();
        case ComponentType::NetworkComponent:
            return registry->getComponentId<NetworkComponent>();
        case ComponentType::ReflectionProbeComponent:
            return registry->getComponentId<ReflectionProbeComponent>();
        case ComponentType::WaterComponent:
            return registry->getComponentId<WaterComponent>();
        case ComponentType::WaterExclusionComponent:
            return registry->getComponentId<WaterExclusionComponent>();
        case ComponentType::Light2DComponent:
            return registry->getComponentId<Light2DComponent>();
        case ComponentType::Occluder2DComponent:
            return registry->getComponentId<Occluder2DComponent>();
        case ComponentType::ImageComponent:
            return registry->getComponentId<ImageComponent>();
        case ComponentType::InstancedMeshComponent:
            return registry->getComponentId<InstancedMeshComponent>();
        case ComponentType::Joint2DComponent:
            return registry->getComponentId<Joint2DComponent>();
        case ComponentType::Joint3DComponent:
            return registry->getComponentId<Joint3DComponent>();
        case ComponentType::Character3DComponent:
            return registry->getComponentId<Character3DComponent>();
        case ComponentType::Character2DComponent:
            return registry->getComponentId<Character2DComponent>();
        case ComponentType::SoftBody3DComponent:
            return registry->getComponentId<SoftBody3DComponent>();
        case ComponentType::Ragdoll3DComponent:
            return registry->getComponentId<Ragdoll3DComponent>();
        case ComponentType::Vehicle3DComponent:
            return registry->getComponentId<Vehicle3DComponent>();
        case ComponentType::Bone2DComponent:
            return registry->getComponentId<Bone2DComponent>();
        case ComponentType::IK2DComponent:
            return registry->getComponentId<IK2DComponent>();
        case ComponentType::Ragdoll2DComponent:
            return registry->getComponentId<Ragdoll2DComponent>();
        case ComponentType::Skin2DComponent:
            return registry->getComponentId<Skin2DComponent>();
        case ComponentType::IK3DComponent:
            return registry->getComponentId<IK3DComponent>();
        case ComponentType::KeyframeTracksComponent:
            return registry->getComponentId<KeyframeTracksComponent>();
        case ComponentType::LightComponent:
            return registry->getComponentId<LightComponent>();
        case ComponentType::LinesComponent:
            return registry->getComponentId<LinesComponent>();
        case ComponentType::MeshPolygonComponent:
            return registry->getComponentId<MeshPolygonComponent>();
        case ComponentType::ModelComponent:
            return registry->getComponentId<ModelComponent>();
        case ComponentType::MorphTracksComponent:
            return registry->getComponentId<MorphTracksComponent>();
        case ComponentType::PanelComponent:
            return registry->getComponentId<PanelComponent>();
        case ComponentType::ParticlesComponent:
            return registry->getComponentId<ParticlesComponent>();
        case ComponentType::PointsComponent:
            return registry->getComponentId<PointsComponent>();
        case ComponentType::PolygonComponent:
            return registry->getComponentId<PolygonComponent>();
        case ComponentType::PositionActionComponent:
            return registry->getComponentId<PositionActionComponent>();
        case ComponentType::ProgressbarComponent:
            return registry->getComponentId<ProgressbarComponent>();
        case ComponentType::RotateTracksComponent:
            return registry->getComponentId<RotateTracksComponent>();
        case ComponentType::RotationActionComponent:
            return registry->getComponentId<RotationActionComponent>();
        case ComponentType::ScaleActionComponent:
            return registry->getComponentId<ScaleActionComponent>();
        case ComponentType::ScaleTracksComponent:
            return registry->getComponentId<ScaleTracksComponent>();
        case ComponentType::ScriptComponent:
            return registry->getComponentId<ScriptComponent>();
        case ComponentType::ScrollbarComponent:
            return registry->getComponentId<ScrollbarComponent>();
        case ComponentType::ScrollViewComponent:
            return registry->getComponentId<ScrollViewComponent>();
        case ComponentType::SkyComponent:
            return registry->getComponentId<SkyComponent>();
        case ComponentType::SpriteAnimationComponent:
            return registry->getComponentId<SpriteAnimationComponent>();
        case ComponentType::SpriteComponent:
            return registry->getComponentId<SpriteComponent>();
        case ComponentType::TerrainComponent:
            return registry->getComponentId<TerrainComponent>();
        case ComponentType::TextComponent:
            return registry->getComponentId<TextComponent>();
        case ComponentType::TextEditComponent:
            return registry->getComponentId<TextEditComponent>();
        case ComponentType::TilemapComponent:
            return registry->getComponentId<TilemapComponent>();
        case ComponentType::TimedActionComponent:
            return registry->getComponentId<TimedActionComponent>();
        case ComponentType::TranslateTracksComponent:
            return registry->getComponentId<TranslateTracksComponent>();
        case ComponentType::UIContainerComponent:
            return registry->getComponentId<UIContainerComponent>();
        default:
            return 0;
    }
}

editor::ComponentType editor::Catalog::getComponentType(const std::string& componentName) {
    std::string normalizedName = removeComponentSuffix(componentName);

    if(normalizedName == "action"){
        return ComponentType::ActionComponent;
    }else if(normalizedName == "alphaaction"){
        return ComponentType::AlphaActionComponent;
    }else if(normalizedName == "animation"){
        return ComponentType::AnimationComponent;
    }else if(normalizedName == "sound" || normalizedName == "audio"){ // Backward compatibility: "audio" is the old name, remove it in a future release
        return ComponentType::SoundComponent;
    }else if(normalizedName == "body2d"){
        return ComponentType::Body2DComponent;
    }else if(normalizedName == "body3d"){
        return ComponentType::Body3DComponent;
    }else if(normalizedName == "bone"){
        return ComponentType::BoneComponent;
    }else if(normalizedName == "skin"){
        return ComponentType::SkinComponent;
    }else if(normalizedName == "bundle"){
        return ComponentType::BundleComponent;
    }else if(normalizedName == "button"){
        return ComponentType::ButtonComponent;
    }else if(normalizedName == "camera"){
        return ComponentType::CameraComponent;
    }else if(normalizedName == "coloraction"){
        return ComponentType::ColorActionComponent;
    }else if(normalizedName == "fog"){
        return ComponentType::FogComponent;
    }else if(normalizedName == "mirror"){
        return ComponentType::MirrorComponent;
    }else if(normalizedName == "network"){
        return ComponentType::NetworkComponent;
    }else if(normalizedName == "reflectionprobe"){
        return ComponentType::ReflectionProbeComponent;
    }else if(normalizedName == "water"){
        return ComponentType::WaterComponent;
    }else if(normalizedName == "waterexclusion"){
        return ComponentType::WaterExclusionComponent;
    }else if(normalizedName == "light2d"){
        return ComponentType::Light2DComponent;
    }else if(normalizedName == "occluder2d"){
        return ComponentType::Occluder2DComponent;
    }else if(normalizedName == "image"){
        return ComponentType::ImageComponent;
    }else if(normalizedName == "instancedmesh"){
        return ComponentType::InstancedMeshComponent;
    }else if(normalizedName == "joint2d"){
        return ComponentType::Joint2DComponent;
    }else if(normalizedName == "joint3d"){
        return ComponentType::Joint3DComponent;
    }else if(normalizedName == "character3d"){
        return ComponentType::Character3DComponent;
    }else if(normalizedName == "character2d"){
        return ComponentType::Character2DComponent;
    }else if(normalizedName == "softbody3d"){
        return ComponentType::SoftBody3DComponent;
    }else if(normalizedName == "ragdoll3d"){
        return ComponentType::Ragdoll3DComponent;
    }else if(normalizedName == "vehicle3d"){
        return ComponentType::Vehicle3DComponent;
    }else if(normalizedName == "bone2d"){
        return ComponentType::Bone2DComponent;
    }else if(normalizedName == "ik2d"){
        return ComponentType::IK2DComponent;
    }else if(normalizedName == "ragdoll2d"){
        return ComponentType::Ragdoll2DComponent;
    }else if(normalizedName == "skin2d"){
        return ComponentType::Skin2DComponent;
    }else if(normalizedName == "ik3d"){
        return ComponentType::IK3DComponent;
    }else if(normalizedName == "keyframetracks"){
        return ComponentType::KeyframeTracksComponent;
    }else if(normalizedName == "light"){
        return ComponentType::LightComponent;
    }else if(normalizedName == "lines"){
        return ComponentType::LinesComponent;
    }else if(normalizedName == "mesh"){
        return ComponentType::MeshComponent;
    }else if(normalizedName == "meshpolygon"){
        return ComponentType::MeshPolygonComponent;
    }else if(normalizedName == "model"){
        return ComponentType::ModelComponent;
    }else if(normalizedName == "morphtracks"){
        return ComponentType::MorphTracksComponent;
    }else if(normalizedName == "panel"){
        return ComponentType::PanelComponent;
    }else if(normalizedName == "particles"){
        return ComponentType::ParticlesComponent;
    }else if(normalizedName == "points"){
        return ComponentType::PointsComponent;
    }else if(normalizedName == "polygon"){
        return ComponentType::PolygonComponent;
    }else if(normalizedName == "positionaction"){
        return ComponentType::PositionActionComponent;
    }else if(normalizedName == "progressbar"){
        return ComponentType::ProgressbarComponent;
    }else if(normalizedName == "rotatetracks"){
        return ComponentType::RotateTracksComponent;
    }else if(normalizedName == "rotationaction"){
        return ComponentType::RotationActionComponent;
    }else if(normalizedName == "scaleaction"){
        return ComponentType::ScaleActionComponent;
    }else if(normalizedName == "scaletracks"){
        return ComponentType::ScaleTracksComponent;
    }else if(normalizedName == "script"){
        return ComponentType::ScriptComponent;
    }else if(normalizedName == "scrollbar"){
        return ComponentType::ScrollbarComponent;
    }else if(normalizedName == "scrollview"){
        return ComponentType::ScrollViewComponent;
    }else if(normalizedName == "sky"){
        return ComponentType::SkyComponent;
    }else if(normalizedName == "spriteanimation"){
        return ComponentType::SpriteAnimationComponent;
    }else if(normalizedName == "sprite"){
        return ComponentType::SpriteComponent;
    }else if(normalizedName == "terrain"){
        return ComponentType::TerrainComponent;
    }else if(normalizedName == "text"){
        return ComponentType::TextComponent;
    }else if(normalizedName == "textedit"){
        return ComponentType::TextEditComponent;
    }else if(normalizedName == "tilemap"){
        return ComponentType::TilemapComponent;
    }else if(normalizedName == "timedaction"){
        return ComponentType::TimedActionComponent;
    }else if(normalizedName == "transform"){
        return ComponentType::Transform;
    }else if(normalizedName == "translatetracks"){
        return ComponentType::TranslateTracksComponent;
    }else if(normalizedName == "ui"){
        return ComponentType::UIComponent;
    }else if(normalizedName == "uicontainer"){
        return ComponentType::UIContainerComponent;
    }else if(normalizedName == "uilayout"){
        return ComponentType::UILayoutComponent;
    }

    throw std::invalid_argument("Unknown component type: " + componentName);
}

Signature editor::Catalog::componentTypeToSignature(const EntityRegistry* registry, ComponentType compType) {
    Signature signature;
    ComponentId cid = getComponentId(registry, compType);
    signature.set(cid, true);
    return signature;
}

editor::ComponentMask editor::Catalog::componentTypeToMask(ComponentType compType) {
    return ComponentMask().set(static_cast<size_t>(compType));
}

Signature editor::Catalog::componentMaskToSignature(const EntityRegistry* registry, const ComponentMask& mask) {
    Signature signature;
    for (size_t i = 0; i < mask.size(); ++i) {
        if (mask.test(i)) {
            auto compType = static_cast<ComponentType>(i);
            ComponentId cid = getComponentId(registry, compType);
            signature.set(cid, true);
        }
    }
    return signature;
}

editor::PropertyType editor::Catalog::scriptPropertyTypeToPropertyType(ScriptPropertyType scriptType) {
    switch (scriptType) {
        case doriax::ScriptPropertyType::Bool: return editor::PropertyType::Bool;
        case doriax::ScriptPropertyType::Int: return editor::PropertyType::Int;
        case doriax::ScriptPropertyType::Float: return editor::PropertyType::Float;
        case doriax::ScriptPropertyType::String: return editor::PropertyType::String;
        case doriax::ScriptPropertyType::Vector2: return editor::PropertyType::Vector2;
        case doriax::ScriptPropertyType::Vector3: return editor::PropertyType::Vector3;
        case doriax::ScriptPropertyType::Vector4: return editor::PropertyType::Vector4;
        case doriax::ScriptPropertyType::Color3: return editor::PropertyType::Vector3;
        case doriax::ScriptPropertyType::Color4: return editor::PropertyType::Vector4;
        case doriax::ScriptPropertyType::EntityReference: return PropertyType::EntityReference;
        default: return editor::PropertyType::Custom;
    }
}

std::map<std::string, editor::PropertyData> editor::Catalog::getProperties(ComponentType component, void* compRef){
    std::map<std::string, editor::PropertyData> ps;
    tryEnumerateProperties(component, compRef, ps);
    return ps;
}

std::vector<editor::ComponentType> editor::Catalog::findComponents(EntityRegistry* registry, Entity entity){
    std::vector<editor::ComponentType> ret;

    if (registry->findComponent<ActionComponent>(entity)){
        ret.push_back(ComponentType::ActionComponent);
    }
    if (registry->findComponent<AlphaActionComponent>(entity)){
        ret.push_back(ComponentType::AlphaActionComponent);
    }
    if (registry->findComponent<AnimationComponent>(entity)){
        ret.push_back(ComponentType::AnimationComponent);
    }
    if (registry->findComponent<SoundComponent>(entity)){
        ret.push_back(ComponentType::SoundComponent);
    }
    if (registry->findComponent<Body2DComponent>(entity)){
        ret.push_back(ComponentType::Body2DComponent);
    }
    if (registry->findComponent<Body3DComponent>(entity)){
        ret.push_back(ComponentType::Body3DComponent);
    }
    if (registry->findComponent<BoneComponent>(entity)){
        ret.push_back(ComponentType::BoneComponent);
    }
    if (registry->findComponent<BundleComponent>(entity)){
        ret.push_back(ComponentType::BundleComponent);
    }
    if (registry->findComponent<ButtonComponent>(entity)){
        ret.push_back(ComponentType::ButtonComponent);
    }
    if (registry->findComponent<CameraComponent>(entity)){
        ret.push_back(ComponentType::CameraComponent);
    }
    if (registry->findComponent<ColorActionComponent>(entity)){
        ret.push_back(ComponentType::ColorActionComponent);
    }
    if (registry->findComponent<FogComponent>(entity)){
        ret.push_back(ComponentType::FogComponent);
    }
    if (registry->findComponent<MirrorComponent>(entity)){
        ret.push_back(ComponentType::MirrorComponent);
    }
    if (registry->findComponent<NetworkComponent>(entity)){
        ret.push_back(ComponentType::NetworkComponent);
    }
    if (registry->findComponent<ReflectionProbeComponent>(entity)){
        ret.push_back(ComponentType::ReflectionProbeComponent);
    }
    if (registry->findComponent<WaterComponent>(entity)){
        ret.push_back(ComponentType::WaterComponent);
    }
    if (registry->findComponent<WaterExclusionComponent>(entity)){
        ret.push_back(ComponentType::WaterExclusionComponent);
    }
    if (registry->findComponent<Light2DComponent>(entity)){
        ret.push_back(ComponentType::Light2DComponent);
    }
    if (registry->findComponent<Occluder2DComponent>(entity)){
        ret.push_back(ComponentType::Occluder2DComponent);
    }
    if (registry->findComponent<ImageComponent>(entity)){
        ret.push_back(ComponentType::ImageComponent);
    }
    if (registry->findComponent<InstancedMeshComponent>(entity)){
        ret.push_back(ComponentType::InstancedMeshComponent);
    }
    if (registry->findComponent<Joint2DComponent>(entity)){
        ret.push_back(ComponentType::Joint2DComponent);
    }
    if (registry->findComponent<Joint3DComponent>(entity)){
        ret.push_back(ComponentType::Joint3DComponent);
    }
    if (registry->findComponent<Character3DComponent>(entity)){
        ret.push_back(ComponentType::Character3DComponent);
    }
    if (registry->findComponent<Character2DComponent>(entity)){
        ret.push_back(ComponentType::Character2DComponent);
    }
    if (registry->findComponent<SoftBody3DComponent>(entity)){
        ret.push_back(ComponentType::SoftBody3DComponent);
    }
    if (registry->findComponent<Ragdoll3DComponent>(entity)){
        ret.push_back(ComponentType::Ragdoll3DComponent);
    }
    if (registry->findComponent<Vehicle3DComponent>(entity)){
        ret.push_back(ComponentType::Vehicle3DComponent);
    }
    if (registry->findComponent<Bone2DComponent>(entity)){
        ret.push_back(ComponentType::Bone2DComponent);
    }
    if (registry->findComponent<IK2DComponent>(entity)){
        ret.push_back(ComponentType::IK2DComponent);
    }
    if (registry->findComponent<Ragdoll2DComponent>(entity)){
        ret.push_back(ComponentType::Ragdoll2DComponent);
    }
    if (registry->findComponent<Skin2DComponent>(entity)){
        ret.push_back(ComponentType::Skin2DComponent);
    }
    if (registry->findComponent<IK3DComponent>(entity)){
        ret.push_back(ComponentType::IK3DComponent);
    }
    if (registry->findComponent<KeyframeTracksComponent>(entity)){
        ret.push_back(ComponentType::KeyframeTracksComponent);
    }
    if (registry->findComponent<LightComponent>(entity)){
        ret.push_back(ComponentType::LightComponent);
    }
    if (registry->findComponent<LinesComponent>(entity)){
        ret.push_back(ComponentType::LinesComponent);
    }
    if (registry->findComponent<MeshComponent>(entity)){
        ret.push_back(ComponentType::MeshComponent);
    }
    if (registry->findComponent<MeshPolygonComponent>(entity)){
        ret.push_back(ComponentType::MeshPolygonComponent);
    }
    if (registry->findComponent<ModelComponent>(entity)){
        ret.push_back(ComponentType::ModelComponent);
    }
    if (registry->findComponent<MorphTracksComponent>(entity)){
        ret.push_back(ComponentType::MorphTracksComponent);
    }
    if (registry->findComponent<PanelComponent>(entity)){
        ret.push_back(ComponentType::PanelComponent);
    }
    if (registry->findComponent<ParticlesComponent>(entity)){
        ret.push_back(ComponentType::ParticlesComponent);
    }
    if (registry->findComponent<PointsComponent>(entity)){
        ret.push_back(ComponentType::PointsComponent);
    }
    if (registry->findComponent<PolygonComponent>(entity)){
        ret.push_back(ComponentType::PolygonComponent);
    }
    if (registry->findComponent<PositionActionComponent>(entity)){
        ret.push_back(ComponentType::PositionActionComponent);
    }
    if (registry->findComponent<ProgressbarComponent>(entity)){
        ret.push_back(ComponentType::ProgressbarComponent);
    }
    if (registry->findComponent<RotateTracksComponent>(entity)){
        ret.push_back(ComponentType::RotateTracksComponent);
    }
    if (registry->findComponent<RotationActionComponent>(entity)){
        ret.push_back(ComponentType::RotationActionComponent);
    }
    if (registry->findComponent<ScaleActionComponent>(entity)){
        ret.push_back(ComponentType::ScaleActionComponent);
    }
    if (registry->findComponent<ScaleTracksComponent>(entity)){
        ret.push_back(ComponentType::ScaleTracksComponent);
    }
    if (registry->findComponent<ScriptComponent>(entity)){
        ret.push_back(ComponentType::ScriptComponent);
    }
    if (registry->findComponent<ScrollbarComponent>(entity)){
        ret.push_back(ComponentType::ScrollbarComponent);
    }
    if (registry->findComponent<ScrollViewComponent>(entity)){
        ret.push_back(ComponentType::ScrollViewComponent);
    }
    if (registry->findComponent<SkinComponent>(entity)){
        ret.push_back(ComponentType::SkinComponent);
    }
    if (registry->findComponent<SkyComponent>(entity)){
        ret.push_back(ComponentType::SkyComponent);
    }
    if (registry->findComponent<SpriteAnimationComponent>(entity)){
        ret.push_back(ComponentType::SpriteAnimationComponent);
    }
    if (registry->findComponent<SpriteComponent>(entity)){
        ret.push_back(ComponentType::SpriteComponent);
    }
    if (registry->findComponent<TerrainComponent>(entity)){
        ret.push_back(ComponentType::TerrainComponent);
    }
    if (registry->findComponent<TextComponent>(entity)){
        ret.push_back(ComponentType::TextComponent);
    }
    if (registry->findComponent<TextEditComponent>(entity)){
        ret.push_back(ComponentType::TextEditComponent);
    }
    if (registry->findComponent<TilemapComponent>(entity)){
        ret.push_back(ComponentType::TilemapComponent);
    }
    if (registry->findComponent<TimedActionComponent>(entity)){
        ret.push_back(ComponentType::TimedActionComponent);
    }
    if (registry->findComponent<Transform>(entity)){
        ret.push_back(ComponentType::Transform);
    }
    if (registry->findComponent<TranslateTracksComponent>(entity)){
        ret.push_back(ComponentType::TranslateTracksComponent);
    }
    if (registry->findComponent<UIComponent>(entity)){
        ret.push_back(ComponentType::UIComponent);
    }
    if (registry->findComponent<UIContainerComponent>(entity)){
        ret.push_back(ComponentType::UIContainerComponent);
    }
    if (registry->findComponent<UILayoutComponent>(entity)){
        ret.push_back(ComponentType::UILayoutComponent);
    }

    return ret;
}

std::map<std::string, editor::PropertyData> editor::Catalog::findEntityProperties(EntityRegistry* registry, Entity entity, ComponentType component){
    std::map<std::string, PropertyData> ps;
    tryEnumerateEntityProperties(registry, entity, component, ps);
    return ps;
}

uint64_t editor::Catalog::getChangedUpdateFlags(ComponentType compType, void* oldComp, void* newComp) {
    if (!oldComp || !newComp) return 0;

    uint64_t flags = 0;

    auto oldProps = Catalog::getProperties(compType, oldComp);
    auto newProps = Catalog::getProperties(compType, newComp);

    for (auto& [name, newProp] : newProps) {
        auto it = oldProps.find(name);
        if (it == oldProps.end()) continue;

        PropertyData& oldProp = it->second;
        if (!oldProp.ref || !newProp.ref) continue;

        // A script property can change type between the two, the casts below would read
        // the old value as the new type
        if (oldProp.type != newProp.type) {
            flags |= newProp.updateFlags;
            continue;
        }

        bool changed = false;
        switch (newProp.type) {
            case PropertyType::Bool:
                changed = *static_cast<bool*>(oldProp.ref) != *static_cast<bool*>(newProp.ref);
                break;
            case PropertyType::Float:
                changed = *static_cast<float*>(oldProp.ref) != *static_cast<float*>(newProp.ref);
                break;
            case PropertyType::Double:
                changed = *static_cast<double*>(oldProp.ref) != *static_cast<double*>(newProp.ref);
                break;
            case PropertyType::Int:
                changed = *static_cast<int*>(oldProp.ref) != *static_cast<int*>(newProp.ref);
                break;
            case PropertyType::UInt:
                changed = *static_cast<unsigned int*>(oldProp.ref) != *static_cast<unsigned int*>(newProp.ref);
                break;
            case PropertyType::UInt16:
                changed = *static_cast<uint16_t*>(oldProp.ref) != *static_cast<uint16_t*>(newProp.ref);
                break;
            case PropertyType::String:
                changed = *static_cast<std::string*>(oldProp.ref) != *static_cast<std::string*>(newProp.ref);
                break;
            case PropertyType::Font:
                changed = *static_cast<FontArray*>(oldProp.ref) != *static_cast<FontArray*>(newProp.ref);
                break;
            case PropertyType::Vector2:
                changed = *static_cast<Vector2*>(oldProp.ref) != *static_cast<Vector2*>(newProp.ref);
                break;
            case PropertyType::Vector3:
                changed = *static_cast<Vector3*>(oldProp.ref) != *static_cast<Vector3*>(newProp.ref);
                break;
            case PropertyType::Vector4:
                changed = *static_cast<Vector4*>(oldProp.ref) != *static_cast<Vector4*>(newProp.ref);
                break;
            case PropertyType::Quat:
                changed = *static_cast<Quaternion*>(oldProp.ref) != *static_cast<Quaternion*>(newProp.ref);
                break;
            case PropertyType::Enum:
                changed = *static_cast<int*>(oldProp.ref) != *static_cast<int*>(newProp.ref);
                break;
            case PropertyType::Ease:
                changed = *static_cast<Ease*>(oldProp.ref) != *static_cast<Ease*>(newProp.ref);
                break;
            case PropertyType::Texture:
                changed = *static_cast<Texture*>(oldProp.ref) != *static_cast<Texture*>(newProp.ref);
                break;
            case PropertyType::Material:
                changed = *static_cast<Material*>(oldProp.ref) != *static_cast<Material*>(newProp.ref);
                break;
            case PropertyType::Entity:
                changed = *static_cast<Entity*>(oldProp.ref) != *static_cast<Entity*>(newProp.ref);
                break;
            case PropertyType::EntityReference:
                changed = static_cast<EntityReference*>(oldProp.ref)->entity != static_cast<EntityReference*>(newProp.ref)->entity ||
                          static_cast<EntityReference*>(oldProp.ref)->sceneId != static_cast<EntityReference*>(newProp.ref)->sceneId;
                break;
            case PropertyType::Custom:
                // Terrain enumerates each element below its container. The container
                // itself only needs to catch added or removed elements.
                if (compType == ComponentType::TerrainComponent) {
                    const auto& before = *static_cast<TerrainComponent*>(oldComp);
                    const auto& after = *static_cast<TerrainComponent*>(newComp);
                    if (name == "ranges") changed = before.ranges.size() != after.ranges.size();
                    else if (name == "blendMaps") changed = before.blendMaps.size() != after.blendMaps.size();
                    else if (name == "surfaceLayers") changed = before.surfaceLayers.size() != after.surfaceLayers.size();
                    else if (name == "foliageLayers") changed = before.foliageLayers.size() != after.foliageLayers.size();
                    else changed = true;
                    break;
                }
                // Conservative: assume changed for complex types
                changed = true;
                break;
        }

        if (changed) {
            flags |= newProp.updateFlags;
        }
    }

    return flags;
}

uint64_t editor::Catalog::getComponentStructuralUpdateFlags(ComponentType compType) {
    switch (compType) {
        case ComponentType::LightComponent:
        // adding/removing a 2D light toggles the USE_LIGHT2D shader variant
        case ComponentType::Light2DComponent:
        case ComponentType::FogComponent:
        // adding/removing a mirror toggles the inverted-culling pipeline baked
        // into meshes, so they must reload
        case ComponentType::MirrorComponent:
        case ComponentType::ReflectionProbeComponent:
            return UpdateFlags_Scene_Mesh_Reload;
        default:
            return UpdateFlags_None;
    }
}

uint32_t* editor::Catalog::getSubmeshOverrideMask(EntityRegistry* registry, Entity entity, ComponentType component, const std::string& propertyName, uint32_t& propertyFields) {
    if (component != ComponentType::MeshComponent) {
        return nullptr;
    }

    size_t submeshIndex = 0;
    if (!parseSubmeshOverrideProperty(propertyName, submeshIndex, propertyFields)) {
        return nullptr;
    }

    MeshComponent* mesh = registry->findComponent<MeshComponent>(entity);
    if (!mesh || submeshIndex >= mesh->numSubmeshes) {
        return nullptr;
    }

    return &mesh->submeshes[submeshIndex].overrideFields;
}

bool editor::Catalog::isCustomShaderBuildFailed(Scene* scene, Entity entity, ComponentType component) {
    // a failed shader reloads on the built-in, which registers no custom id; a pending
    // reload still carries the previous id
    auto failed = [scene](const std::string& shader, ShaderType shaderType, bool loaded, bool needReload, uint16_t customShaderId) {
        const std::string& effective = shader.empty() ? scene->getDefaultCustomShader(shaderType) : shader;
        return !effective.empty() && loaded && !needReload && customShaderId == 0;
    };

    switch (component) {
        case ComponentType::MeshComponent:
            // a model root is drawn by its parts
            if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
                const bool terrain = scene->findComponent<TerrainComponent>(entity);
                for (unsigned int i = 0; i < mesh->numSubmeshes; i++) {
                    const std::string& shader = mesh->submeshes[i].material.shader;
                    // a terrain takes no scene default
                    if (terrain && shader.empty())
                        continue;
                    if (failed(shader, ShaderType::MESH, mesh->loaded, mesh->needReload, mesh->submeshes[i].customShaderId))
                        return true;
                }
            }
            break;
        case ComponentType::UIComponent:
            if (UIComponent* ui = scene->findComponent<UIComponent>(entity))
                return failed(ui->shader, ShaderType::UI, ui->loaded, ui->needReload, ui->customShaderId);
            break;
        case ComponentType::PointsComponent:
            if (PointsComponent* points = scene->findComponent<PointsComponent>(entity))
                return failed(points->shader, ShaderType::POINTS, points->loaded, points->needReload, points->customShaderId);
            break;
        case ComponentType::LinesComponent:
            if (LinesComponent* lines = scene->findComponent<LinesComponent>(entity))
                return failed(lines->shader, ShaderType::LINES, lines->loaded, lines->needReload, lines->customShaderId);
            break;
        case ComponentType::SkyComponent:
            if (SkyComponent* sky = scene->findComponent<SkyComponent>(entity))
                return failed(sky->shader, ShaderType::SKYBOX, sky->loaded, sky->needReload, sky->customShaderId);
            break;
        case ComponentType::WaterComponent:
            if (WaterComponent* water = scene->findComponent<WaterComponent>(entity))
                return failed(water->shader, ShaderType::WATER, water->loaded, water->needReload, water->customShaderId);
            break;
        default:
            break;
    }

    return false;
}

bool editor::Catalog::isCustomUnderwaterShaderBuildFailed(Scene* scene, Entity entity) {
    // the water's fade shader; a failed one has no custom id
    WaterComponent* water = scene->findComponent<WaterComponent>(entity);
    if (!water)
        return false;
    const std::string& shader = water->shader.empty() ? scene->getDefaultCustomShader(ShaderType::WATER) : water->shader;
    return !shader.empty() && water->underwaterLoaded && water->customUnderwaterShaderId == 0;
}

const char* editor::Catalog::getDefaultShaderUniformsProperty(ShaderType type) {
    switch (type) {
        case ShaderType::MESH:   return "default_mesh_shader_uniforms";
        case ShaderType::UI:     return "default_ui_shader_uniforms";
        case ShaderType::SKYBOX: return "default_sky_shader_uniforms";
        case ShaderType::POINTS: return "default_points_shader_uniforms";
        case ShaderType::LINES:  return "default_lines_shader_uniforms";
        case ShaderType::WATER:  return "default_water_shader_uniforms";
        default: return "";
    }
}

bool editor::Catalog::getDefaultShaderUniformsType(const std::string& propertyName, ShaderType& type) {
    for (ShaderType candidate : {ShaderType::MESH, ShaderType::UI, ShaderType::SKYBOX,
                                 ShaderType::POINTS, ShaderType::LINES, ShaderType::WATER}) {
        if (propertyName == getDefaultShaderUniformsProperty(candidate)) {
            type = candidate;
            return true;
        }
    }
    return false;
}

std::vector<editor::LayoutState> editor::Catalog::getLayouts(EntityRegistry* registry){
    std::vector<LayoutState> states;
    auto layouts = registry->getComponentArray<UILayoutComponent>();
    for (size_t i = 0; i < layouts->size(); i++){
        const Entity entity = layouts->getEntity(i);
        if (const Transform* transform = registry->findComponent<Transform>(entity)){
            states.push_back({entity, transform->position, layouts->getComponentFromIndex(i)});
        }
    }
    return states;
}

void editor::Catalog::setLayouts(EntityRegistry* registry, const std::vector<LayoutState>& states){
    for (const LayoutState& state : states){
        Transform* transform = registry->findComponent<Transform>(state.entity);
        UILayoutComponent* layout = registry->findComponent<UILayoutComponent>(state.entity);
        if (transform && layout){
            transform->position = state.position;
            transform->needUpdate = true;
            *layout = state.layout;
            layout->needUpdateSizes = true;
        }
    }
}

void editor::Catalog::syncScriptProperty(EntityRegistry* registry, Entity entity, const std::string& propertyName){
    ScriptComponent* component = registry->findComponent<ScriptComponent>(entity);
    size_t pos = 8;
    size_t index = 0;
    if (!component || propertyName.compare(0, pos, "scripts[") != 0 || !parseIndex(propertyName, pos, index) || index >= component->scripts.size()){
        return;
    }

    const std::string name = propertyName.substr(propertyName.find('.', pos) + 1);
    for (ScriptProperty& prop : component->scripts[index].properties){
        if (prop.name == name){
            prop.syncToMember();
        }
    }
}

void editor::Catalog::updateSpriteBatch(EntityRegistry* registry, Entity entity){
    if (SpriteComponent* sprite = registry->findComponent<SpriteComponent>(entity)){
        sprite->needUpdateBatch = true;
    }
}

void editor::Catalog::updateSpriteBatches(EntityRegistry* registry){
    auto sprites = registry->getComponentArray<SpriteComponent>();
    for (int i = 0; i < sprites->size(); i++){
        sprites->getComponentFromIndex(i).needUpdateBatch = true;
    }
}

void editor::Catalog::updateEntity(EntityRegistry* registry, Entity entity, uint64_t updateFlags){
    // any edit may change a sprite's mesh
    updateSpriteBatch(registry, entity);
    if (updateFlags & UpdateFlags_Transform){
        if (Transform* transform = registry->findComponent<Transform>(entity)){
            transform->needUpdate = true;
        }
    }
    if (updateFlags & UpdateFlags_Camera){
        if (CameraComponent* camera = registry->findComponent<CameraComponent>(entity)){
            camera->needUpdate = true;
        }
    }
    if (updateFlags & UpdateFlags_Scene_Mesh_Reload){
        auto meshes = registry->getComponentArray<MeshComponent>();
        for (int i = 0; i < meshes->size(); i++) {
            MeshComponent& mesh = meshes->getComponentFromIndex(i);
            mesh.needReload = true;
        }
        updateSpriteBatches(registry);
    }
    if (updateFlags & (UpdateFlags_Mesh_Reload | UpdateFlags_Mesh_Texture)){
        if (MeshComponent* mesh = registry->findComponent<MeshComponent>(entity)){
            if (updateFlags & UpdateFlags_Mesh_Reload)
                mesh->needReload = true;
            if (updateFlags & UpdateFlags_Mesh_Texture){
                for (unsigned int i = 0; i < mesh->numSubmeshes; i++)
                    mesh->submeshes[i].needUpdateTexture = true;
            }
        }
        if (updateFlags & UpdateFlags_Mesh_Reload){
            if (MeshPolygonComponent* meshPolygon = registry->findComponent<MeshPolygonComponent>(entity)){
                meshPolygon->needUpdatePolygon = true;
            }
        }
    }
    if (updateFlags & (UpdateFlags_LightShadowMap | UpdateFlags_LightShadowCamera)){
        if (LightComponent* light = registry->findComponent<LightComponent>(entity)){
            if (updateFlags & UpdateFlags_LightShadowMap)
                light->needUpdateShadowMap = true;
            if (updateFlags & UpdateFlags_LightShadowCamera)
                light->needUpdateShadowCamera = true;
        }
    }
    if (updateFlags & (UpdateFlags_UI_Reload | UpdateFlags_UI_Texture)){
        if (UIComponent* ui = registry->findComponent<UIComponent>(entity)){
            if (updateFlags & UpdateFlags_UI_Reload)
                ui->needReload = true;
            if (updateFlags & UpdateFlags_UI_Texture)
                ui->needUpdateTexture = true;
        }
        if (PolygonComponent* polygon = registry->findComponent<PolygonComponent>(entity)){
            if (updateFlags & UpdateFlags_UI_Reload)
                polygon->needUpdatePolygon = true;
        }
    }
    if (updateFlags & UpdateFlags_Image_Patches){
        if (ImageComponent* image = registry->findComponent<ImageComponent>(entity)){
            image->needUpdatePatches = true;
        }
        // both stand inside the margins
        if (PanelComponent* panel = registry->findComponent<PanelComponent>(entity)){
            panel->needUpdatePanel = true;
        }
        if (TextEditComponent* textedit = registry->findComponent<TextEditComponent>(entity)){
            textedit->needUpdateTextEdit = true;
        }
    }
    if (updateFlags & UpdateFlags_Button){
        if (ButtonComponent* button = registry->findComponent<ButtonComponent>(entity)){
            button->needUpdateButton = true;
        }
    }
    if (updateFlags & UpdateFlags_Progressbar){
        if (ProgressbarComponent* progressbar = registry->findComponent<ProgressbarComponent>(entity)){
            progressbar->needUpdateProgressbar = true;
        }
    }
    if (updateFlags & UpdateFlags_Scrollbar){
        if (ScrollbarComponent* scrollbar = registry->findComponent<ScrollbarComponent>(entity)){
            scrollbar->needUpdateScrollbar = true;
        }
    }
    if (updateFlags & (UpdateFlags_Layout_Sizes | UpdateFlags_Layout_Anchors)){
        // May be requested even if not have UILayoutComponent
        if (UILayoutComponent* layout = registry->findComponent<UILayoutComponent>(entity)){
            if (updateFlags & UpdateFlags_Layout_Sizes)
                layout->needUpdateSizes = true;
            if ((updateFlags & UpdateFlags_Layout_Anchors) && layout->usingAnchors)
                layout->needUpdateAnchorOffsets = true;
        }
    }
    if (updateFlags & (UpdateFlags_Sky | UpdateFlags_Sky_Texture)){
        if (SkyComponent* sky = registry->findComponent<SkyComponent>(entity)){
            if (updateFlags & UpdateFlags_Sky_Texture)
                sky->needUpdateTexture = true;
            if (updateFlags & UpdateFlags_Sky)
                sky->needUpdateSky = true;
        }
    }
    if (updateFlags & UpdateFlags_Reflection_Probe_Capture){
        if (ReflectionProbeComponent* probe = registry->findComponent<ReflectionProbeComponent>(entity)){
            probe->needUpdate = true;
            probe->captureRevision++;
        }
    }
    if (updateFlags & UpdateFlags_Reflection_Probe_Recapture_All){
        auto probes = registry->getComponentArray<ReflectionProbeComponent>();
        for (int i = 0; i < probes->size(); i++) {
            ReflectionProbeComponent& probe = probes->getComponentFromIndex(i);
            probe.needUpdate = true;
            probe.captureRevision++;
        }
    }
    if (updateFlags & UpdateFlags_Shader_Reload){
        // Shader file assignment/reset: reload whichever renderable the entity has
        // so it re-fetches its (possibly custom) shader from the pool.
        if (MeshComponent* m = registry->findComponent<MeshComponent>(entity)) m->needReload = true;
        if (UIComponent* u = registry->findComponent<UIComponent>(entity)) u->needReload = true;
        if (PointsComponent* p = registry->findComponent<PointsComponent>(entity)) p->needReload = true;
        if (LinesComponent* l = registry->findComponent<LinesComponent>(entity)) l->needReload = true;
        if (SkyComponent* s = registry->findComponent<SkyComponent>(entity)) s->needReload = true;
        if (WaterComponent* w = registry->findComponent<WaterComponent>(entity)) w->needReload = true;
    }
    if (updateFlags & UpdateFlags_Shader_Uniforms){
        if (MeshComponent* m = registry->findComponent<MeshComponent>(entity)) m->needUpdateShaderUniforms = true;
        if (UIComponent* u = registry->findComponent<UIComponent>(entity)) u->needUpdateShaderUniforms = true;
        if (PointsComponent* p = registry->findComponent<PointsComponent>(entity)) p->needUpdateShaderUniforms = true;
        if (LinesComponent* l = registry->findComponent<LinesComponent>(entity)) l->needUpdateShaderUniforms = true;
        if (SkyComponent* s = registry->findComponent<SkyComponent>(entity)) s->needUpdateShaderUniforms = true;
        if (WaterComponent* w = registry->findComponent<WaterComponent>(entity)) w->needUpdateShaderUniforms = true;
    }
    if (updateFlags & (UpdateFlags_Water | UpdateFlags_Water_Texture)){
        if (WaterComponent* water = registry->findComponent<WaterComponent>(entity)){
            if (updateFlags & UpdateFlags_Water)
                water->needReload = true;
            if (updateFlags & UpdateFlags_Water_Texture)
                water->needUpdateTexture = true;
        }
    }
    if (updateFlags & UpdateFlags_Sprite){
        if (SpriteComponent* sprite = registry->findComponent<SpriteComponent>(entity)){
            sprite->needUpdateSprite = true;
        }
        if (ActionComponent* action = registry->findComponent<ActionComponent>(entity)){
            if (action->target != NULL_ENTITY){
                if (SpriteComponent* targetSprite = registry->findComponent<SpriteComponent>(action->target)){
                    targetSprite->needUpdateSprite = true;
                }
            }
        }
    }
    if (updateFlags & (UpdateFlags_Text | UpdateFlags_Text_Atlas)){
        if (TextComponent* text = registry->findComponent<TextComponent>(entity)){
            if (updateFlags & UpdateFlags_Text)
                text->needUpdateText = true;
            if (updateFlags & UpdateFlags_Text_Atlas)
                text->needReloadAtlas = true;
        }
    }
    if (updateFlags & UpdateFlags_Body2D){
        if (Body2DComponent* body = registry->findComponent<Body2DComponent>(entity)){
            body->needReloadBody = true;
            body->needUpdateShapes = true;
        }
    }
    if (updateFlags & UpdateFlags_Body2D_Shapes){
        if (Body2DComponent* body = registry->findComponent<Body2DComponent>(entity)){
            body->needUpdateShapes = true;
        }
    }
    if (updateFlags & UpdateFlags_Body3D){
        if (Body3DComponent* body = registry->findComponent<Body3DComponent>(entity)){
            body->needReloadBody = true;
            body->needUpdateShapes = true;
        }
    }
    if (updateFlags & UpdateFlags_Joint2D){
        if (Joint2DComponent* joint = registry->findComponent<Joint2DComponent>(entity)){
            joint->needUpdateJoint = true;
        }
    }
    if (updateFlags & UpdateFlags_Joint2D_Motor){
        if (Joint2DComponent* joint = registry->findComponent<Joint2DComponent>(entity)){
            joint->needUpdateMotor = true;
        }
    }
    if (updateFlags & UpdateFlags_Joint3D){
        if (Joint3DComponent* joint = registry->findComponent<Joint3DComponent>(entity)){
            joint->needUpdateJoint = true;
        }
    }
    if (updateFlags & UpdateFlags_Joint3D_Motor){
        if (Joint3DComponent* joint = registry->findComponent<Joint3DComponent>(entity)){
            joint->needUpdateMotor = true;
        }
    }
    if (updateFlags & UpdateFlags_Character3D){
        if (Character3DComponent* character = registry->findComponent<Character3DComponent>(entity)){
            character->needReloadCharacter = true;
        }
    }
    if (updateFlags & UpdateFlags_SoftBody3D){
        if (SoftBody3DComponent* softBody = registry->findComponent<SoftBody3DComponent>(entity)){
            softBody->needReloadSoftBody = true;
        }
    }
    if (updateFlags & (UpdateFlags_Ragdoll3D | UpdateFlags_Ragdoll3D_Mode)){
        if (Ragdoll3DComponent* ragdoll = registry->findComponent<Ragdoll3DComponent>(entity)){
            if (updateFlags & UpdateFlags_Ragdoll3D)
                ragdoll->needReloadRagdoll = true;
            if (updateFlags & UpdateFlags_Ragdoll3D_Mode)
                ragdoll->needUpdateMode = true;
        }
    }
    if (updateFlags & (UpdateFlags_Ragdoll2D | UpdateFlags_Ragdoll2D_Mode)){
        if (Ragdoll2DComponent* ragdoll = registry->findComponent<Ragdoll2DComponent>(entity)){
            if (updateFlags & UpdateFlags_Ragdoll2D)
                ragdoll->needReloadRagdoll = true;
            if (updateFlags & UpdateFlags_Ragdoll2D_Mode)
                ragdoll->needUpdateMode = true;
        }
    }
    if (updateFlags & UpdateFlags_Skin2D){
        if (Skin2DComponent* skin = registry->findComponent<Skin2DComponent>(entity)){
            skin->needUpdateSkin = true;
        }
        // a new rest pose moves every polygon bound to the bone
        if (registry->findComponent<Bone2DComponent>(entity)){
            auto skins = registry->getComponentArray<Skin2DComponent>();
            for (int i = 0; i < skins->size(); i++){
                skins->getComponentFromIndex(i).needUpdatePose = true;
            }
        }
    }
    if (updateFlags & UpdateFlags_Model){
        if (ModelComponent* model = registry->findComponent<ModelComponent>(entity)){
            model->needUpdateModel = true;
        }
    }
    if (updateFlags & UpdateFlags_Tilemap){
        if (TilemapComponent* tilemap = registry->findComponent<TilemapComponent>(entity)){
            tilemap->needUpdateTilemap = true;
        }
    }
    if (updateFlags & (UpdateFlags_Terrain | UpdateFlags_Terrain_Texture | UpdateFlags_Terrain_Foliage)){
        if (TerrainComponent* terrain = registry->findComponent<TerrainComponent>(entity)){
            if (updateFlags & UpdateFlags_Terrain)
                terrain->needUpdateTerrain = true;
            if (updateFlags & UpdateFlags_Terrain_Texture)
                terrain->needUpdateTexture = true;
            if (updateFlags & UpdateFlags_Terrain_Foliage)
                terrain->needUpdateFoliage = true;
        }
    }
    if (updateFlags & UpdateFlags_Instanced_Mesh){
        if (InstancedMeshComponent* instmesh = registry->findComponent<InstancedMeshComponent>(entity)){
            instmesh->needUpdateInstances = true;
        }
    }
    if (updateFlags & (UpdateFlags_Points | UpdateFlags_Points_Texture)){
        if (PointsComponent* pts = registry->findComponent<PointsComponent>(entity)){
            if (updateFlags & UpdateFlags_Points)
                pts->needUpdate = true;
            if (updateFlags & UpdateFlags_Points_Texture)
                pts->needUpdateTexture = true;
        }
    }
    if (updateFlags & (UpdateFlags_Lines | UpdateFlags_Lines_Reload)){
        if (LinesComponent* lines = registry->findComponent<LinesComponent>(entity)){
            bool needsLargerBuffer = lines->lines.size() > lines->maxLines;
            if (needsLargerBuffer){
                lines->maxLines = static_cast<unsigned int>(lines->lines.size());
            }

            if ((updateFlags & UpdateFlags_Lines_Reload) || needsLargerBuffer){
                lines->needReload = true;
            }else{
                lines->needUpdateBuffer = true;
            }
        }
    }
    if (updateFlags & UpdateFlags_Sound){
        if (SoundComponent* audio = registry->findComponent<SoundComponent>(entity)){
            audio->needUpdate = true;
        }
    }
}

// Decoded over the target as Stream::decodeComponents does, so the GPU or physics handles it
// holds are released by the reload its update flags ask for, instead of being overwritten
template<typename T>
static void decodeOverTarget(EntityRegistry* registry, Entity entity, editor::ComponentType compType,
                             T (*decode)(const YAML::Node&, const T*), const YAML::Node& encoded, uint64_t reloadFlags = 0) {
    T& target = registry->getComponent<T>(entity);
    T component = decode(encoded, &target);
    uint64_t flags = editor::Catalog::getChangedUpdateFlags(compType, &target, &component) | reloadFlags;
    target = component;
    editor::Catalog::updateEntity(registry, entity, flags);
}

void editor::Catalog::copyComponent(EntityRegistry* sourceRegistry, Entity sourceEntity,
                                   EntityRegistry* targetRegistry, Entity targetEntity,
                                   ComponentType compType) {

    switch (compType) {
        case ComponentType::Transform: {
            Entity parent = targetRegistry->getComponent<Transform>(targetEntity).parent;
            YAML::Node encoded = Stream::encodeTransform(sourceRegistry->getComponent<Transform>(sourceEntity));
            targetRegistry->getComponent<Transform>(targetEntity) = Stream::decodeTransform(encoded);
            targetRegistry->getComponent<Transform>(targetEntity).parent = parent; // not need to re-order because it is same parent
            break;
        }

        case ComponentType::MeshComponent: {
            // Encoded as a save does, so geometry built from a model or another component
            // stays the target's own
            Signature signature = sourceRegistry->getSignature(sourceEntity);
            bool model = Stream::isModelBackedMesh(sourceEntity, sourceRegistry, signature);
            bool generated = model || Stream::isGeneratedMesh(sourceRegistry, signature);
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeMeshComponent,
                Stream::encodeMeshComponent(sourceRegistry->getComponent<MeshComponent>(sourceEntity), !generated, !model), UpdateFlags_Mesh_Reload);
            // The model builds its submeshes again, with the overrides just copied
            ModelComponent* targetModel = targetRegistry->findComponent<ModelComponent>(targetEntity);
            if (model && targetModel) {
                targetModel->loadedFilename.clear();
                targetModel->needUpdateModel = true;
            }
            break;
        }

        case ComponentType::UIComponent: {
            Signature signature = sourceRegistry->getSignature(sourceEntity);
            bool generated = Stream::isGeneratedUI(sourceRegistry, signature);
            bool text = signature.test(sourceRegistry->getComponentId<TextComponent>());
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeUIComponent,
                Stream::encodeUIComponent(sourceRegistry->getComponent<UIComponent>(sourceEntity), !generated, text), UpdateFlags_UI_Reload);
            break;
        }

        case ComponentType::ButtonComponent: {
            YAML::Node encoded = Stream::encodeButtonComponent(sourceRegistry->getComponent<ButtonComponent>(sourceEntity));
            targetRegistry->getComponent<ButtonComponent>(targetEntity) = Stream::decodeButtonComponent(encoded);
            break;
        }

        case ComponentType::ScrollbarComponent: {
            YAML::Node encoded = Stream::encodeScrollbarComponent(sourceRegistry->getComponent<ScrollbarComponent>(sourceEntity));
            targetRegistry->getComponent<ScrollbarComponent>(targetEntity) = Stream::decodeScrollbarComponent(encoded);
            break;
        }

        case ComponentType::ScrollViewComponent: {
            YAML::Node encoded = Stream::encodeScrollViewComponent(sourceRegistry->getComponent<ScrollViewComponent>(sourceEntity));
            targetRegistry->getComponent<ScrollViewComponent>(targetEntity) = Stream::decodeScrollViewComponent(encoded);
            break;
        }

        case ComponentType::ProgressbarComponent: {
            YAML::Node encoded = Stream::encodeProgressbarComponent(sourceRegistry->getComponent<ProgressbarComponent>(sourceEntity));
            targetRegistry->getComponent<ProgressbarComponent>(targetEntity) = Stream::decodeProgressbarComponent(encoded);
            break;
        }

        case ComponentType::TextEditComponent: {
            YAML::Node encoded = Stream::encodeTextEditComponent(sourceRegistry->getComponent<TextEditComponent>(sourceEntity));
            targetRegistry->getComponent<TextEditComponent>(targetEntity) = Stream::decodeTextEditComponent(encoded);
            break;
        }

        case ComponentType::PanelComponent: {
            YAML::Node encoded = Stream::encodePanelComponent(sourceRegistry->getComponent<PanelComponent>(sourceEntity));
            targetRegistry->getComponent<PanelComponent>(targetEntity) = Stream::decodePanelComponent(encoded);
            break;
        }

        case ComponentType::BundleComponent: {
            YAML::Node encoded = Stream::encodeBundleComponent(sourceRegistry->getComponent<BundleComponent>(sourceEntity));
            targetRegistry->getComponent<BundleComponent>(targetEntity) = Stream::decodeBundleComponent(encoded);
            break;
        }

        case ComponentType::UILayoutComponent: {
            YAML::Node encoded = Stream::encodeUILayoutComponent(sourceRegistry->getComponent<UILayoutComponent>(sourceEntity));
            targetRegistry->getComponent<UILayoutComponent>(targetEntity) = Stream::decodeUILayoutComponent(encoded);
            break;
        }

        case ComponentType::UIContainerComponent: {
            YAML::Node encoded = Stream::encodeUIContainerComponent(sourceRegistry->getComponent<UIContainerComponent>(sourceEntity));
            targetRegistry->getComponent<UIContainerComponent>(targetEntity) = Stream::decodeUIContainerComponent(encoded);
            break;
        }

        case ComponentType::ImageComponent: {
            YAML::Node encoded = Stream::encodeImageComponent(sourceRegistry->getComponent<ImageComponent>(sourceEntity));
            targetRegistry->getComponent<ImageComponent>(targetEntity) = Stream::decodeImageComponent(encoded);
            break;
        }

        case ComponentType::TextComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeTextComponent,
                Stream::encodeTextComponent(sourceRegistry->getComponent<TextComponent>(sourceEntity)));
            break;

        case ComponentType::SpriteComponent: {
            YAML::Node encoded = Stream::encodeSpriteComponent(sourceRegistry->getComponent<SpriteComponent>(sourceEntity));
            targetRegistry->getComponent<SpriteComponent>(targetEntity) = Stream::decodeSpriteComponent(encoded);
            break;
        }

        case ComponentType::TilemapComponent: {
            YAML::Node encoded = Stream::encodeTilemapComponent(sourceRegistry->getComponent<TilemapComponent>(sourceEntity));
            targetRegistry->getComponent<TilemapComponent>(targetEntity) = Stream::decodeTilemapComponent(encoded);
            break;
        }

        case ComponentType::TerrainComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeTerrainComponent,
                Stream::encodeTerrainComponent(sourceRegistry->getComponent<TerrainComponent>(sourceEntity)));
            break;

        case ComponentType::LightComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeLightComponent,
                Stream::encodeLightComponent(sourceRegistry->getComponent<LightComponent>(sourceEntity)));
            break;

        case ComponentType::LinesComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeLinesComponent,
                Stream::encodeLinesComponent(sourceRegistry->getComponent<LinesComponent>(sourceEntity)));
            break;

        case ComponentType::PolygonComponent: {
            YAML::Node encoded = Stream::encodePolygonComponent(sourceRegistry->getComponent<PolygonComponent>(sourceEntity));
            targetRegistry->getComponent<PolygonComponent>(targetEntity) = Stream::decodePolygonComponent(encoded);
            break;
        }

        case ComponentType::MeshPolygonComponent: {
            YAML::Node encoded = Stream::encodeMeshPolygonComponent(sourceRegistry->getComponent<MeshPolygonComponent>(sourceEntity));
            targetRegistry->getComponent<MeshPolygonComponent>(targetEntity) = Stream::decodeMeshPolygonComponent(encoded);
            break;
        }

        case ComponentType::FogComponent: {
            YAML::Node encoded = Stream::encodeFogComponent(sourceRegistry->getComponent<FogComponent>(sourceEntity));
            targetRegistry->getComponent<FogComponent>(targetEntity) = Stream::decodeFogComponent(encoded);
            break;
        }

        case ComponentType::MirrorComponent: {
            YAML::Node encoded = Stream::encodeMirrorComponent(sourceRegistry->getComponent<MirrorComponent>(sourceEntity));
            targetRegistry->getComponent<MirrorComponent>(targetEntity) = Stream::decodeMirrorComponent(encoded);
            break;
        }
        case ComponentType::NetworkComponent: {
            YAML::Node encoded = Stream::encodeNetworkComponent(sourceRegistry->getComponent<NetworkComponent>(sourceEntity));
            targetRegistry->getComponent<NetworkComponent>(targetEntity) = Stream::decodeNetworkComponent(encoded);
            break;
        }

        case ComponentType::ReflectionProbeComponent: {
            YAML::Node encoded = Stream::encodeReflectionProbeComponent(sourceRegistry->getComponent<ReflectionProbeComponent>(sourceEntity));
            targetRegistry->getComponent<ReflectionProbeComponent>(targetEntity) = Stream::decodeReflectionProbeComponent(encoded);
            break;
        }

        case ComponentType::Light2DComponent: {
            YAML::Node encoded = Stream::encodeLight2DComponent(sourceRegistry->getComponent<Light2DComponent>(sourceEntity));
            targetRegistry->getComponent<Light2DComponent>(targetEntity) = Stream::decodeLight2DComponent(encoded);
            break;
        }

        case ComponentType::Occluder2DComponent: {
            YAML::Node encoded = Stream::encodeOccluder2DComponent(sourceRegistry->getComponent<Occluder2DComponent>(sourceEntity));
            targetRegistry->getComponent<Occluder2DComponent>(targetEntity) = Stream::decodeOccluder2DComponent(encoded);
            break;
        }

        case ComponentType::CameraComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeCameraComponent,
                Stream::encodeCameraComponent(sourceRegistry->getComponent<CameraComponent>(sourceEntity)));
            break;

        case ComponentType::SoundComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeSoundComponent,
                Stream::encodeSoundComponent(sourceRegistry->getComponent<SoundComponent>(sourceEntity)));
            break;

        case ComponentType::SkyComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeSkyComponent,
                Stream::encodeSkyComponent(sourceRegistry->getComponent<SkyComponent>(sourceEntity)));
            break;

        case ComponentType::WaterComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeWaterComponent,
                Stream::encodeWaterComponent(sourceRegistry->getComponent<WaterComponent>(sourceEntity)));
            break;

        case ComponentType::WaterExclusionComponent: {
            YAML::Node encoded = Stream::encodeWaterExclusionComponent(sourceRegistry->getComponent<WaterExclusionComponent>(sourceEntity));
            targetRegistry->getComponent<WaterExclusionComponent>(targetEntity) = Stream::decodeWaterExclusionComponent(encoded);
            break;
        }

        case ComponentType::ScriptComponent: {
            YAML::Node encoded = Stream::encodeScriptComponent(sourceRegistry->getComponent<ScriptComponent>(sourceEntity));
            targetRegistry->getComponent<ScriptComponent>(targetEntity) = Stream::decodeScriptComponent(encoded);
            break;
        }

        case ComponentType::Joint2DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeJoint2DComponent,
                Stream::encodeJoint2DComponent(sourceRegistry->getComponent<Joint2DComponent>(sourceEntity)));
            break;

        case ComponentType::Joint3DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeJoint3DComponent,
                Stream::encodeJoint3DComponent(sourceRegistry->getComponent<Joint3DComponent>(sourceEntity)));
            break;

        case ComponentType::Character3DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeCharacter3DComponent,
                Stream::encodeCharacter3DComponent(sourceRegistry->getComponent<Character3DComponent>(sourceEntity)));
            break;

        case ComponentType::Character2DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeCharacter2DComponent,
                Stream::encodeCharacter2DComponent(sourceRegistry->getComponent<Character2DComponent>(sourceEntity)));
            break;

        case ComponentType::SoftBody3DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeSoftBody3DComponent,
                Stream::encodeSoftBody3DComponent(sourceRegistry->getComponent<SoftBody3DComponent>(sourceEntity)));
            break;

        case ComponentType::Ragdoll3DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeRagdoll3DComponent,
                Stream::encodeRagdoll3DComponent(sourceRegistry->getComponent<Ragdoll3DComponent>(sourceEntity)));
            break;

        case ComponentType::Vehicle3DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeVehicle3DComponent,
                Stream::encodeVehicle3DComponent(sourceRegistry->getComponent<Vehicle3DComponent>(sourceEntity)));
            break;

        case ComponentType::Bone2DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeBone2DComponent,
                Stream::encodeBone2DComponent(sourceRegistry->getComponent<Bone2DComponent>(sourceEntity)));
            break;

        case ComponentType::IK2DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeIK2DComponent,
                Stream::encodeIK2DComponent(sourceRegistry->getComponent<IK2DComponent>(sourceEntity)));
            break;

        case ComponentType::Ragdoll2DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeRagdoll2DComponent,
                Stream::encodeRagdoll2DComponent(sourceRegistry->getComponent<Ragdoll2DComponent>(sourceEntity)));
            break;

        case ComponentType::Skin2DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeSkin2DComponent,
                Stream::encodeSkin2DComponent(sourceRegistry->getComponent<Skin2DComponent>(sourceEntity)));
            break;

        case ComponentType::IK3DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeIK3DComponent,
                Stream::encodeIK3DComponent(sourceRegistry->getComponent<IK3DComponent>(sourceEntity)));
            break;

        case ComponentType::BoneComponent: {
            YAML::Node encoded = Stream::encodeBoneComponent(sourceRegistry->getComponent<BoneComponent>(sourceEntity));
            targetRegistry->getComponent<BoneComponent>(targetEntity) = Stream::decodeBoneComponent(encoded);
            break;
        }

        case ComponentType::SkinComponent:
            // over the target, which keeps its palette buffer and texture; the new pose moves its bounds
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeSkinComponent,
                Stream::encodeSkinComponent(sourceRegistry->getComponent<SkinComponent>(sourceEntity)));
            if (MeshComponent* mesh = targetRegistry->findComponent<MeshComponent>(targetEntity)) {
                mesh->needUpdateAABB = true;
            }
            break;

        case ComponentType::KeyframeTracksComponent: {
            YAML::Node encoded = Stream::encodeKeyframeTracksComponent(sourceRegistry->getComponent<KeyframeTracksComponent>(sourceEntity));
            targetRegistry->getComponent<KeyframeTracksComponent>(targetEntity) = Stream::decodeKeyframeTracksComponent(encoded);
            break;
        }

        case ComponentType::TranslateTracksComponent: {
            YAML::Node encoded = Stream::encodeTranslateTracksComponent(sourceRegistry->getComponent<TranslateTracksComponent>(sourceEntity));
            targetRegistry->getComponent<TranslateTracksComponent>(targetEntity) = Stream::decodeTranslateTracksComponent(encoded);
            break;
        }

        case ComponentType::RotateTracksComponent: {
            YAML::Node encoded = Stream::encodeRotateTracksComponent(sourceRegistry->getComponent<RotateTracksComponent>(sourceEntity));
            targetRegistry->getComponent<RotateTracksComponent>(targetEntity) = Stream::decodeRotateTracksComponent(encoded);
            break;
        }

        case ComponentType::ScaleTracksComponent: {
            YAML::Node encoded = Stream::encodeScaleTracksComponent(sourceRegistry->getComponent<ScaleTracksComponent>(sourceEntity));
            targetRegistry->getComponent<ScaleTracksComponent>(targetEntity) = Stream::decodeScaleTracksComponent(encoded);
            break;
        }

        case ComponentType::MorphTracksComponent: {
            YAML::Node encoded = Stream::encodeMorphTracksComponent(sourceRegistry->getComponent<MorphTracksComponent>(sourceEntity));
            targetRegistry->getComponent<MorphTracksComponent>(targetEntity) = Stream::decodeMorphTracksComponent(encoded);
            break;
        }

        case ComponentType::TimedActionComponent: {
            YAML::Node encoded = Stream::encodeTimedActionComponent(sourceRegistry->getComponent<TimedActionComponent>(sourceEntity));
            targetRegistry->getComponent<TimedActionComponent>(targetEntity) = Stream::decodeTimedActionComponent(encoded);
            break;
        }

        case ComponentType::PositionActionComponent: {
            YAML::Node encoded = Stream::encodePositionActionComponent(sourceRegistry->getComponent<PositionActionComponent>(sourceEntity));
            targetRegistry->getComponent<PositionActionComponent>(targetEntity) = Stream::decodePositionActionComponent(encoded);
            break;
        }

        case ComponentType::RotationActionComponent: {
            YAML::Node encoded = Stream::encodeRotationActionComponent(sourceRegistry->getComponent<RotationActionComponent>(sourceEntity));
            targetRegistry->getComponent<RotationActionComponent>(targetEntity) = Stream::decodeRotationActionComponent(encoded);
            break;
        }

        case ComponentType::ScaleActionComponent: {
            YAML::Node encoded = Stream::encodeScaleActionComponent(sourceRegistry->getComponent<ScaleActionComponent>(sourceEntity));
            targetRegistry->getComponent<ScaleActionComponent>(targetEntity) = Stream::decodeScaleActionComponent(encoded);
            break;
        }

        case ComponentType::ColorActionComponent: {
            YAML::Node encoded = Stream::encodeColorActionComponent(sourceRegistry->getComponent<ColorActionComponent>(sourceEntity));
            targetRegistry->getComponent<ColorActionComponent>(targetEntity) = Stream::decodeColorActionComponent(encoded);
            break;
        }

        case ComponentType::AlphaActionComponent: {
            YAML::Node encoded = Stream::encodeAlphaActionComponent(sourceRegistry->getComponent<AlphaActionComponent>(sourceEntity));
            targetRegistry->getComponent<AlphaActionComponent>(targetEntity) = Stream::decodeAlphaActionComponent(encoded);
            break;
        }

        case ComponentType::ParticlesComponent: {
            YAML::Node encoded = Stream::encodeParticlesComponent(sourceRegistry->getComponent<ParticlesComponent>(sourceEntity));
            targetRegistry->getComponent<ParticlesComponent>(targetEntity) = Stream::decodeParticlesComponent(encoded);
            break;
        }

        case ComponentType::ModelComponent:
            // A bundle shares only the file, each loaded copy keeps its own nodes
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeModelComponent,
                Stream::encodeModelComponent(sourceRegistry->getComponent<ModelComponent>(sourceEntity), true));
            break;

        case ComponentType::Body2DComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeBody2DComponent,
                Stream::encodeBody2DComponent(sourceRegistry->getComponent<Body2DComponent>(sourceEntity)), UpdateFlags_Body2D);
            break;

        case ComponentType::Body3DComponent: {
            Body3DComponent& target = targetRegistry->getComponent<Body3DComponent>(targetEntity);
            YAML::Node encoded = Stream::encodeBody3DComponent(sourceRegistry->getComponent<Body3DComponent>(sourceEntity));
            target = Stream::decodeBody3DComponent(encoded, &target);
            updateEntity(targetRegistry, targetEntity, UpdateFlags_Body3D);
            break;
        }

        case ComponentType::AnimationComponent: {
            YAML::Node encoded = Stream::encodeAnimationComponent(sourceRegistry->getComponent<AnimationComponent>(sourceEntity));
            targetRegistry->getComponent<AnimationComponent>(targetEntity) = Stream::decodeAnimationComponent(encoded);
            break;
        }

        case ComponentType::ActionComponent: {
            YAML::Node encoded = Stream::encodeActionComponent(sourceRegistry->getComponent<ActionComponent>(sourceEntity));
            targetRegistry->getComponent<ActionComponent>(targetEntity) = Stream::decodeActionComponent(encoded);
            break;
        }

        case ComponentType::SpriteAnimationComponent: {
            YAML::Node encoded = Stream::encodeSpriteAnimationComponent(sourceRegistry->getComponent<SpriteAnimationComponent>(sourceEntity));
            targetRegistry->getComponent<SpriteAnimationComponent>(targetEntity) = Stream::decodeSpriteAnimationComponent(encoded);
            break;
        }

        case ComponentType::PointsComponent:
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodePointsComponent,
                Stream::encodePointsComponent(sourceRegistry->getComponent<PointsComponent>(sourceEntity)));
            break;

        case ComponentType::InstancedMeshComponent:
            // Its buffer layout is set only when the component is added
            decodeOverTarget(targetRegistry, targetEntity, compType, &Stream::decodeInstancedMeshComponent,
                Stream::encodeInstancedMeshComponent(sourceRegistry->getComponent<InstancedMeshComponent>(sourceEntity)));
            break;

        default:
            printf("WARNING: Unsupported component type for copying: %s\n", getComponentName(compType).c_str());
            break;
    }
}

bool editor::Catalog::copyPropertyValue(EntityRegistry* sourceRegistry, Entity sourceEntity, 
                                       EntityRegistry* targetRegistry, Entity targetEntity, 
                                       ComponentType compType, const std::string& property) {

    // Get the property data to determine the type
    const PropertyData sourceProperty = findProperty(sourceRegistry, sourceEntity, compType, property);
    if (!sourceProperty.ref) {
        return false; // Property not found
    }

    // new elements are set before their count, so only now can they go
    static const std::set<std::string> counts = {"numShapes", "numTiles", "numTilesRect", "numFrames", "numFramesRect", "framesSize", "framesTimeSize"};
    bool whole = counts.count(property) > 0;

    PropertyType propType = whole ? PropertyType::Custom : sourceProperty.type;

    // Copy based on property type
    switch (propType) {
        case PropertyType::Bool: {
            bool* source = Catalog::getPropertyRef<bool>(sourceRegistry, sourceEntity, compType, property);
            bool* target = Catalog::getPropertyRef<bool>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Float: {
            float* source = Catalog::getPropertyRef<float>(sourceRegistry, sourceEntity, compType, property);
            float* target = Catalog::getPropertyRef<float>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Double: {
            double* source = Catalog::getPropertyRef<double>(sourceRegistry, sourceEntity, compType, property);
            double* target = Catalog::getPropertyRef<double>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Int: {
            int* source = Catalog::getPropertyRef<int>(sourceRegistry, sourceEntity, compType, property);
            int* target = Catalog::getPropertyRef<int>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::UInt: {
            unsigned int* source = Catalog::getPropertyRef<unsigned int>(sourceRegistry, sourceEntity, compType, property);
            unsigned int* target = Catalog::getPropertyRef<unsigned int>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::UInt16: {
            uint16_t* source = Catalog::getPropertyRef<uint16_t>(sourceRegistry, sourceEntity, compType, property);
            uint16_t* target = Catalog::getPropertyRef<uint16_t>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Vector2: {
            Vector2* source = Catalog::getPropertyRef<Vector2>(sourceRegistry, sourceEntity, compType, property);
            Vector2* target = Catalog::getPropertyRef<Vector2>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Vector3: {
            Vector3* source = Catalog::getPropertyRef<Vector3>(sourceRegistry, sourceEntity, compType, property);
            Vector3* target = Catalog::getPropertyRef<Vector3>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Vector4: {
            Vector4* source = Catalog::getPropertyRef<Vector4>(sourceRegistry, sourceEntity, compType, property);
            Vector4* target = Catalog::getPropertyRef<Vector4>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Quat: {
            Quaternion* source = Catalog::getPropertyRef<Quaternion>(sourceRegistry, sourceEntity, compType, property);
            Quaternion* target = Catalog::getPropertyRef<Quaternion>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::String: {
            std::string* source = Catalog::getPropertyRef<std::string>(sourceRegistry, sourceEntity, compType, property);
            std::string* target = Catalog::getPropertyRef<std::string>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Font: {
            FontArray* source = Catalog::getPropertyRef<FontArray>(sourceRegistry, sourceEntity, compType, property);
            FontArray* target = Catalog::getPropertyRef<FontArray>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Material: {
            Material* source = Catalog::getPropertyRef<Material>(sourceRegistry, sourceEntity, compType, property);
            Material* target = Catalog::getPropertyRef<Material>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Texture: {
            Texture* source = Catalog::getPropertyRef<Texture>(sourceRegistry, sourceEntity, compType, property);
            Texture* target = Catalog::getPropertyRef<Texture>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Enum: {
            int* source = Catalog::getPropertyRef<int>(sourceRegistry, sourceEntity, compType, property);
            int* target = Catalog::getPropertyRef<int>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Ease: {
            Ease* source = Catalog::getPropertyRef<Ease>(sourceRegistry, sourceEntity, compType, property);
            Ease* target = Catalog::getPropertyRef<Ease>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Entity: {
            Entity* source = Catalog::getPropertyRef<Entity>(sourceRegistry, sourceEntity, compType, property);
            Entity* target = Catalog::getPropertyRef<Entity>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::EntityReference: {
            EntityReference* source = Catalog::getPropertyRef<EntityReference>(sourceRegistry, sourceEntity, compType, property);
            EntityReference* target = Catalog::getPropertyRef<EntityReference>(targetRegistry, targetEntity, compType, property);
            if (source && target) *target = *source;
            break;
        }
        case PropertyType::Custom:
            if (compType == ComponentType::ScriptComponent) {
                copyComponent(sourceRegistry, sourceEntity, targetRegistry, targetEntity, compType);
            } else if (compType == ComponentType::TerrainComponent && property == "foliageLayers") {
                auto* source = Catalog::getPropertyRef<std::vector<TerrainFoliageLayer>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<TerrainFoliageLayer>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::TerrainComponent && property == "surfaceLayers") {
                auto* source = Catalog::getPropertyRef<std::vector<TerrainSurfaceLayer>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<TerrainSurfaceLayer>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::TerrainComponent && property == "blendMaps") {
                auto* source = Catalog::getPropertyRef<std::vector<Texture>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<Texture>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (property.find("shaderUniforms") != std::string::npos || property == "shaderParameters") {
                auto* source = Catalog::getPropertyRef<ShaderUniformValues>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<ShaderUniformValues>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::Body3DComponent && property == "allowedDOFs") {
                auto* source = Catalog::getPropertyRef<uint8_t>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<uint8_t>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if ((compType == ComponentType::MeshPolygonComponent || compType == ComponentType::PolygonComponent) && property == "points") {
                // a whole new set of points, as a grid or an added point gives
                auto* source = Catalog::getPropertyRef<std::vector<PolygonPoint>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<PolygonPoint>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::Occluder2DComponent && property == "points") {
                auto* source = Catalog::getPropertyRef<std::vector<Vector2>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<Vector2>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::ImageComponent && property == "frames") {
                auto* source = Catalog::getPropertyRef<std::vector<SpriteFrameData>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<SpriteFrameData>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::PointsComponent && property == "points") {
                auto* source = Catalog::getPropertyRef<std::vector<PointData>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<PointData>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::Skin2DComponent && property == "bones") {
                // only the weights, the skeleton is an entity of each scene
                auto* source = Catalog::getPropertyRef<std::vector<Skin2DBone>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<Skin2DBone>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::IK3DComponent && property == "chains") {
                // each instance finds its own bones
                auto* source = Catalog::getPropertyRef<std::vector<IK3DChain>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<IK3DChain>>(targetRegistry, targetEntity, compType, property);
                if (source && target) {
                    *target = *source;
                    for (IK3DChain& chain : *target) chain.entity = NULL_ENTITY;
                }
            } else if (compType == ComponentType::Vehicle3DComponent && property == "axles") {
                auto* source = Catalog::getPropertyRef<std::vector<Vehicle3DAxle>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<Vehicle3DAxle>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else if (compType == ComponentType::Ragdoll2DComponent && property == "parts") {
                auto* source = Catalog::getPropertyRef<std::vector<Ragdoll2DPart>>(sourceRegistry, sourceEntity, compType, property);
                auto* target = Catalog::getPropertyRef<std::vector<Ragdoll2DPart>>(targetRegistry, targetEntity, compType, property);
                if (source && target) *target = *source;
            } else {
                // shapes, pins, parts and the like, decoded so a live target rebuilds
                copyComponent(sourceRegistry, sourceEntity, targetRegistry, targetEntity, compType);
                whole = true;
            }
            break;
        default:
            // For any unknown/unsupported type, do nothing
            break;
    }

    // The override bit travels with the value, or the target keeps it only until its model loads.
    uint32_t propertyFields = 0;
    if (uint32_t* source = getSubmeshOverrideMask(sourceRegistry, sourceEntity, compType, property, propertyFields)) {
        // a model that never loaded (a bundle registry's) has no submeshes, so count this one
        // in to save it; the next load puts it over the model's
        size_t submeshIndex = 0;
        MeshComponent* targetMesh = targetRegistry->findComponent<MeshComponent>(targetEntity);
        if (targetMesh && parseSubmeshOverrideProperty(property, submeshIndex, propertyFields) && submeshIndex >= targetMesh->numSubmeshes) {
            targetMesh->numSubmeshes = submeshIndex + 1;
        }
        if (uint32_t* target = getSubmeshOverrideMask(targetRegistry, targetEntity, compType, property, propertyFields)) {
            *target = (*target & ~propertyFields) | (*source & propertyFields);
        }
    }

    // Apply any update flags that are associated with this property
    updateEntity(targetRegistry, targetEntity, sourceProperty.updateFlags);
    return whole;
}

editor::PropertyData editor::Catalog::findProperty(EntityRegistry* registry, Entity entity, ComponentType component, std::string propertyName){
    return tryGetFastProperty(registry, entity, component, propertyName);
}

editor::PropertyData editor::Catalog::getProperty(EntityRegistry* registry, Entity entity, ComponentType component, std::string propertyName){
    PropertyData fastProperty = findProperty(registry, entity, component, propertyName);
    if (fastProperty.ref || fastProperty.def){
        return fastProperty;
    }

    printf("ERROR: Cannot find property %s\n", propertyName.c_str());
    return PropertyData();
}

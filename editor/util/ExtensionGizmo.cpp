// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ExtensionGizmo.h"

#include "Theme.h"
#include "command/CommandHandle.h"

#include "imgui.h"

#include <cmath>

using namespace doriax;

namespace {

    struct ActiveDrag {
        bool active = false;
        uint32_t sceneId = 0;
        std::string owner;
        std::string id;
        Vector3 offset;
        Vector3 planeNormal;
        float planeDistance = 0;
        int fixedAxis = -1;
        int lastFrame = 0;
        bool ending = false;
        size_t historyStart = 0; // where the scene's history was at the press
        size_t historyIndex = 0; // and in the last frame
    };

    editor::ExtensionGizmo::View view;
    std::string owner;
    bool drawing = false;
    bool pressed = false;
    ActiveDrag drag;

    ImU32 toColor(const Vector4& color) {
        return ImGui::ColorConvertFloat4ToU32(ImVec4(color.x, color.y, color.z, color.w));
    }

    Vector4 toClip(const Vector3& world) {
        const CameraComponent& camera = view.camera->getComponent<CameraComponent>();
        return camera.viewProjectionMatrix * Vector4(world.x, world.y, world.z, 1.0f);
    }

    // The reverse of Camera::screenToRay, then to window pixels
    ImVec2 toWindow(const Vector4& clip) {
        const CameraComponent& camera = view.camera->getComponent<CameraComponent>();
        const float x = (clip.x / clip.w - camera.shownView.z) / camera.shownView.x;
        const float y = (clip.y / clip.w - camera.shownView.w) / camera.shownView.y;
        const float canvasX = (x + 1.0f) * 0.5f * view.width;
        const float canvasY = (1.0f - y) * 0.5f * view.height;
        return ImVec2(view.originX + canvasX / view.scaleX, view.originY + canvasY / view.scaleY);
    }

    const float nearW = 0.0001f;

    bool toWindow(const Vector3& world, ImVec2& window) {
        const Vector4 clip = toClip(world);
        if (clip.w < nearW) return false;
        window = toWindow(clip);
        return true;
    }

    // As Camera::screenToRay, over this view's canvas: the engine's own
    // size is of the scene drawn last. The direction has length 1
    Ray canvasRay(float x, float y) {
        const CameraComponent& camera = view.camera->getComponent<CameraComponent>();
        const float ndcX = (((2.0f * x) / view.width) - 1.0f) * camera.shownView.x + camera.shownView.z;
        const float ndcY = -(((2.0f * y) / view.height) - 1.0f) * camera.shownView.y + camera.shownView.w;
        const Matrix4 inverse = camera.viewProjectionMatrix.inverse();
        Vector4 nearPoint = inverse * Vector4(ndcX, ndcY, -1.0f, 1.0f);
        Vector4 farPoint = inverse * Vector4(ndcX, ndcY, 1.0f, 1.0f);
        nearPoint.divideByW();
        farPoint.divideByW();
        const Vector3 origin(nearPoint.x, nearPoint.y, nearPoint.z);
        Vector3 direction = Vector3(farPoint.x, farPoint.y, farPoint.z) - origin;
        direction.normalize();
        return Ray(origin, direction);
    }

    Ray mouseRay() {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        return canvasRay((mouse.x - view.originX) * view.scaleX, (mouse.y - view.originY) * view.scaleY);
    }

    bool planePoint(const Vector3& normal, float distance, Vector3& point) {
        const Ray ray = mouseRay();
        const float along = normal.dotProduct(ray.getDirection());
        if (std::fabs(along) < 1e-4f) return false;
        const float t = (distance - normal.dotProduct(ray.getOrigin())) / along;
        // behind the camera, as a ground plane seen above the horizon
        if (t < 0.0f) return false;
        point = ray.getOrigin() + ray.getDirection() * t;
        return true;
    }

    void endDrag() {
        if (!drag.active) return;
        // all the plugin changed in the drag is one step to undo
        editor::CommandHandle::get(drag.sceneId)->groupFrom(drag.historyStart);
        drag = ActiveDrag();
    }

}

void editor::ExtensionGizmo::begin(const View& current) {
    view = current;
    if (view.width <= 0.0f || view.height <= 0.0f) view.camera = nullptr;
    drawing = true;
    pressed = false;
}

void editor::ExtensionGizmo::setOwner(const std::string& plugin) {
    owner = plugin;
}

bool editor::ExtensionGizmo::end() {
    drawing = false;
    const bool mine = drag.active && drag.sceneId == view.sceneId;
    // a handle that was not drawn again lost its drag
    if (mine && (drag.ending || drag.lastFrame != ImGui::GetFrameCount())) {
        endDrag();
        return true;
    }
    return mine || pressed;
}

bool editor::ExtensionGizmo::isDrawing() {
    return drawing;
}

void editor::ExtensionGizmo::cancel() {
    endDrag();
}

void editor::ExtensionGizmo::abandon() {
    view.camera = nullptr;
}

bool editor::ExtensionGizmo::hasView() {
    return view.camera != nullptr;
}

bool editor::ExtensionGizmo::isDragging() {
    return drag.active;
}

void editor::ExtensionGizmo::update() {
    if (drag.active && ImGui::GetFrameCount() - drag.lastFrame > 1) endDrag();
}

Vector4 editor::ExtensionGizmo::getDefaultColor() {
    return Vector4(1.0f, 0.55f, 0.15f, 1.0f);
}

void editor::ExtensionGizmo::line(const Vector3& from, const Vector3& to, const Vector4& color, float width) {
    if (!view.camera) return;
    Vector4 a = toClip(from);
    Vector4 b = toClip(to);
    if (a.w < nearW && b.w < nearW) return;
    if (a.w < nearW) a = a + (b - a) * ((nearW - a.w) / (b.w - a.w));
    if (b.w < nearW) b = b + (a - b) * ((nearW - b.w) / (a.w - b.w));
    ImGui::GetWindowDrawList()->AddLine(toWindow(a), toWindow(b), toColor(color), Theme::dpi(width));
}

void editor::ExtensionGizmo::text(const Vector3& position, const std::string& text, const Vector4& color) {
    if (!view.camera) return;
    ImVec2 at;
    if (!toWindow(position, at)) return;
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const char* begin = text.data();
    const char* end = begin + text.size();
    drawList->AddText(ImVec2(at.x + 1.0f, at.y + 1.0f), IM_COL32(0, 0, 0, static_cast<int>(200 * color.w)), begin, end);
    drawList->AddText(at, toColor(color), begin, end);
}

editor::ExtensionGizmo::Drag editor::ExtensionGizmo::point(const std::string& id, Vector3& position, const Vector4& color, float size, Plane plane) {
    Drag result;
    if (!view.camera) return result;
    bool mine = drag.active && drag.sceneId == view.sceneId && drag.owner == owner && drag.id == id;
    CommandHistory* history = mine ? CommandHandle::get(drag.sceneId) : nullptr;
    if (mine && !drag.ending && history->getIndex() < drag.historyIndex) {
        // undone in the middle: the rest of the drag goes with it
        while (history->getIndex() > drag.historyStart && history->undo()) {}
        drag = ActiveDrag();
        mine = false;
        pressed = true;
    }
    if (mine && !drag.ending) {
        drag.lastFrame = ImGui::GetFrameCount();
        drag.historyIndex = history->getIndex();
        Vector3 at;
        if (planePoint(drag.planeNormal, drag.planeDistance, at)) {
            Vector3 moved = at + drag.offset;
            if (drag.fixedAxis >= 0) moved[drag.fixedAxis] = drag.planeDistance;
            result.changed = moved != position;
            position = moved;
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            result.released = true;
            drag.ending = true;
        }
    }

    ImVec2 at;
    if (!toWindow(position, at)) return result;
    const float radius = Theme::dpi(size);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const float reach = radius + Theme::dpi(3.0f);
    const bool over = view.hovered && !drag.active && !pressed
        && (mouse.x - at.x) * (mouse.x - at.x) + (mouse.y - at.y) * (mouse.y - at.y) <= reach * reach;

    if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        Vector3 normal = canvasRay(view.width * 0.5f, view.height * 0.5f).getDirection();
        int fixedAxis = -1;
        if (plane == Plane::XY) fixedAxis = 2;
        else if (plane == Plane::XZ) fixedAxis = 1;
        else if (plane == Plane::YZ) fixedAxis = 0;
        if (fixedAxis >= 0) {
            normal = Vector3(0, 0, 0);
            normal[fixedAxis] = 1.0f;
        }
        normal.normalize();
        const float distance = normal.dotProduct(position);
        Vector3 hit;
        // a plane seen edge on can't be dragged on
        if (planePoint(normal, distance, hit)) {
            pressed = true;
            drag.active = true;
            drag.sceneId = view.sceneId;
            drag.owner = owner;
            drag.id = id;
            drag.offset = position - hit;
            drag.planeNormal = normal;
            drag.planeDistance = distance;
            drag.fixedAxis = fixedAxis;
            drag.lastFrame = ImGui::GetFrameCount();
            drag.historyStart = CommandHandle::get(view.sceneId)->getIndex();
            drag.historyIndex = drag.historyStart;
        }
    }

    const bool lit = over || mine;
    if (lit) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddCircleFilled(at, lit ? radius * 1.3f : radius, toColor(lit ? Vector4(1.0f, 1.0f, 1.0f, color.w) : color));
    drawList->AddCircle(at, lit ? radius * 1.3f : radius, IM_COL32(0, 0, 0, static_cast<int>(220 * color.w)), 0, Theme::dpi(1.5f));
    return result;
}

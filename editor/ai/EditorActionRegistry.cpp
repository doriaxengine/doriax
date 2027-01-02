// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "EditorActionRegistry.h"

#include "AiPathUtils.h"
#include "util/CxxStandards.h"

#include <cctype>
#include <filesystem>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace doriax::editor::ai {

namespace {

Json objectSchema(std::initializer_list<std::pair<const char*, Json>> properties,
                  std::initializer_list<const char*> required = {}) {
    Json props = Json::object();
    for (const auto& item : properties) {
        props[item.first] = item.second;
    }
    Json req = Json::array();
    for (const char* key : required) {
        req.push_back(key);
    }
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", props},
        {"required", req}
    };
}

Json objectSchemaFromProperties(Json properties, std::initializer_list<const char*> required = {}) {
    Json req = Json::array();
    for (const char* key : required) {
        req.push_back(key);
    }
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", std::move(properties)},
        {"required", req}
    };
}

Json stringSchema(const std::string& description) {
    return {{"type", "string"}, {"description", description}};
}

Json numberSchema(const std::string& description) {
    return {{"type", "number"}, {"description", description}};
}

Json integerSchema(const std::string& description) {
    return {{"type", "integer"}, {"description", description}};
}

Json boolSchema(const std::string& description) {
    return {{"type", "boolean"}, {"description", description}};
}

Json vector2Schema(const std::string& description) {
    return {
        {"type", "object"},
        {"description", description},
        {"additionalProperties", false},
        {"properties", {
            {"x", numberSchema("X value")},
            {"y", numberSchema("Y value")}
        }}
    };
}

Json vector3Schema(const std::string& description) {
    return {
        {"type", "object"},
        {"description", description},
        {"additionalProperties", false},
        {"properties", {
            {"x", numberSchema("X value")},
            {"y", numberSchema("Y value")},
            {"z", numberSchema("Z value")}
        }}
    };
}

Json vector4Schema(const std::string& description) {
    return {
        {"type", "object"},
        {"description", description},
        {"additionalProperties", false},
        {"properties", {
            {"x", numberSchema("X value")},
            {"y", numberSchema("Y value")},
            {"z", numberSchema("Z value")},
            {"w", numberSchema("W value")}
        }}
    };
}

Json quaternionSchema(const std::string& description) {
    return {
        {"type", "object"},
        {"description", description},
        {"additionalProperties", false},
        {"properties", {
            {"w", numberSchema("W value")},
            {"x", numberSchema("X value")},
            {"y", numberSchema("Y value")},
            {"z", numberSchema("Z value")}
        }}
    };
}

Json propertyValueFields(std::initializer_list<std::pair<const char*, Json>> extra = {}) {
    Json fields = Json::object({
        {"bool_value", boolSchema("Boolean property value")},
        {"int_value", integerSchema("Integer/enum property value")},
        {"number_value", numberSchema("Float/double property value")},
        {"string_value", stringSchema("String property value. The asset-path property filename takes a project-relative path inside the assets directory (get_project_summary reports it as assets_dir), or an empty string to clear it. On a Font property it sets the main font and keeps the fallbacks. An Ease property takes an ease name such as SINE_IN_OUT")},
        {"font_paths", {
            {"type", "array"},
            {"description", "Font property value: project-relative font paths inside the assets directory, main font first and fallback fonts after it. Slots not listed are cleared"},
            {"items", {{"type", "string"}}}
        }},
        {"vector2_value", vector2Schema("Vector2 property value")},
        {"vector3_value", vector3Schema("Vector3 or Color3 property value")},
        {"vector4_value", vector4Schema("Vector4 or Color4 property value")},
        {"quat_value", quaternionSchema("Quaternion property value, not Euler angles")},
        {"texture_path", stringSchema("Project-relative texture/resource path for Texture properties, inside the assets directory reported by get_project_summary as assets_dir. For .svg sources an optional '?svgScale=N' suffix sets the rasterization scale (e.g. 'assets/ui/icon.svg?svgScale=2'). A cubemap (Sky or ReflectionProbe texture) takes one image, a panorama of 2:1 or a cross of 4:3 or 3:4, or six faces joined by '|', ordered +X|-X|+Y|-Y|+Z|-Z. A .hdr keeps what is brighter than white, so its sun and lamps light the scene. Empty clears the texture")},
        {"entity_value", integerSchema("Entity id for Entity or EntityReference properties")},
        {"entity_scene_id", integerSchema("Scene id for EntityReference properties, only for an entity in another scene. Omit for the same scene")},
        {"points_value", {
            {"type", "array"},
            {"description", "Occluder2DComponent points: the whole outline in the entity's local space, used while its shape is 1 (POLYGON)"},
            {"items", vector2Schema("Point")}
        }},
        {"instances_value", {
            {"type", "array"},
            {"description", "InstancedMeshComponent instances: the whole list, in the local space of the entity. maxInstances grows to hold them"},
            {"items", objectSchema({
                {"position", vector3Schema("Position")},
                {"rotation", quaternionSchema("Rotation, not Euler angles")},
                {"scale", vector3Schema("Scale, 1 by default")},
                {"color", vector4Schema("Linear color that multiplies the material's")},
                {"custom", vector4Schema("Values a shader file reads as context.instance")},
                {"visible", boolSchema("Drawn, true by default")}
            })}
        }},
        {"bursts_value", {
            {"type", "array"},
            {"description", "Particles bursts: the whole list, one entry per burst"},
            {"items", objectSchema({
                {"time", numberSchema("Seconds after the emitter starts")},
                {"min_count", integerSchema("Fewest particles the burst emits")},
                {"max_count", integerSchema("Most particles the burst emits")}
            })}
        }},
        {"gradient_value", {
            {"type", "object"},
            {"description", "Particles colorGradient: color stops over the particle life"},
            {"additionalProperties", false},
            {"properties", {
                {"use_srgb", boolSchema("Colors are sRGB")},
                {"stops", {
                    {"type", "array"},
                    {"items", objectSchema({
                        {"time", numberSchema("Particle life from 0 to 1")},
                        {"color", vector3Schema("Stop color")}
                    })}
                }}
            }}
        }}
    });
    for (const auto& item : extra) {
        fields[item.first] = item.second;
    }
    return fields;
}

std::vector<ToolDefinition> listTools() {
    std::vector<ToolDefinition> definitions = {
        {
            "get_editor_guidance",
            "Return the editor's complete working rules: the server instructions in full, plus the rules for physics, Lua and C++ scripts, shaders and project builds. Call it once before your first change in a session, since some clients show only the start of the server instructions, or none of them.",
            objectSchema({}),
            true,
            true
        },
        {
            "get_project_summary",
            "Read a compact summary of the current project, selected scene, selected entities, resource roots, and cxx_standard (" + cxxStandardList() + ").",
            objectSchema({}),
            true
        },
        {
            "search_resources",
            "Search project files by name and optional file type. Omit query (or pass an empty one) to browse: it then lists project files, narrowed by type when given. This only reads project paths.",
            objectSchema({
                {"query", stringSchema("Case-insensitive filename search text. Omit to list files instead of filtering")},
                {"type", stringSchema("Optional type: model, image, material, scene, script, audio, font, any")},
                {"max_results", integerSchema("Maximum number of paths to return, 1-50")}
            }),
            true
        },
        {
            "list_scene_entities",
            "List entities in a scene by id/name/component summary, each with the id of its parent when it has one.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")}
            }),
            true
        },
        {
            "inspect_entity",
            "Read one entity's name, selection state, hierarchy data, components, and optionally all supported property values. For a mesh entity it also returns mesh_bounds: the measured local AABB (local_size/local_center) plus the accumulated world_scale and the resulting world_size. Use local_size to size anything expressed in mesh-local units, such as collision shapes.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"include_properties", boolSchema("When true, include supported component property values")}
            }),
            true
        },
        {
            "inspect_component",
            "Read supported property names, types, and current values for one entity component. For the Mesh component it also returns mesh_bounds with the measured local AABB and world size.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Component name, e.g. Transform, Mesh, Camera, TerrainComponent")}
            }, {"component"}),
            true
        },
        {
            "list_component_types",
            "List component names accepted by add_component, remove_component, inspect_component, and set_component_property.",
            objectSchema({}),
            true
        },
        {
            "search_engine_api",
            "Search authoritative Doriax engine API symbols generated from Lua bindings and C++ headers. Use this before writing scripts or engine API code.",
            objectSchema({
                {"query", stringSchema("API symbol, class, method, property, or behavior to search for, e.g. Mesh setColor")},
                {"parent", stringSchema("Optional class/enum parent filter, e.g. Mesh")},
                {"max_results", integerSchema("Maximum number of symbols to return, 1-50")}
            }, {"query"}),
            true
        },
        {
            "create_entity",
            "Create an undoable entity in the selected scene using an allowed editor entity type.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"name", stringSchema("Entity display name. A name another entity under the same parent has gets a number added; the result has the name it got")},
                {"type", stringSchema("Allowed type: empty, object, box, plane, wall, mirror, sphere, cylinder, capsule, torus, image, sprite, tilemap, text, button, scrollbar, scrollview, progressbar, textedit, panel, polygon, container, spacer, point_light, directional_light, spot_light, light_2d, occluder_2d, bone_2d, joint2d, joint3d, body2d, body3d, character2d, character3d, cloth3d, vehicle3d, sky, fog, camera, sound, sound_3d, animation, sprite_animation, position_action, rotation_action, scale_action, color_action, alpha_action, translate_tracks, rotate_tracks, scale_tracks, model, particles, points, lines, mesh_polygon, terrain, reflection_probe, water, water_exclusion. light_2d = 2D radius-falloff light (Light2DComponent); occluder_2d = 2D shadow caster (Occluder2DComponent); spacer = empty UI layout that takes a box of a container; scrollview = scrolls its first child, made with a vertical container named Content; bone_2d = bone of a 2D skeleton (Bone2DComponent), under another bone it starts at that one's end; water_exclusion = box volume keeping water out (WaterExclusionComponent). To keep water out of a boat, add a WaterExclusion component to the boat itself instead: its default Hull shape wraps the boat's mesh, and its wakeFoam and wakeWaves leave a wake while the boat moves. character3d = empty entity with a Character3DComponent; for a model that should walk, add the component to the model itself instead. character2d = empty entity with a Character2DComponent, the root of a 2D player or NPC: put its sprite under it as a child, so the sprite can face left with a negative scale while the capsule keeps a uniform scale. cloth3d = 2 m plane of 20x20 segments with a SoftBody3DComponent, hanging from one pinned edge. vehicle3d = car ready to drive, with a Vehicle3DComponent, a dynamic body, box meshes and four wheels.")},
                {"parent_id", integerSchema("Optional parent entity id for transform entities. For animation and action types it is the entity they animate")},
                {"position", vector3Schema("Optional local position")}
            }, {"name", "type"}),
            false
        },
        {
            "set_entity_transform",
            "Set an entity transform through the undoable command system.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"position", vector3Schema("Optional local position")},
                {"rotation", quaternionSchema("Optional local rotation quaternion, not Euler angles")},
                {"scale", vector3Schema("Optional local scale")}
            }),
            false
        },
        {
            "rename_entity",
            "Rename an entity through the undoable command system.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"new_name", stringSchema("New entity name")}
            }, {"new_name"}),
            false
        },
        {
            "delete_entity",
            "Delete an entity through the undoable command system.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")}
            }),
            false
        },
        {
            "duplicate_entity",
            "Duplicate one entity through the undoable command system.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")}
            }),
            false
        },
        {
            "reparent_entity",
            "Move a transform entity under a new parent or scene root through MoveEntityOrderCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id to move")},
                {"entity_name", stringSchema("Entity name to move, used only when entity_id is omitted")},
                {"parent_id", integerSchema("New parent entity id. Use 0 or omit for scene root")},
                {"parent_name", stringSchema("New parent entity name, used only when parent_id is omitted")}
            }),
            false
        },
        {
            "move_entity_order",
            "Move an entity relative to another entity in hierarchy order. Both must have a Transform, or neither.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id to move")},
                {"entity_name", stringSchema("Entity name to move, used only when entity_id is omitted")},
                {"target_id", integerSchema("Target entity id")},
                {"target_name", stringSchema("Target entity name, used only when target_id is omitted")},
                {"insertion", stringSchema("before, after, child_first, or child_last")}
            }, {"insertion"}),
            false
        },
        {
            "select_entities",
            "Replace the editor selection for a scene. Supports one entity, multiple entity_ids/entity_names, or clear.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Single entity id to select")},
                {"entity_name", stringSchema("Single entity name to select, used only when entity_id is omitted")},
                {"entity_ids", {
                    {"type", "array"},
                    {"description", "Multiple entity ids to select"},
                    {"items", {{"type", "integer"}}}
                }},
                {"entity_names", {
                    {"type", "array"},
                    {"description", "Multiple entity names to select"},
                    {"items", {{"type", "string"}}}
                }},
                {"clear", boolSchema("When true, clear selection")}
            }),
            false
        },
        {
            "add_component",
            "Add a component to an entity through AddComponentCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Component name")}
            }, {"component"}),
            false
        },
        {
            "remove_component",
            "Remove a component from an entity through RemoveComponentCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Component name")}
            }, {"component"}),
            false
        },
        {
            "generate_ragdoll_parts",
            "Fit the parts of a ragdoll, as Generate Parts in Properties does. On a skinned 3D model it adds a Ragdoll3DComponent when the entity has none and replaces its parts: a capsule around the vertices each main bone moves, small bones such as fingers joined to their parent. On an entity with named 2D bones under it, it does the same with a Ragdoll2DComponent and a capsule along each bone. Returns the bone of each part; tune one afterwards with set_component_property on names like parts[0].radius.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Model entity id, the one with the skeleton")},
                {"entity_name", stringSchema("Model entity name, used only when entity_id is omitted")},
                {"min_bone_size", numberSchema("3D: bones whose own vertices span less than this, in meters, join their parent's part, 0.15 by default. 2D: bones shorter than this, in points, get no part, 0 by default")}
            }),
            false
        },
        {
            "find_vehicle3d_wheels",
            "Set up a wheeled vehicle, as Find Wheels in Properties does: it adds a Vehicle3DComponent when the entity has none and replaces its axles with the meshes under the entity that have wheel, tire or tyre in the name, sized by those meshes. The front ones steer, the others are driven and held by the handbrake. An entity with no Body3DComponent gets a dynamic one with a box around the rest of the vehicle. Returns the axles; tune one afterwards with set_component_property on names like axles[0].steerAngle.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Root entity of the vehicle, facing +Z")},
                {"entity_name", stringSchema("Root entity name, used only when entity_id is omitted")}
            }),
            false
        },
        {
            "add_ik3d_chain",
            "Add a 3D IK chain to the entity its bones are under, a skinned model or any entity, adding an IK3DComponent when it has none. type reach turns the chain_length bones above the bone so the bone reaches the target (2 for a leg or an arm, bending toward the pole entity when given); type look_at turns the bone so its axis (0,0,1 in its own space by default) points at the target. Chains solve in order while the scene runs, after the animation and onPostAnimation. Returns the chain index; tune it with set_component_property on names like chains[0].weight, chains[0].matchRotation or chains[0].axis.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity the bones are under, often the model")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"bone", stringSchema("Name of the bone that reaches or looks, as LeftFoot or Head")},
                {"type", stringSchema("reach (default) or look_at")},
                {"target_id", integerSchema("Entity it reaches or looks at")},
                {"target_name", stringSchema("Target name, used only when target_id is omitted")},
                {"pole_id", integerSchema("Entity a two bone chain bends toward, as a point in front of a knee")},
                {"pole_name", stringSchema("Pole name, used only when pole_id is omitted")},
                {"chain_length", integerSchema("reach: bones turned above the bone, 2 by default")}
            }, {"bone"}),
            false
        },
        {
            "remove_ik3d_chain",
            "Remove one chain of an IK3DComponent by its index; the chains after it move down one.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity with the IK3DComponent")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"index", integerSchema("Chain index")}
            }, {"index"}),
            false
        },
        {
            "bind_skin_2d",
            "Bind a mesh polygon to 2D bones, as Bind Bones in Properties does. Adds a Skin2DComponent when the entity has none, sets its skeleton and replaces its bone weights: each polygon point is weighed by the bones nearest to it in their rest pose, and a bone with no rest pose yet takes its current pose as one. It is one undo step and changes nothing when it fails. Returns the bones bound; change a weight afterwards by setting the whole bones list again or by painting in the editor.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Mesh polygon entity id")},
                {"entity_name", stringSchema("Mesh polygon entity name, used only when entity_id is omitted")},
                {"skeleton_id", integerSchema("Entity the 2D bones are under. Omit to keep the one the skin already has")},
                {"grid_columns", integerSchema("With grid_rows, first replaces the polygon's points with a grid of this many cells over its bounds, so it has points to bend: a new mesh polygon is one quad. 1 to 64")},
                {"grid_rows", integerSchema("Rows of that grid, 1 to 64")}
            }),
            false
        },
        {
            "pin_soft_body_vertices",
            "Pin or unpin the vertices of a SoftBody3DComponent that lie inside a box in the entity's local space. Pinned vertices follow the entity, or its skin on a skinned mesh, and the cloth hangs from them. The result reports the local bounds of all vertices, so a first call with any box tells where they are; a plane lies in local XZ, centered on the entity.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id of the mesh with the SoftBody3DComponent")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"min", vector3Schema("Lower corner of the box, in the entity's local space")},
                {"max", vector3Schema("Upper corner of the box, in the entity's local space")},
                {"pinned", boolSchema("True pins the vertices in the box, false unpins them. Defaults to true")},
                {"replace", boolSchema("Clear every existing pin first. Defaults to false")}
            }, {"min", "max"}),
            false
        },
        {
            "add_body3d_shape",
            "Add a Body3DComponent to an existing 3D entity when needed, then append one collision shape to that SAME entity's body. Use this for a model/mesh that needs physics; do not create a separate body entity. Existing body shapes are preserved. Sizes default to the mesh's measured bounds, which is the reliable way to match the visible geometry; only pass explicit sizes for axes that must deliberately differ from the mesh. The result reports fitted_to_mesh so you can tell a measured shape from one left at its defaults. convex_hull is exact and cheap for boxy level geometry.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Model or mesh entity id that receives the Body3DComponent")},
                {"entity_name", stringSchema("Model or mesh entity name, used only when entity_id is omitted")},
                {"body_type", stringSchema("Optional body type: static, kinematic, or dynamic. A new body defaults to static when omitted")},
                {"motion_quality", stringSchema("Optional motion quality: discrete or linear_cast")},
                {"shape_type", stringSchema("Collision shape: box, sphere, capsule, tapered_capsule, cylinder, convex_hull, or mesh. convex_hull and mesh take their geometry from the entity's mesh and ignore all size arguments; convex_hull is exact and cheap for boxy level geometry, mesh suits static concave geometry")},
                {"fit_to_mesh", boolSchema("Size the shape from the entity mesh's local bounds and centre it on them. Defaults to true; any explicit size argument overrides the fitted value for that axis. Set false to keep the shape defaults")},
                {"position", vector3Schema("Optional shape local position in entity-local units. Overrides the centre chosen by fit_to_mesh")},
                {"rotation", quaternionSchema("Optional shape local rotation quaternion, not Euler angles")},
                {"width", numberSchema("Box width in mesh-local units, i.e. before the entity's transform scale, which the engine applies itself; defaults to 1")},
                {"height", numberSchema("Box height in mesh-local units; defaults to 1")},
                {"depth", numberSchema("Box depth in mesh-local units; defaults to 1")},
                {"radius", numberSchema("Sphere, capsule, or cylinder radius in mesh-local units; defaults to 1")},
                {"half_height", numberSchema("Capsule or cylinder half-height in mesh-local units; defaults to 0.5. A capsule is 2*(half_height+radius) tall")},
                {"top_radius", numberSchema("Tapered capsule top radius in mesh-local units; defaults to 0.5")},
                {"bottom_radius", numberSchema("Tapered capsule bottom radius in mesh-local units; defaults to 0.5")},
                {"density", numberSchema("Shape density in kg/m3 for dynamic bodies; defaults to 1000 (water). Mass is volume * density, so the default makes a radius-1 sphere weigh about 4189 kg and a 1x1x1 box 1000 kg. Pick a density that yields the mass the behaviour needs, so scripted forces stay plausible")}
            }, {"shape_type"}),
            false
        },
        {
            "add_body2d_shape",
            "Add a Body2DComponent to an existing 2D entity when needed, then append one collision shape to that SAME entity's body. Use this for a sprite, tilemap, or 2D mesh that needs physics; do not create a separate body entity. Existing body shapes are preserved.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Sprite, tilemap, or 2D mesh entity id that receives the Body2DComponent")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"body_type", stringSchema("Optional body type: static, kinematic, or dynamic. A new body defaults to static when omitted")},
                {"shape_type", stringSchema("Collision shape: box, circle, capsule, segment, polygon, chain, or tilemap. tilemap needs no geometry: it is a polygon whose source is the entity's tiles, one box per group of touching tiles")},
                {"center", vector2Schema("Optional local center for a box or circle; defaults to 0,0")},
                {"width", numberSchema("Box width; required for box")},
                {"height", numberSchema("Box height; required for box")},
                {"radius", numberSchema("Circle or capsule radius; required for circle and capsule")},
                {"point_a", vector2Schema("First local point for capsule or segment")},
                {"point_b", vector2Schema("Second local point for capsule or segment")},
                {"points", {
                    {"type", "array"},
                    {"description", "Local points for polygon (at least 3) or chain (at least 4). A chain collides on one side only: counter-clockwise points collide outside, clockwise inside (hollow containers)"},
                    {"items", vector2Schema("Point")}
                }},
                {"loop", boolSchema("Whether a chain closes back to its first point; defaults false. An open chain doesn't collide on its first and last edges")},
                {"density", numberSchema("Shape density; defaults to 1, NOT the 1000 that 3D bodies default to. 2D mass is area * density, with sizes given in points and scaled to metres by pointsToMeterScale2D (64 by default), so a 100x100 box at the default density weighs about 2.4 kg")},
                {"friction", numberSchema("Shape friction; defaults to 0.6")},
                {"restitution", numberSchema("Shape restitution/bounce, 0-1; defaults to 0")}
            }, {"shape_type"}),
            false
        },
        {
            "set_component_property",
            "Set one supported component property through PropertyCmd. Use the typed value field matching the property type. Color properties are stored linear, while the Properties panel and C++ setters such as Image::setColor take sRGB: store each sRGB channel c as pow(c, 2.2) (Color::sRGBToLinear), keeping alpha. SkyComponent color, and ParticlesComponent or ColorActionComponent colors while their useSRGB is true, are stored sRGB: pass them unchanged. A camera's saved view shader parameter is property shader_parameter:<Collection>.<name> of CameraComponent, with number_value or a vector value; shaders declaring #pragma view <type> <Collection>.<name> read it while that camera renders. Body3DComponent allowedDOFs takes int_value bits of the axes physics may move: 1, 2, 4 translate X, Y, Z and 8, 16, 32 rotate X, Y, Z (35 keeps the body on the XY plane, 63 frees all, one axis stays free). Transform layers and CameraComponent cullMask take int_value bits, 1 being layer 1: a camera draws the entities sharing a bit with its cullMask. layers 0, the default, follows the parent, and a root entity is on layer 1. MirrorComponent cullMask and WaterComponent reflectionCullMask choose what those reflections draw. WaterComponent groundMask adds the meshes of its layers to the ground its surf comes in on, which is the terrains alone when 0. Body3DComponent, Character3DComponent, Ragdoll3DComponent and SoftBody3DComponent categoryBits and maskBits, and Character2DComponent and Ragdoll2DComponent categoryBits and maskBits and Body2DComponent shapes[i].categoryBits and shapes[i].maskBits, take int_value from 0 to 65535: two collide only when each one's categoryBits shares a bit with the other's maskBits. CameraComponent snapToPixel, snapTransformsToPixel and snapVerticesToPixel (bool_value) draw on whole pixels of the camera's target: its view and entity positions (2D cameras), and every vertex (any camera); positions keep their fraction. TilemapComponent tiles[i].flipH, flipV and flipD (bool_value) mirror a tile, the diagonal flip first as in Tiled, so flipH with flipD turns it 90 degrees clockwise. To animate a tile rect, set numFrames and then frames[i].rectId, frameId and time (int_value): the rect animated, the rect shown and its milliseconds. Both rects have the same submeshId. LightComponent shadowCameraNear and shadowCameraFar turn automaticShadowCamera off, since it writes over them. While it is on, range is how far a directional light's shadows reach, and 0 reaches the camera's far plane.",
            objectSchemaFromProperties(propertyValueFields({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Component name")},
                {"property", stringSchema("Property path from inspect_component, e.g. position or submeshes[0].material.baseColorTexture")}
            }), {"component", "property"}),
            false
        },
        {
            "set_texture_settings",
            "Set sampler settings and/or SVG scale of a Texture component property; only the provided fields change, the texture source is kept. Filters: nearest, linear, nearest_mipmap_nearest, nearest_mipmap_linear, linear_mipmap_nearest, linear_mipmap_linear, linear_mipmap_anisotropic (trilinear with the samples of the project max_anisotropy; mag_filter accepts only nearest or linear). Wraps: repeat, mirrored_repeat, clamp_to_edge, clamp_to_border.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Component name")},
                {"property", stringSchema("Texture property path from inspect_component, e.g. texture or submeshes[0].material.baseColorTexture")},
                {"min_filter", stringSchema("Minification filter")},
                {"mag_filter", stringSchema("Magnification filter: nearest or linear")},
                {"wrap_u", stringSchema("Wrap mode along U")},
                {"wrap_v", stringSchema("Wrap mode along V")},
                {"svg_scale", numberSchema("Rasterization scale for .svg sources (e.g. 2.0 = twice the intrinsic size)")}
            }, {"component", "property"}),
            false
        },
        {
            "add_project_scene",
            "Add an existing .scene file found in the project folder to the project scene list, closed. A .scene file that is not listed is not built, exported, opened, or usable as a child scene. Scenes made with create_scene are already listed; use delete_scene to take one off the list.",
            objectSchema({
                {"scene_path", stringSchema("Safe project-relative .scene path")}
            }, {"scene_path"}),
            false
        },
        {
            "create_scene",
            "Create a new 2D, 3D, or UI scene in the project and select it. The previously selected scene closes, so reopen it with open_scene before changing it again.",
            objectSchema({
                {"name", stringSchema("Scene name")},
                {"type", stringSchema("Scene type: 3d, 2d, or ui")}
            }, {"name", "type"}),
            false
        },
        {
            "rename_scene",
            "Rename a scene through SceneNameCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"new_name", stringSchema("New scene name")}
            }, {"new_name"}),
            false
        },
        {
            "save_scene",
            "Save one scene. Omit scene_id to save the selected scene. A scene that was never saved needs path, and so do its child scenes, each saved first. Its shader keys are only complete once the editor has drawn the scene since its last change; the result says shader_keys_stale when they are not.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"path", stringSchema("Project-relative .scene path for a scene that has no file yet, e.g. scenes/Level1.scene")},
                {"overwrite", boolSchema("Save over a file that changed on disk since the editor read it, losing that change")}
            }),
            false
        },
        {
            "save_all_scenes",
            "Save all project scenes. A scene that was never saved has to be saved first with save_scene and a path.",
            objectSchema({}),
            false
        },
        {
            "set_start_scene",
            "Set the project startup scene.",
            objectSchema({
                {"scene_id", integerSchema("Scene id to use as startup scene")}
            }, {"scene_id"}),
            false
        },
        {
            "set_scene_property",
            "Set a supported scene-level property such as background_color, global_illumination_color, sky_lighting_color/sky_lighting_intensity (the ambient and reflections the sky gives meshes and the light inside water, not the sky drawn, its mirror in water or the fog), gtao_enabled, ssr_enabled, ambient_light_2d_color/ambient_light_2d_intensity (2D light ambient), shadows_quality (3D) and shadows_2d_quality (2D) as int_value 0=none/1=low/2=medium/3=high. Physics gravity in m/s^2: physics_gravity_2d (vector2_value, Box2D world) and physics_gravity_3d (vector3_value, Jolt world), default (0, -9.81). 2D physics wind on the Body2D with affectedByWind: physics_wind_2d_enabled (bool_value) and physics_wind_2d_velocity (vector2_value, points/s, divided by the points per meter scale; zero still air slows moving bodies). A saved scene shader parameter is set as shader_parameter:<Collection>.<name> with number_value, vector2_value, vector3_value or vector4_value; every shader declaring #pragma scene <type> <Collection>.<name> reads it, e.g. shader_parameter:Wind.velocity (vector3_value, air velocity in m/s) bends meshes whose material uses shaders/wind.glsl and terrain foliage layers with wind_sway. Use gtao_filter_path and bloom_filter_path with int_value 0=auto, 1=fragment or 2=compute. Bloom, a glow around the bright parts of the image that runs before the post-process chain on the main camera: bloom_enabled (bool_value), bloom_threshold (number_value, linear brightness where the glow starts, 1 is white), bloom_knee (number_value 0-1, soft start below the threshold), bloom_intensity (number_value, strength of the glow) and bloom_radius (number_value 0-1, 0 keeps the glow tight, 1 spreads it wide). HDR and tone mapping, before the post-process passes on the main camera: hdr_enabled (bool_value, a float scene color that keeps what is brighter than white), exposure (number_value, linear multiplier, 1 keeps the image) and tone_mapping (int_value 0=none, 1=reinhard, 2=aces, 3=agx). Fixed game resolution (main scene renders at that size and is upscaled to the view): fixed_resolution_enabled (bool_value), fixed_resolution_width/fixed_resolution_height (int_value, pixels), fixed_resolution_scale (number_value, a share of the view from 0 to 1 in place of that size, 0 = the size), fixed_resolution_filter (int_value 0=nearest, 1=linear), fixed_resolution_integer_scale (bool_value, upscales by whole multiples only; the project scaling mode decides the rest: fitwidth and fitheight keep that side of the resolution and render more or less of the scene on the other to fill the window, expand shows more on both, crop covers the window, the others add bars) and fixed_resolution_smooth_scroll (bool_value, a 2D main camera draws snapped to pixels while the upscale keeps it moving below a pixel). Also sets a scene's default shader per type as string_value, empty to reset to the built-in: default_mesh_shader/default_ui_shader/default_sky_shader/default_points_shader/default_lines_shader/default_water_shader each a shader file of that type (.glsl or a .shader graph) - used by every component of that type without a shader of its own (priority: component > scene default > built-in). type (string_value 2d or 3d) changes how the editor shows and edits the selected scene, as one undoable step: entities and components stay, and a 3D scene without a camera plays from the viewport. UI scenes keep their type.",
            objectSchemaFromProperties(propertyValueFields({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"property", stringSchema("Scene property name")}
            }), {"property"}),
            false
        },
        {
            "control_play_mode",
            "Start, pause, resume, or stop play mode for a scene. Calls after a start wait until the scene runs or its build fails; stop cancels a start.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"action", stringSchema("start, pause, resume, or stop")}
            }, {"action"}),
            false
        },
        {
            "add_child_scene",
            "Add a child scene reference through AddChildSceneCmd. The child draws on top of the parent with its own camera, which is where a HUD or an overlay menu belongs.",
            objectSchema({
                {"scene_id", integerSchema("Parent scene id. Omit to use selected scene")},
                {"child_scene_id", integerSchema("Child scene id")},
                {"start_active", boolSchema("Whether the child scene starts active. Defaults true")}
            }, {"child_scene_id"}),
            false
        },
        {
            "remove_child_scene",
            "Remove a child scene reference through RemoveChildSceneCmd.",
            objectSchema({
                {"scene_id", integerSchema("Parent scene id. Omit to use selected scene")},
                {"child_scene_id", integerSchema("Child scene id")}
            }, {"child_scene_id"}),
            false
        },
        {
            "set_child_scene_start_active",
            "Set a child scene's Start active flag through SetChildSceneStartActiveCmd.",
            objectSchema({
                {"scene_id", integerSchema("Parent scene id. Omit to use selected scene")},
                {"child_scene_id", integerSchema("Child scene id")},
                {"start_active", boolSchema("New Start active value")}
            }, {"child_scene_id", "start_active"}),
            false
        },
        {
            "load_child_scene_inline",
            "Load or unload a child scene inline for editing context.",
            objectSchema({
                {"child_scene_id", integerSchema("Child scene id")},
                {"load", boolSchema("true to load inline, false to unload")}
            }, {"child_scene_id", "load"}),
            false
        },
        {
            "create_terrain_heightmap",
            "Create or replace an undoable 16-bit heightmap for a terrain entity. Use mode 'middle' for the editor default flat midpoint map, 'flat' for a custom constant height, 'random_noise' for random heights, or 'fractal_noise' for smoother terrain.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Terrain entity id")},
                {"entity_name", stringSchema("Terrain entity name, used only when entity_id is omitted")},
                {"resolution", integerSchema("Square heightmap resolution, 2-2048. Defaults to 512")},
                {"mode", stringSchema("flat, middle, random_noise, or fractal_noise. Defaults to middle")},
                {"seed", integerSchema("Optional deterministic seed for noise modes")},
                {"base_height", numberSchema("Normalized base height 0-1. Defaults to 0.5 for middle/flat")},
                {"amplitude", numberSchema("Noise amplitude 0-1. Defaults to 0.35")},
                {"frequency", numberSchema("Noise frequency. Defaults to 4.0")},
                {"octaves", integerSchema("Fractal octave count, 1-8. Defaults to 4")}
            }),
            false
        },
        {
            "import_project_model",
            "Import an existing project-relative glTF/GLB/OBJ/FBX model into a 3D scene using ModelLoadCmd. An FBX is converted to glTF behind the scenes and still referenced by its .fbx path.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"model_path", stringSchema("Project-relative model path inside the assets directory (get_project_summary reports it as assets_dir), e.g. assets/models/dog.glb")},
                {"entity_name", stringSchema("Name for the created model entity")},
                {"position", vector3Schema("Optional drop position")}
            }, {"model_path"}),
            false
        },
        {
            "reload_project_model",
            "Reload a model entity after its file changed on disk, through ModelLoadCmd. Mesh children follow the new file's nodes and keep their settings by node name.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Model entity id")},
                {"entity_name", stringSchema("Model entity name, used only when entity_id is omitted")}
            }),
            false
        },
        {
            "create_folder",
            "Create a folder inside the project through CreateDirCmd.",
            objectSchema({
                {"parent_path", stringSchema("Safe project-relative parent directory. Empty means project root")},
                {"name", stringSchema("New folder name")}
            }, {"name"}),
            false
        },
        {
            "rename_resource",
            "Rename or move one project resource through RenameFileCmd, updating project references where supported.",
            objectSchema({
                {"path", stringSchema("Safe project-relative file or directory path")},
                {"new_name", stringSchema("New file or directory name, not a full path")}
            }, {"path", "new_name"}),
            false
        },
        {
            "delete_resource",
            "Delete one project resource through DeleteFileCmd, moving it to the project trash where supported.",
            objectSchema({
                {"path", stringSchema("Safe project-relative file or directory path")}
            }, {"path"}),
            false
        },
        {
            "import_resource_file",
            "Copy an existing local file into the project through CopyFileCmd. No shell is used. A taken name gets a numbered copy (name_2.ext); the result's path field says where it went.",
            objectSchema({
                {"source_path", stringSchema("Absolute local file path to import")},
                {"target_dir", stringSchema("Safe project-relative destination directory, or . for the project root")}
            }, {"source_path", "target_dir"}),
            false
        },
        {
            "link_material",
            "Link a .material file to a mesh submesh through LinkMaterialCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Mesh entity id")},
                {"entity_name", stringSchema("Mesh entity name, used only when entity_id is omitted")},
                {"material_path", stringSchema("Safe project-relative .material path")},
                {"submesh_index", integerSchema("Submesh index. Defaults to 0")}
            }, {"material_path"}),
            false
        },
        {
            "unlink_material",
            "Unlink a mesh submesh from a shared material file through UnlinkMaterialCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Mesh entity id")},
                {"entity_name", stringSchema("Mesh entity name, used only when entity_id is omitted")},
                {"submesh_index", integerSchema("Submesh index. Defaults to 0")}
            }),
            false
        },
        {
            "create_material_file",
            "Create a .material file from a mesh submesh and link it back to that submesh.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Mesh entity id")},
                {"entity_name", stringSchema("Mesh entity name, used only when entity_id is omitted")},
                {"submesh_index", integerSchema("Submesh index. Defaults to 0")},
                {"target_dir", stringSchema("Safe project-relative directory for the material file, or . for the project root")}
            }, {"target_dir"}),
            false
        },
        {
            "write_sprite_sheet",
            "Create a sprite sheet (.sheet) from separate images, or change an existing one. The editor packs the images into one texture, trimmed and in any layout, and a sprite takes its frames from it by name: the name of each image file without the extension. Use it instead of slicing when the art comes as one image per frame, and to put sprites that are drawn together in one texture, so they share a draw call. The result has texture_path, the packed image a texture property takes, and the frames. Give a sprite the frames with add_sprite_sheet_frames.",
            objectSchema({
                {"path", stringSchema("Project-relative path of the sheet inside the assets directory. Must end in .sheet")},
                {"images", {
                    {"type", "array"},
                    {"description", "Project-relative image paths (png, jpg, bmp, tga, gif, psd, webp) inside the assets directory, in frame order. With folders, replaces what the sheet lists; leave both out to keep it"},
                    {"items", {{"type", "string"}}}
                }},
                {"folders", {
                    {"type", "array"},
                    {"description", "Project-relative folders inside the assets directory: every image in one is a frame, in file name order, and images added to it later join the sheet"},
                    {"items", {{"type", "string"}}}
                }},
                {"padding", integerSchema("Empty pixels between frames, 0 to 64. Defaults to 2")},
                {"extrude", integerSchema("Border pixels repeated around each frame, 0 to 16, against lines at the edges of frames that are opaque to the edge. Defaults to 1")},
                {"max_size", integerSchema("Largest width and height of the packed image, a power of two; others round down. Defaults to 2048")},
                {"power_of_two", boolSchema("Packed image with a power of two width and height. Defaults to false")},
                {"trim", boolSchema("Leave the transparent borders of each image out of the packed image; the frame keeps its size. Defaults to true")},
                {"same_frame_size", boolSchema("Every frame takes the size of the largest image, so frames of different sizes are not stretched in a sprite. Defaults to true")},
                {"anchor", stringSchema("Where a smaller image is placed in the frame with same_frame_size: center, top_center, bottom_center, left_center, right_center, top_left, bottom_left, top_right or bottom_right. Defaults to bottom_center")},
                {"export_images", boolSchema("Ship the listed images with an export, for scripts that load them by path. Defaults to true")}
            }, {"path"}),
            false
        },
        {
            "add_sprite_sheet_frames",
            "Give a sprite or a UI image frames of a sprite sheet, and its texture the sheet's packed image. A sprite gets the frames in its SpriteComponent framesRect, where a sprite_animation's frames[i] index them; one that shows no frame yet takes the first and its size. An image shows the first of the frames, and with more than one it keeps every frame of the sheet for a sprite_animation and setFrame(name) in scripts; its size stays. The result has the size of the frame and the frames of the image, in the order that frames[i] index them. button_state gives a button another frame while it is hovered, pressed or disabled.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Sprite or image entity id")},
                {"entity_name", stringSchema("Sprite or image entity name, used only when entity_id is omitted")},
                {"sheet_path", stringSchema("Project-relative path of the .sheet")},
                {"frames", {
                    {"type", "array"},
                    {"description", "Names of the frames to add, in this order. Omit to add every frame the sprite does not have, in sheet order"},
                    {"items", {{"type", "string"}}}
                }},
                {"button_state", stringSchema("hovered, pressed or disabled: the first of the frames is shown in that state of a button")}
            }, {"sheet_path"}),
            false
        },
        {
            "set_terrain_textures",
            "Assign terrain height/blend maps and painted layer maps through undoable property commands. Every path must be inside the assets directory (get_project_summary reports it as assets_dir). A layer blends only its color until layer_pbr turns it into a PBR layer, which brings its own normal, roughness, metallic and occlusion. Material index mode reads the blend map 0 channels as three slot weights whose ids come from the terrain's material map.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Terrain entity id")},
                {"entity_name", stringSchema("Terrain entity name, used only when entity_id is omitted")},
                {"heightmap_path", stringSchema("Optional project-relative heightmap texture path")},
                {"blendmap_path", stringSchema("Optional project-relative blendmap texture path")},
                {"blendmap_index", integerSchema("Blend map slot blendmap_path fills: classic mode slots 0-2 map to layers 0-2, 3-5, 6-8; index mode reads slot 0 as the weight map. Defaults to 0")},
                {"material_index_mode", boolSchema("Optional index mode switch. On reads blend map 0 as slot weights whose material ids come from the material map")},
                {"material_map_path", stringSchema("Optional project-relative material id map, one texel per terrain tile with three 8-bit ids in RGB")},
                {"detail_red_path", stringSchema("Optional project-relative color texture path for layer 1")},
                {"detail_green_path", stringSchema("Optional project-relative color texture path for layer 2")},
                {"detail_blue_path", stringSchema("Optional project-relative color texture path for layer 3")},
                {"layer_index", integerSchema("Painted layer to edit, 0-8 in classic mode and 0-63 in material index mode. Required by the layer_* fields")},
                {"layer_pbr", boolSchema("True gives the layer its own surface maps")},
                {"layer_color_path", stringSchema("Optional project-relative layer base color texture path")},
                {"layer_normal_path", stringSchema("Optional project-relative layer normal map path")},
                {"layer_roughness_path", stringSchema("Optional project-relative layer roughness map path, read from green")},
                {"layer_metallic_path", stringSchema("Optional project-relative layer metallic map path, read from blue")},
                {"layer_occlusion_path", stringSchema("Optional project-relative layer occlusion map path, read from red")},
                {"layer_height_path", stringSchema("Optional project-relative layer height map path, used only for blending")},
                {"layer_uv_scale", vector2Schema("Optional layer tiling, multiplying the terrain's detail tiling")},
                {"layer_normal_strength", numberSchema("Optional layer normal map strength")},
                {"layer_roughness_factor", numberSchema("Optional layer roughness factor")}
            }),
            false
        },
        {
            "set_editor_camera",
            "Move the editor's Scene view camera of a 3D scene: place it at position and aim it at target, to frame what you want to inspect. It changes only the editor view, never the scene or its cameras.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"position", vector3Schema("Camera position in world space")},
                {"target", vector3Schema("World point the camera looks at")}
            }, {"position", "target"}),
            true
        },
        {
            "set_terrain_foliage_layer",
            "Add, change or remove one foliage layer of a terrain as one undoable step. A foliage layer scatters a single-mesh model (the geometry must sit on the file's root node) where its density map is painted; instances are resolved at runtime around the camera. Omit layer_index to append a new layer; give it to change that layer, or with remove to delete it. Fields left out keep their value (or the default on a new layer). Model and map paths must be inside the assets directory.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Terrain entity id")},
                {"entity_name", stringSchema("Terrain entity name, used only when entity_id is omitted")},
                {"layer_index", integerSchema("Foliage layer to change or remove. Omit to append a new layer")},
                {"remove", boolSchema("True removes the layer at layer_index")},
                {"mesh_path", stringSchema("Project-relative glTF/GLB/OBJ model to scatter")},
                {"density_map_path", stringSchema("Project-relative grayscale density map, stretched over the whole terrain")},
                {"density", numberSchema("Instances per square world unit where the density map is white")},
                {"min_scale", numberSchema("Smallest random uniform scale")},
                {"max_scale", numberSchema("Largest random uniform scale")},
                {"rotation_jitter", numberSchema("Share of a full turn of random yaw, 0-1")},
                {"align_to_normal", numberSchema("0 stands instances upright, 1 lays them along the surface")},
                {"min_slope", numberSchema("Lowest ground slope in degrees")},
                {"max_slope", numberSchema("Steepest ground slope in degrees")},
                {"min_height", numberSchema("Lowest ground height, normalized against the terrain maxHeight")},
                {"max_height", numberSchema("Highest ground height, normalized against the terrain maxHeight")},
                {"draw_distance", numberSchema("Distance from the camera where instances stop drawing")},
                {"min_draw_distance", numberSchema("Distance from the camera inside which instances are skipped (0 = none). A copy of a layer with a simpler mesh, min_draw_distance near the original's draw_distance and a longer draw_distance becomes its far level of detail")},
                {"seed", integerSchema("Random seed of the scatter")},
                {"cast_shadows", boolSchema("Whether the instances cast shadows")},
                {"wind_sway", numberSchema("How far the tips bend in 10 m/s of scene wind (scene property wind), 0 = still")},
                {"collision_radius", numberSchema("Radius of the solid capsule of each instance, in the size of the model, for trunks and boulders. 0 = things pass through. Needs a collision body on the terrain (add_terrain_collision), which takes the whole layer when play starts, whatever the draw distance")},
                {"collision_height", numberSchema("Height of that capsule from the foot of the instance, 0 makes a sphere at the foot. Default 2")},
                {"shader_path", stringSchema("Project-relative mesh shader file (.glsl or .shader) the instances draw with, or an engine one. Empty draws with the engine's wind shader when wind_sway is above 0. The layer sets the file's windSway and windSwayHeight parameters; shader_values gives its other parameters, and its offsets are not clamped")},
                {"shader_values", Json{{"type", "object"}, {"description", "Values of that file's #pragma param parameters by name, each a number or {x, y}, {x, y, z} or {x, y, z, w}. The ones not named stay, null goes back to the declared default"}}},
                {"lod_bias", numberSchema("Scales how far the instances keep the detail of their mesh: above 1 longer, below 1 shorter. Default 1")}
            }),
            false
        },
        {
            "create_terrain_blendmap",
            "Create an undoable RGB terrain blendmap texture with constant channel values.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Terrain entity id")},
                {"entity_name", stringSchema("Terrain entity name, used only when entity_id is omitted")},
                {"resolution", integerSchema("Square blendmap resolution, 2-2048. Defaults to terrain heightmap setting")},
                {"red", numberSchema("Red channel 0-1")},
                {"green", numberSchema("Green channel 0-1")},
                {"blue", numberSchema("Blue channel 0-1")}
            }),
            false
        },
        {
            "add_terrain_collision",
            "Add Body3DComponent to a terrain entity and configure a height-field shape when supported.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Terrain entity id")},
                {"entity_name", stringSchema("Terrain entity name, used only when entity_id is omitted")}
            }),
            false
        },
        {
            "check_cpp_build_tools",
            "Check whether this machine has what C++ scripts need to build: CMake and a C++ compiler this editor can load, from the choice in Editor Settings > Desktop. It only finds the tools; the first play after writing a C++ script proves they compile.",
            objectSchema({}),
            true
        },
        {
            "create_script",
            "Create a Lua or C++ script file from a minimal template, attach it to an entity, and update ScriptComponent. Keep the language a project's scripts already use; in one with none yet, prefer C++ once check_cpp_build_tools finds the tools. Lua scripts are returned tables with init(), self.scene, and self.entity. C++ scripts use flat headers (\"Mesh.h\", \"ScriptBase.h\"); for mesh/cube behavior prefer cpp_subclass extending Mesh and unregister engine events in destructors.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"type", stringSchema("lua, cpp_subclass, or cpp_script_class")},
                {"class_name", stringSchema("Class/module name")},
                {"target_dir", stringSchema("Safe project-relative target directory. Defaults to scripts, inside the Lua directory for a Lua script, which loads only from there")}
            }, {"type", "class_name"}),
            false
        },
        {
            "attach_script",
            "Attach an existing Lua or C++ script to an entity ScriptComponent as a new entry. Use it only for a script the entity does not have yet; to rename or repoint a script it already has, use update_script_entry.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"type", stringSchema("lua or cpp")},
                {"class_name", stringSchema("Class/module name")},
                {"path", stringSchema("Safe project-relative .lua or .cpp path, a .logic graph with type lua, or a file of a plugin's script type with type lua or cpp, as its plugin makes it")},
                {"header_path", stringSchema("Safe project-relative header path for C++ scripts")}
            }, {"type", "class_name", "path"}),
            false
        },
        {
            "update_script_entry",
            "Rename the class of a script an entity already has, or repoint it at other files. Use this after renaming a script file or its class; it edits the attachment in place instead of adding a second one. Entries come from inspect_component on ScriptComponent.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"index", integerSchema("Script entry index")},
                {"class_name", stringSchema("Current class name of the entry, used when index is omitted")},
                {"path", stringSchema("Current source or header path of the entry, used when index and class_name are omitted")},
                {"new_class_name", stringSchema("New class/module name")},
                {"new_path", stringSchema("New safe project-relative .lua or .cpp path")},
                {"new_header_path", stringSchema("New safe project-relative header path, C++ entries only")}
            }),
            false
        },
        {
            "remove_script_entry",
            "Detach one script from an entity ScriptComponent. The script files are kept; delete them with delete_resource when they are no longer used.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"index", integerSchema("Script entry index")},
                {"class_name", stringSchema("Class name of the entry, used when index is omitted")},
                {"path", stringSchema("Source or header path of the entry, used when index and class_name are omitted")}
            }),
            false
        },
        {
            "update_script_file",
            "Replace an existing project script file with complete content and refresh attached ScriptComponent properties. Lua content must use Doriax table modules, not Dori.Script or editor property paths. For Mesh/Shape color use Shape(self.scene, self.entity) and setColor(1,0,0,1) or setColor(Vector4(1,0,0,1)). Choose update timing correctly in both Lua and C++: onUpdate is for variable-frame non-physics logic, while continuous forces and torques must use onFixedUpdate and must not be multiplied by delta time. Size forces from the body's real mass, not from a guessed magnitude: 3D mass is shape volume * density (default density 1000 kg/m3), while 2D mass is shape area * density (default density 1), so never carry the 3D default over to a 2D body. C++ content must use flat quoted headers (\"Mesh.h\", not <core/Mesh.h>), cpp_subclass + setColor for mesh entities, REGISTER_ENGINE_EVENT with the appropriate update event, and matching destructor cleanup with UNREGISTER_ENGINE_EVENT.",
            objectSchema({
                {"path", stringSchema("Existing safe project-relative script path. Allowed extensions: .lua, .cpp, .h, .hpp")},
                {"content", stringSchema("Complete replacement file contents")},
                {"reason", stringSchema("Short reason shown in the approval preview")}
            }, {"path", "content"}),
            false
        },
        {
            "create_source_file",
            "Create a NEW C++ source or header that belongs to no entity: a helper class, a shared utility, or any library code scripts include. It never touches a ScriptComponent, so use create_script instead when the class is a script an entity runs. A source only reaches the build when it lives under a project script directory (get_project_summary reports script_dirs) or when an attached script includes it; the result says which case applies. Change the file afterwards with update_script_file.",
            objectSchema({
                {"path", stringSchema("New safe project-relative file path. Allowed extensions: .h, .hpp, .cpp")},
                {"content", stringSchema("Complete file contents")},
                {"reason", stringSchema("Short reason shown in the approval preview")}
            }, {"path", "content"}),
            false
        },
        {
            "set_project_script_dirs",
            "Replace the project C++ script directories. Each one becomes an include directory, and every source under it is compiled without a script component referencing it. Read the current list from get_project_summary (script_dirs) and pass the complete new list: entries it reported can be passed back verbatim, omitting one removes that root, and an empty list clears them all. A root you ADD must be a project-relative directory that already exists (create it with create_folder first); the project root itself and directories outside the project are added by the user in Project Settings.",
            objectSchema({
                {"directories", {
                    {"type", "array"},
                    {"description", "Complete list of safe project-relative directories to use as C++ script roots"},
                    {"items", {{"type", "string"}}}
                }}
            }, {"directories"}),
            false
        },
        {
            "set_project_asset_dirs",
            "Change the project's assets, Lua and terrain maps directories (Project Settings > Directories); a field left out keeps its value. Asset paths in scenes are relative to the assets directory and require() names to the Lua directory, and an export ships what is inside them. The editor moves every file the project references into the new directory, keeping its layout, and rewrites the references in all scenes, bundles and materials, saving them. Files nothing references, such as ones scripts load by path or Lua modules loaded with require, stay where they are. The scenes lose their undo history. Refused while a model is loading. Read the current values from get_project_summary (assets_dir, lua_dir, terrain_maps_dir).",
            objectSchema({
                {"assets_dir", stringSchema("Project-relative assets directory, e.g. assets, or . for the project root. Created when missing")},
                {"lua_dir", stringSchema("Project-relative Lua directory, e.g. scripts, or . for the project root. Created when missing")},
                {"terrain_maps_dir", stringSchema("Folder inside the assets directory where the Terrain Editor writes its maps, e.g. terrain/maps (default terrain_maps). The maps the editor made in the old folder move there, with their references")}
            }),
            false
        },
        {
            "set_project_cxx_standard",
            "Set the project's C++ language standard (" + cxxStandardList() + "). The next play or export builds with it, and an export compiles the engine with it too. Read the current value from get_project_summary (cxx_standard). Do not edit CMAKE_CXX_STANDARD in the generated CMakeLists.txt.",
            objectSchema({
                // Gemini rejects integer enums.
                {"cxx_standard", integerSchema("C++ standard year: " + cxxStandardList())}
            }, {"cxx_standard"}),
            false
        },
        {
            "set_project_logic_language",
            "Set what the project's logic graphs (.logic) are written as: lua, which runs at once, or cpp, compiled with the C++ scripts when play starts and in exports. A graph with a language of its own keeps it (edit_graph language). Read the current value from get_project_summary (logic_language).",
            objectSchema({
                {"language", stringSchema("lua or cpp")}
            }, {"language"}),
            false
        },
        {
            "update_project_build_file",
            "Write ProjectBuild.cmake at the project root: the optional CMake hook carrying extra include directories, libraries, and compile definitions. The generated CMakeLists.txt is rewritten on every build, so it is never the place for custom build settings and the user must never be asked to edit it. Attach settings to ${DORIAX_TARGET} instead of a literal target name (it differs between the editor and exported builds) and use ${DORIAX_SCRIPTS_DIR} as the root of script paths. This replaces the whole file, so read the current one with read_resource_file first and keep the settings it already has.",
            objectSchema({
                {"content", stringSchema("Complete replacement contents of ProjectBuild.cmake")},
                {"reason", stringSchema("Short reason shown in the approval preview")}
            }, {"content"}),
            false
        },
        {
            "create_bundle_from_entity",
            "Create a .bundle from an entity hierarchy through CreateEntityBundleCmd. The hierarchy becomes the bundle's first instance; place more copies, in this scene or others, with import_bundle_instance.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Root entity id")},
                {"entity_name", stringSchema("Root entity name, used only when entity_id is omitted")},
                {"bundle_path", stringSchema("Safe project-relative .bundle output path")}
            }, {"bundle_path"}),
            false
        },
        {
            "import_bundle_instance",
            "Import a .bundle file as a scene instance through ImportEntityBundleCmd. It returns instance_root_id, the new entity holding the bundle's members: move, rotate or rename the instance through it. Set BundleComponent onDemand on that root for an instance the game only creates with BundleManager::loadBundle(scene, root).",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"bundle_path", stringSchema("Safe project-relative .bundle path")},
                {"parent_id", integerSchema("Optional parent entity id")}
            }, {"bundle_path"}),
            false
        },
        {
            "add_entity_to_bundle",
            "Insert an entity into an existing bundle through AddEntityToBundleCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"bundle_root_id", integerSchema("Bundle root/parent entity id")}
            }, {"bundle_root_id"}),
            false
        },
        {
            "remove_entity_from_bundle",
            "Remove a bundle member entity from its bundle through RemoveEntityFromBundleCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")}
            }),
            false
        },
        {
            "make_bundle_component_unique",
            "Convert a shared bundle component into a local override through ComponentToBundleLocalCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Component name")}
            }, {"component"}),
            false
        },
        {
            "revert_bundle_component",
            "Revert a local bundle component override back to the shared bundle through ComponentToBundleSharedCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Component name")}
            }, {"component"}),
            false
        },
        {
            "set_standalone_bundle",
            "Add or remove a .bundle in the project standalone list. A bundle no scene instantiates is only built and registered while it is listed, so scripts can spawn it by name with BundleManager. Bundles a scene instantiates are always built and are not listed.",
            objectSchema({
                {"bundle_path", stringSchema("Safe project-relative .bundle path")},
                {"standalone", boolSchema("true to list the bundle, false to remove it. Default true")}
            }, {"bundle_path"}),
            false
        },
        {
            "export_project",
            "Run the editor export pipeline for the selected graphic backends.",
            objectSchema({
                {"target_dir", stringSchema("Output directory. Must be outside or separate from project source")},
                {"backends", stringSchema("Comma-separated graphic backends the shaders are compiled for: opengl, opengles, d3d11, metal-macos, metal-ios, vulkan, all")},
                {"start_scene_id", integerSchema("Optional startup scene id override")},
                {"overwrite", boolSchema("true to export into a target_dir that is not empty, such as an earlier export. Files with the same name are replaced; the others stay, and the ones of removed scenes or scripts may break the build")}
            }, {"target_dir"}),
            false
        },
        {
            "set_export_shaders",
            "Edit the shader variants every export adds to or leaves out of what the saved scenes use (project.yaml export.shaderAdditions/shaderExclusions, the overrides the Export window lists), and return both lists. An export ships the shaders each scene lists: those of its saved state and those a Play found, so a variant that appears only at runtime, such as a script toggling Scene.gtaoEnabled or ssrEnabled, must be drawn in a Play or added here, or its meshes fail to load in the exported game. The result also has unused, the listed variants that the open scenes do not use as they are: a Play found them, or a setting has changed since. A spec is type or type:properties with a decimal or 0x property mask or property names, as scene files and the shaders command write them: mesh:4184, mesh:Uv1,Nor, gtao, gbuffer:12. A shader file follows @: mesh:8@shaders/wind.glsl. A built-in lit mesh variant (property bit 3), also one with only a shader file, ships with its bit 28 twin, so every field applies to both. Call with no arguments to read the lists.",
            objectSchema({
                {"add", {{"type", "array"}, {"description", "Specs to add to the additions (taken out of the exclusions)"}, {"items", {{"type", "string"}}}}},
                {"remove", {{"type", "array"}, {"description", "Specs to take out of the additions"}, {"items", {{"type", "string"}}}}},
                {"exclude", {{"type", "array"}, {"description", "Specs no export should ship (taken out of the additions)"}, {"items", {{"type", "string"}}}}},
                {"include", {{"type", "array"}, {"description", "Specs to take out of the exclusions"}, {"items", {{"type", "string"}}}}},
                {"clear", boolSchema("Empty both lists before applying the other fields")},
                {"forget_unused", boolSchema("Take the unused variants out of the scenes' lists. Save the scenes, then play them to find again those that scripts turn on")}
            }),
            false
        },
        {
            "generate_shaders",
            "Generate selected shaders using the editor shader builder.",
            objectSchema({
                {"target_dir", stringSchema("Output directory")},
                {"backends", stringSchema("Comma-separated graphic backends to compile for: opengl, opengles, d3d11, metal-macos, metal-ios, vulkan, all")},
                {"format", stringSchema("binary, header, or json")}
            }, {"target_dir"}),
            false
        },
        {
            "write_shader_file",
            "Write a project-relative .glsl shader file: one a material, a component, a scene default or a post-process pass uses (it starts with \"#pragma shader <type>\" and fills hooks), or a file one of them includes. Read an existing file first with read_resource_file. Shader files declare their values with #pragma lines, never with uniform blocks or texture declarations of their own. Saving rebuilds every shader that uses the file.",
            objectSchema({
                {"path", stringSchema("Existing or new safe project-relative path. Must end in .glsl")},
                {"content", stringSchema("Complete replacement file contents")},
                {"reason", stringSchema("Short reason shown in the approval preview")}
            }, {"path", "content"}),
            false
        },
        {
            "list_graph_node_types",
            "List the node types graphs are built from: shader graphs (.shader), or with graph_type script the logic graphs (.logic) that write Lua scripts. A script's nodes are events (event/..., each a method of the script), flow (branch, loops, sequence), variables, values, math, and one node per method and property of the engine's Lua API (call/Class.method, get/Class.property, set/Class.property), which are listed only by search or with a class as category; a node with execution pins runs in the order they are linked, the others are values read where they are used, and an unlinked self input is the script's own entity. For shaders, graph_type keeps the ones a graph of that type takes (mesh, ui, points, lines, sky, water, postprocess or function). With search (matched against ids, names, categories and descriptions) or category, each entry is complete: inputs with their types and defaults, outputs, settings with their options, where the node runs. Without them the list is short, one line of pins per node, so search for the nodes you mean to use. Pin types are float, vec2, vec3, vec4, int, bool, color (a vec4), texture2D, textureCube and dynamic, which takes the smallest vector linked into the node; numbers convert into each other. An input default such as @uv1 reads that field of the hook's context. Each graph has one output node (output/<type>), whose inputs fill the shader's hooks; the Mesh Output's Light input fills getLight, what each light adds in place of the built-in shading, with the Light node's direction, color and shadow. A function graph (type function) is a part other graphs reuse: its Function Input nodes (function/input, settings name and valueType, Default used when the caller passes nothing) are the values it takes, its Function Output nodes (function/output) the values it gives, and any node fits in it; a Subgraph node (utility/subgraph, setting file) calls it with those names as its pins, and its parameters join the calling graph's by name.",
            objectSchema({
                {"graph_type", stringSchema("Only the nodes a graph of this type takes: mesh, ui, points, lines, sky, water, postprocess or function; script for logic graphs")},
                {"category", stringSchema("Only this category, as Math, Noise, Texture or Effect; for a script also an engine class, as Object or Input")},
                {"search", stringSchema("Words to look for in ids, names, categories and descriptions")}
            }),
            true
        },
        {
            "read_graph",
            "Read a shader graph (.shader) or a logic graph (.logic, a script made of nodes; language says whether it is written as lua or cpp, and include_code returns that script, with a C++ one's header): its type, parameters (the values Properties shows), nodes with their id, type, position, settings and constant inputs, links (from node.pin, or a parameter by name, into node.pin), groups and comments, and whether it compiles, with the node of each error; a Subgraph node lists its pins, its function's inputs and outputs, as On Call and Call Method list those of their method, and a function graph compiles to a preview of its outputs. include_code adds the GLSL file it compiles to. A graph is used where a .glsl shader file is: a material's shader (set_component_property submeshes[N].material.shader), a component's shader, or a post-process pass. Change it with edit_graph.",
            objectSchema({
                {"path", stringSchema("Project-relative .shader or .logic file")},
                {"include_code", boolSchema("Also return the GLSL, or the Lua or C++, the graph compiles to")}
            }, {"path"}),
            true
        },
        {
            "edit_graph",
            "Change a shader graph (.shader) or a logic graph (.logic) with operations applied in order as one step. A logic graph is created with create=true and a .logic path inside the Lua directory, without graph_type, and starts empty: add its events (event/start, event/Engine.onUpdate), link execution from their out pin through the nodes that run (an execution output takes one link, and connecting it again moves it), and feed values into their inputs; add_parameter adds its variables (type float, int, bool, string, vector2, vector3, vector4, color3, color4 or entity; runtime=true keeps one private), which variable/get and variable/set name in their variable setting. It is written as Lua, or as a C++ class where the project's logic_language or the graph's own language (lua, cpp, or project to take the project's) says so; the script is kept by the editor, out of the project's files: attach the graph itself to an entity with attach_script (type lua in both languages, path the .logic as script returns it, class_name as returned). Code Expression and Code nodes hold code in the graph's language. On Call (event/method) makes a method other scripts call, and Call Method (utility/call) calls one of the script that call/EntityRegistry.findScript gives: the method setting of both, as addScore(float points) or bool held(string what), gives the node its pins, and a script finds only those of its own language. Nothing is written when one fails, and the error names it. create=true makes a new graph holding only the output node of graph_type before the operations run, or for a function graph one Function Output. Operations: add_node (type, ref, position); remove (node, or ids); move (node, position); connect (from node.pin, or node.pin.xyz for a swizzle, to node.pin, replacing what fed that input); disconnect (to); set (node, name of a setting or an input, and number_value, vector_value, string_value or bool_value; reset=true drops an input's constant); add_parameter (name, type float, vec2, vec3, vec4, int, color, texture2D or textureCube, a default in a value field, min and max, runtime, description; filter nearest, linear or trilinear and wrap repeat, clamp or mirror for textures, whose default is white, black or normal); set_parameter (name, new_name and the same fields); remove_parameter (name); add_group (text as its title, position, size); add_comment (text, position). A node is named by its id, by output for the output node, or by the ref an add_node of the same call gave it. A Parameter node, or a texture node, takes its parameter by name through set with name parameter or texture; a Subgraph node takes its function graph's path through set with name file, then connects by the function's input and output names. Nodes added without a position are laid out in columns by how far their links are from the output; a group without one frames the nodes the call added, and a comment goes above them. Returns the graph as read_graph does, plus refs with the ids they were given. A graph open in the editor takes the change as one undoable step; one with unsaved edits there is refused. Find node types with list_graph_node_types.",
            objectSchema({
                {"path", stringSchema("Project-relative .shader or .logic file")},
                {"create", boolSchema("Make a new graph at path first: a shader graph holding only the output node of graph_type, or an empty logic graph")},
                {"language", stringSchema("What a logic graph is written as: lua, cpp, or project for the project's logic_language")},
                {"graph_type", stringSchema("Type of the new graph: mesh, ui, points, lines, sky, water, postprocess or function")},
                {"operations", {
                    {"type", "array"},
                    {"description", "Changes, applied in order"},
                    {"items", objectSchema({
                        {"op", stringSchema("add_node, remove, move, connect, disconnect, set, add_parameter, set_parameter, remove_parameter, add_group or add_comment")},
                        {"type", stringSchema("Node type id for add_node, as noise/voronoi; parameter type for add_parameter")},
                        {"ref", stringSchema("Name for what an add makes, for later operations of the call")},
                        {"node", stringSchema("Node id as text, or the ref of a node added earlier in the call")},
                        {"ids", {
                            {"type", "array"},
                            {"description", "Nodes, groups or comments to remove, by id or ref"},
                            {"items", {{"type", "string"}}}
                        }},
                        {"position", vector2Schema("Position on the canvas")},
                        {"size", vector2Schema("Size of a group")},
                        {"from", stringSchema("Link source: node.pin, or node.pin.xyz for a swizzle")},
                        {"to", stringSchema("Input a link goes into: node.pin; with from, disconnect removes that one link of an execution input")},
                        {"name", stringSchema("Setting or input for set; parameter for the parameter operations")},
                        {"new_name", stringSchema("New name of a parameter")},
                        {"number_value", numberSchema("A float or int value")},
                        {"vector_value", {
                            {"type", "array"},
                            {"description", "A vector or color value, 1 to 4 numbers; colors are linear"},
                            {"items", {{"type", "number"}}}
                        }},
                        {"string_value", stringSchema("A choice, a parameter name, a word such as white, or text")},
                        {"bool_value", boolSchema("A bool value")},
                        {"reset", boolSchema("Drop the input's constant, back to its default")},
                        {"min", numberSchema("Lowest value of a float or int parameter")},
                        {"max", numberSchema("Highest value of a float or int parameter")},
                        {"runtime", boolSchema("A parameter scripts set, hidden in Properties")},
                        {"description", stringSchema("A parameter's description")},
                        {"filter", stringSchema("A texture parameter's filter")},
                        {"wrap", stringSchema("A texture parameter's wrap")},
                        {"text", stringSchema("A group's title or a comment's text")}
                    }, {"op"})}
                }},
                {"reason", stringSchema("Short reason shown in the approval preview")}
            }, {"path", "operations"}),
            false
        },
        {
            "inspect_shader_uniforms",
            "List the parameters the shaders of a component or post-process pass declare with #pragma param, each with its type, default, range, description and the value it reads (own, inherited from the scene default shader, else the default), its declared textures (texture true, set through shaderTextures[name] or a pass's texture_name), plus annotation errors as warnings. The file is the shader file of one submesh's material (submesh, 0 when omitted; submesh_count says how many there are) or of a UI/Points/Lines/Sky/Water component, its own or the scene default. Give entity_id/entity_name (component optional, auto-detected) for a Mesh/UI/Points/Lines/Sky/Water component, or pass_index for a scene post-process pass. Use before set_shader_uniform to learn the names.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id of a component with a shader file")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Renderable component name (MeshComponent, UIComponent, PointsComponent, LinesComponent, SkyComponent, WaterComponent). Omit to auto-detect")},
                {"pass_index", integerSchema("Post-process pass index (0 = first pass of the scene chain), instead of an entity")},
                {"submesh", integerSchema("Mesh submesh whose material is read. Default 0")}
            }),
            true
        },
        {
            "set_shader_uniform",
            "Set or remove the value of one #pragma param parameter, by name, as one undoable step and without a shader rebuild. Values live on the component (shaderUniforms), on a mesh's materials (every submesh, or the one given as submesh) or on the post-process pass, kept as a Vector4: give number_value for float/int, vector2_value/vector3_value/vector4_value for vec2/vec3/vec4 and ivec types (ints truncate). Give entity_id/entity_name (component optional) for a Mesh/UI/Points/Lines/Sky/Water component, or pass_index for a scene post-process pass. Set remove=true to drop the value, so the inherited one or the declared default applies again. Names no shader declares are stored but unused; use inspect_shader_uniforms to see the declared parameters.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id of a component with a shader file")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"component", stringSchema("Renderable component name (MeshComponent, UIComponent, PointsComponent, LinesComponent, SkyComponent, WaterComponent). Omit to auto-detect")},
                {"pass_index", integerSchema("Post-process pass index (0 = first pass of the scene chain), instead of an entity")},
                {"name", stringSchema("Uniform member name as declared in the shader block, e.g. amplitude or tint")},
                {"number_value", numberSchema("Value for a float or int member")},
                {"vector2_value", vector2Schema("Value for a vec2 member")},
                {"vector3_value", vector3Schema("Value for a vec3 member")},
                {"vector4_value", vector4Schema("Value for a vec4 member")},
                {"submesh", integerSchema("Mesh submesh whose material takes the value. Omit for every submesh")},
                {"remove", boolSchema("Remove the stored value instead of setting one")}
            }, {"name"}),
            false
        },
        {
            "list_post_process_passes",
            "List a scene's post-process chain in the order it runs: each pass with its index, shader (a project-relative .glsl or .shader graph, empty = the built-in passthrough), enabled flag, stored parameter values and textures. Use inspect_shader_uniforms with pass_index to see what a pass's shader declares.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")}
            }),
            true
        },
        {
            "set_post_process_pass",
            "Change a scene's post-process chain, the fullscreen passes run over its finished image, as one undoable step; returns the chain after it. action add inserts a pass at pass_index (the end when omitted) using shader, or the built-in passthrough when shader is omitted; remove deletes the pass at pass_index; move takes it to to_index (passes run from index 0); set changes its shader (which clears its values and textures), enabled, and one texture with texture_name and texture_path. A pass's shader is a .glsl written with write_shader_file: \"#pragma shader postprocess\", then after \"#pragma stage fragment\" vec4 getColor(FragmentContext context, vec4 color), where color is the scene at this pixel and the result replaces it, both linear; FragmentContext has uv (0 at the top left) and pixel, and the hook can call vec4 sceneColor(vec2 uv) (the previous pass, linear), float sceneDepth(vec2 uv) (distance from the eye in world units, the far plane where nothing was drawn), vec3 sceneNormal(vec2 uv) (world space, needs SSR on) and float sceneOcclusion(vec2 uv) (GTAO, 1 without it); an input is bound only when the file calls its function. Set parameter values with set_shader_uniform and pass_index. The chain runs on the scene's active camera and is skipped while the scene is drawn as a layer.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"action", stringSchema("add, remove, move, or set. Defaults to set")},
                {"pass_index", integerSchema("Pass index (0 = first pass of the chain). Required except for add, which appends when it is omitted")},
                {"to_index", integerSchema("New index of the pass, for move")},
                {"shader", stringSchema("Project-relative postprocess shader file, a .glsl starting with \"#pragma shader postprocess\" or a .shader graph, or an engine one: shaders/vignette.glsl, shaders/film_grain.glsl, shaders/scanlines.glsl, shaders/chromatic_aberration.glsl, shaders/crt.glsl, shaders/vhs.glsl, shaders/depth_of_field.glsl, shaders/outline.glsl, shaders/pixelate.glsl, shaders/color_adjustments.glsl, shaders/sharpen.glsl or shaders/antialiasing.glsl; empty = the built-in passthrough")},
                {"enabled", boolSchema("Whether the pass runs")},
                {"texture_name", stringSchema("For set: a texture the pass's shader declares with #pragma param texture2D")},
                {"texture_path", stringSchema("For set with texture_name: the image, project-relative inside the assets directory; empty clears it")}
            }),
            false
        },
        {
            "search_curated_assets",
            "Search curated model sources. Sketchfab search is metadata-only without user OAuth; Poly Haven API requires a unique User-Agent and may need licensing for commercial API use.",
            objectSchema({
                {"provider", stringSchema("polyhaven or sketchfab")},
                {"query", stringSchema("Search text")},
                {"max_results", integerSchema("Maximum number of assets to return, 1-12")}
            }, {"provider", "query"}),
            true
        },
        {
            "download_curated_asset",
            "Download a reviewed direct model URL into project assets, write attribution metadata, and optionally import it into the scene. A .gltf also downloads the buffers and textures it references. Archives are rejected in v1 unless an extractor is added.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"provider", stringSchema("Asset provider name")},
                {"asset_id", stringSchema("Provider asset id")},
                {"title", stringSchema("Asset title")},
                {"author", stringSchema("Author name")},
                {"license", stringSchema("License name or URL")},
                {"source_url", stringSchema("Provider asset page URL")},
                {"download_url", stringSchema("Direct HTTPS URL for a .glb, .gltf, .obj, or .fbx file")},
                {"slug", stringSchema("Filesystem-safe asset slug")},
                {"entity_name", stringSchema("Optional imported entity name")},
                {"position", vector3Schema("Optional import position")}
            }, {"provider", "asset_id", "title", "source_url", "download_url"}),
            false
        },
        {
            "read_resource_file",
            "Read a text project resource such as scripts, materials, scenes, shaders, or config files.",
            objectSchema({
                {"path", stringSchema("Safe project-relative file path")}
            }, {"path"}),
            true
        },
        {
            "inspect_scene",
            "Read scene metadata, child scenes, main camera, and supported scene properties.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")}
            }),
            true
        },
        {
            "set_main_camera",
            "Set or clear the scene main camera through SetMainCameraCmd.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Camera entity id")},
                {"entity_name", stringSchema("Camera entity name, used only when entity_id is omitted")},
                {"clear", boolSchema("When true, clear the main camera")}
            }),
            false
        },
        {
            "open_scene",
            "Open a .scene file from the project and select it in the editor.",
            objectSchema({
                {"scene_path", stringSchema("Safe project-relative .scene path")},
                {"close_previous", boolSchema("When true, close the previously selected scene tab")},
                {"discard_changes", boolSchema("When true, a scene already open or shown inline is read again from its file, losing its unsaved changes")}
            }, {"scene_path"}),
            false
        },
        {
            "select_scene",
            "Select an already-open scene tab in the editor.",
            objectSchema({
                {"scene_id", integerSchema("Scene id to select")}
            }, {"scene_id"}),
            false
        },
        {
            "close_scene",
            "Close an open scene tab; the scene stays in the project. Refused while a scene plays, for the last open tab, and for a scene with unsaved changes unless discard_changes is set.",
            objectSchema({
                {"scene_id", integerSchema("Scene id to close")},
                {"discard_changes", boolSchema("Close without saving: the unsaved changes of the scene are lost, and a scene that was never saved is gone")}
            }, {"scene_id"}),
            false
        },
        {
            "regenerate_mesh_geometry",
            "Replace an entity's mesh with a generated primitive through MeshChangeCmd. Rejected for geometry rebuilt on load: a model file, sprite, tilemap, mesh polygon, or terrain. Every parameter not given falls back to its default rather than keeping the mesh's current value.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Mesh entity id")},
                {"entity_name", stringSchema("Mesh entity name, used only when entity_id is omitted")},
                {"geometry_type", stringSchema("plane, box, sphere, cylinder, capsule, torus, or wall")},
                {"plane_width", numberSchema("Plane width")},
                {"plane_depth", numberSchema("Plane depth")},
                {"plane_tiles", integerSchema("Plane tile count")},
                {"plane_segments", integerSchema("Subdivisions per side of a plane (1 to 255), which a SoftBody3DComponent needs to bend it. Only for type plane; cloth3d always has 20")},
                {"wall_width", numberSchema("Wall width")},
                {"wall_height", numberSchema("Wall height")},
                {"wall_tiles", integerSchema("Wall tile count")},
                {"box_width", numberSchema("Box width")},
                {"box_height", numberSchema("Box height")},
                {"box_depth", numberSchema("Box depth")},
                {"box_tiles", integerSchema("Box tile count")},
                {"sphere_radius", numberSchema("Sphere radius")},
                {"sphere_slices", integerSchema("Sphere slices")},
                {"sphere_stacks", integerSchema("Sphere stacks")},
                {"cylinder_base_radius", numberSchema("Cylinder base radius")},
                {"cylinder_top_radius", numberSchema("Cylinder top radius")},
                {"cylinder_height", numberSchema("Cylinder height")},
                {"cylinder_slices", integerSchema("Cylinder slices")},
                {"cylinder_stacks", integerSchema("Cylinder stacks")},
                {"capsule_base_radius", numberSchema("Capsule base radius")},
                {"capsule_top_radius", numberSchema("Capsule top radius")},
                {"capsule_height", numberSchema("Capsule height")},
                {"capsule_slices", integerSchema("Capsule slices")},
                {"capsule_stacks", integerSchema("Capsule stacks")},
                {"torus_radius", numberSchema("Torus radius")},
                {"torus_ring_radius", numberSchema("Torus ring radius")},
                {"torus_sides", integerSchema("Torus sides")},
                {"torus_rings", integerSchema("Torus rings")}
            }),
            false
        },
        {
            "delete_scene",
            "Remove a saved scene from the project through project command history. Cannot remove the last scene.",
            objectSchema({
                {"scene_id", integerSchema("Scene id to remove")}
            }, {"scene_id"}),
            false
        },
        {
            "save_project",
            "Save the project file and project metadata. A temporary project (get_project_summary path under the system temp folder) is lost unless saved with path, which moves it there.",
            objectSchema({
                {"path", stringSchema("Absolute directory to move a temporary project to; it must be empty or not exist yet")},
                {"name", stringSchema("New project name, used with path")}
            }),
            false
        },
        {
            "set_project_settings",
            "Change project display, loading, splash, icon, phone orientation, physics and web page settings; fields left out keep their value. The canvas is the game's coordinate space in points (2D scenes and UI are laid out on it) and scaling_mode fits it to the window: fitwidth, fitheight, expand (the whole canvas stays visible and the longer side shows more), letterbox (the whole canvas stays visible, with bars), crop, stretch, or native. The loading scene is shown by SceneManager while loadScene switches scenes. The web fields shape the page of a web export.",
            objectSchema({
                {"canvas_width", integerSchema("Canvas width in points")},
                {"canvas_height", integerSchema("Canvas height in points")},
                {"scaling_mode", stringSchema("fitwidth, fitheight, expand, letterbox, crop, stretch, or native")},
                {"texture_strategy", stringSchema("none or resize. resize scales non-power-of-two textures to a power of two; fit is a deprecated name of resize. The editor applies it when the project is reopened")},
                {"vulkan_upload_budget_mib", integerSchema("Vulkan staging budget per in-flight frame, 16 to 256 MiB. Defaults to 32. Requires editor restart.")},
                {"max_anisotropy", integerSchema("Samples of textures with the linear_mipmap_anisotropic filter, as terrain maps are by default: 1 (off), 2, 4, 8 or 16. The editor applies it when the project is reopened")},
                {"text_styles", {
                    {"type", "array"},
                    {"description", "Looks the rich texts of the project share, the whole list: [style=name] in a text stands for the tags"},
                    {"items", objectSchema({
                        {"name", stringSchema("Name of the style")},
                        {"tags", stringSchema("BBCode tags, as [b][color=gold]")}
                    }, {"name", "tags"})}
                }},
                {"input_actions", {
                    {"type", "array"},
                    {"description", "The input actions, the whole list: names scripts ask for whatever the device, as Input.isActionPressed(\"Jump\"). The value of one is the sum of its inputs, from -1 to 1"},
                    {"items", objectSchema({
                        {"name", stringSchema("Name of the action, as Jump or MoveX")},
                        {"inputs", {
                            {"type", "array"},
                            {"description", "Names of Input's constants, as KEY_SPACE, MOUSE_BUTTON_LEFT, GAMEPAD_BUTTON_A or GAMEPAD_AXIS_LEFT_X. A - in front counts one the opposite way: MoveX takes -KEY_A and KEY_D"},
                            {"items", {{"type", "string"}}}
                        }}
                    }, {"name", "inputs"})}
                }},
                {"window_width", integerSchema("Desktop window width in pixels")},
                {"window_height", integerSchema("Desktop window height in pixels")},
                {"vsync", boolSchema("Synchronize Play mode and supported desktop builds to the display refresh rate")},
                {"loading_scene_id", integerSchema("Scene shown while a scene loads, 0 for none")},
                {"loading_delay", numberSchema("Seconds the loading scene covers the old scene before it is replaced")},
                {"loading_timeout", numberSchema("Seconds without load progress before a load stops waiting")},
                {"async_loading", boolSchema("Load files on worker threads, or over several frames on the Web without threads, while the loading scene is shown")},
                {"web_resize_canvas", boolSchema("Web export: the canvas fills the browser window")},
                {"web_hide_emscripten_ui", boolSchema("Web export: hide the Emscripten logo, status and console around the canvas")},
                {"web_max_pixel_ratio", numberSchema("Web export: most pixels drawn per CSS pixel on phones and HiDPI screens, 1 or more. Lower costs less GPU time")},
                {"window_icon", stringSchema("Icon of the desktop window: project-relative path of an image, a square PNG. This and the other images: empty goes back to the default")},
                {"web_favicon", stringSchema("Icon of the browser tab of a web export")},
                {"macos_icon", stringSchema("Icon of the macOS app")},
                {"ios_icon", stringSchema("Icon of the iOS app")},
                {"android_icon", stringSchema("Launcher icon of the Android app")},
                {"android_icon_foreground", stringSchema("Foreground of the adaptive icon of Android, with android_icon_background")},
                {"android_icon_background", stringSchema("Background of the adaptive icon of Android")},
                {"ios_orientation", stringSchema("any, portrait or landscape")},
                {"android_orientation", stringSchema("unspecified, portrait, landscape, sensorPortrait, sensorLandscape or fullSensor")},
                {"splash_enabled", boolSchema("Show a splash screen while the first scene loads, in Play and exports")},
                {"splash_logo", stringSchema("Image of the splash screen, the Doriax logo when empty")},
                {"splash_background", vector3Schema("Color behind the logo, sRGB from 0 to 1")},
                {"splash_duration", numberSchema("Shortest time the splash stays, in seconds")},
                {"compress_images", boolSchema("Export the PNG, BMP, TGA and PSD images as WebP under the names they have, for a smaller download")},
                {"image_quality", integerSchema("Quality of compress_images, from 1 to 100. 100, the default, keeps every pixel; 85 is much smaller. The maps of materials and terrains that are no color, as normal and metallic ones, and the textures of shader parameters always keep every pixel")},
                {"physics_2d", boolSchema("Compile the 2D physics into builds of the project. On by default; off makes a smaller export of a project without 2D bodies")},
                {"physics_3d", boolSchema("Compile the 3D physics into builds of the project, the same way")},
                {"lua", boolSchema("Compile Lua into builds of the project. On by default; off makes a much smaller export of a project with C++ scripts only")}
            }),
            false
        },
        {
            "create_project",
            "Create a new project in an empty or new directory and open it in place of the current one, which must have no unsaved changes. It starts with an unsaved 3D scene named New Scene, and with its assets and Lua directories at the project root: give them their own folders with set_project_asset_dirs before adding files, so exports ship only the game's files. Later calls wait until it has loaded.",
            objectSchema({
                {"path", stringSchema("Absolute directory for the project; it must be empty or not exist yet")},
                {"name", stringSchema("Project name. Defaults to the directory name")}
            }, {"path"}),
            false,
            true
        },
        {
            "open_project",
            "Open an existing project directory (one holding project.yaml) in place of the current one, which must have no unsaved changes. Later calls wait until it has loaded.",
            objectSchema({
                {"path", stringSchema("Absolute project directory")}
            }, {"path"}),
            false,
            true
        },
        {
            "copy_resource",
            "Copy a project file or directory to another project directory through CopyFileCmd. A taken name gets a numbered copy (name_2.ext); the result's path field says where it went.",
            objectSchema({
                {"source_path", stringSchema("Safe project-relative source file or directory path")},
                {"target_dir", stringSchema("Safe project-relative destination directory, or . for the project root")}
            }, {"source_path", "target_dir"}),
            false
        },
        {
            "update_material_file",
            "Validate and replace an existing .material file with complete YAML content through project command history. Texture paths inside the file are stored relative to the project assets directory, so keep the form read_resource_file returned.",
            objectSchema({
                {"path", stringSchema("Existing safe project-relative .material path")},
                {"content", stringSchema("Complete replacement file contents")},
                {"reason", stringSchema("Short reason shown in the approval preview")}
            }, {"path", "content"}),
            false
        },
        {
            "set_component_properties",
            "Set multiple supported component properties atomically through MultiPropertyCmd. Color properties are stored linear, while the Properties panel and C++ setters such as Image::setColor take sRGB: store each sRGB channel c as pow(c, 2.2) (Color::sRGBToLinear), keeping alpha. SkyComponent color, and ParticlesComponent or ColorActionComponent colors while their useSRGB is true, are stored sRGB: pass them unchanged.",
            objectSchemaFromProperties(propertyValueFields({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"properties", {
                    {"type", "array"},
                    {"description", "Property changes. Each item needs component, property, and one typed value field."},
                    {"items", objectSchemaFromProperties(propertyValueFields({
                        {"component", stringSchema("Component name")},
                        {"property", stringSchema("Property path")}
                    }), {"component", "property"})}
                }}
            }), {"properties"}),
            false
        },
        {
            "query_entities",
            "Read many entities at once: the ids of the scene's entities that have every listed component, and for each field one value per entity, in the same order as entity_ids. Use it before set_entities_properties to change many entities as one step. A field is \"component.property\", such as \"transform.position\"; A property an entity lacks fails the query. revision is a text that changes with every command of the editor.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"components", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Component names the entities must all have, e.g. [\"transform\", \"light\"]. Omit for every entity"}}},
                {"fields", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Values to read, each \"component.property\"; its component is required of the entities too"}}},
                {"selected", boolSchema("When true, only among the entities selected in the scene")}
            }),
            true
        },
        {
            "set_entities_properties",
            "Set properties of many entities as one validated step of the command history: one undo restores them all. Nothing changes when any entity, field or value is wrong. Values use the shapes query_entities returns. Colors follow the rules of set_component_property.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"revision", stringSchema("The revision query_entities returned: the call fails when the project changed since")},
                {"entity_ids", {{"type", "array"}, {"items", {{"type", "integer"}}}, {"description", "The entities to change"}}},
                {"properties", {
                    {"type", "array"},
                    {"description", "Each item has field, as \"component.property\", and either values, one per entity in the order of entity_ids, or value, the same for all."},
                    {"items", {{"type", "object"}, {"properties", {
                        {"field", stringSchema("\"component.property\", e.g. \"transform.position\"")},
                        {"values", {{"type", "array"}, {"description", "One value per entity"}}},
                        {"value", {{"description", "One value for every entity"}}}
                    }}, {"required", Json::array({"field"})}}}
                }}
            }, {"entity_ids", "properties"}),
            false
        },
        {
            "add_tilemap_tile",
            "Add a tile instance to a TilemapComponent using a tile rect index.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Tilemap entity id")},
                {"entity_name", stringSchema("Tilemap entity name, used only when entity_id is omitted")},
                {"rect_index", integerSchema("Tile rect index in tilesRect")},
                {"position", vector2Schema("Optional tile position")},
                {"width", numberSchema("Optional tile width override")},
                {"height", numberSchema("Optional tile height override")}
            }, {"rect_index"}),
            false
        },
        {
            "remove_tilemap_tile",
            "Remove a tile from a TilemapComponent by tile index.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Tilemap entity id")},
                {"entity_name", stringSchema("Tilemap entity name, used only when entity_id is omitted")},
                {"tile_index", integerSchema("Tile index to remove")}
            }, {"tile_index"}),
            false
        },
        {
            "duplicate_tilemap_tile",
            "Duplicate a tile in a TilemapComponent by tile index.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Tilemap entity id")},
                {"entity_name", stringSchema("Tilemap entity name, used only when entity_id is omitted")},
                {"tile_index", integerSchema("Tile index to duplicate")}
            }, {"tile_index"}),
            false
        },
        {
            "add_animation_action",
            "Add an action frame to an AnimationComponent timeline.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Animation entity id")},
                {"entity_name", stringSchema("Animation entity name, used only when entity_id is omitted")},
                {"start_time", numberSchema("Action start time")},
                {"duration", numberSchema("Action duration. 0 or omitted = auto (the action's own duration)")},
                {"track", integerSchema("Timeline track index")},
                {"action_entity_id", integerSchema("Action entity id")},
                {"action_entity_name", stringSchema("Action entity name, used only when action_entity_id is omitted")}
            }),
            false
        },
        {
            "remove_animation_action",
            "Remove an action frame from an AnimationComponent by index.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Animation entity id")},
                {"entity_name", stringSchema("Animation entity name, used only when entity_id is omitted")},
                {"action_index", integerSchema("Action index to remove")}
            }, {"action_index"}),
            false
        },
        {
            "set_keyframe_times",
            "Set or append keyframe times on a KeyframeTracksComponent.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id with KeyframeTracksComponent")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"times", {
                    {"type", "array"},
                    {"description", "Complete replacement keyframe time list"},
                    {"items", {{"type", "number"}}}
                }},
                {"append", boolSchema("When true, append time to existing keyframes")},
                {"time", numberSchema("Time value used with append=true")}
            }),
            false
        },
        {
            "set_keyframe_easing",
            "Set per-segment easing on a KeyframeTracksComponent. Segment i eases the interpolation from key i to key i+1; unset segments are LINEAR.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Entity id with KeyframeTracksComponent")},
                {"entity_name", stringSchema("Entity name, used only when entity_id is omitted")},
                {"segment", integerSchema("Segment index (key i to key i+1), used with ease")},
                {"ease", stringSchema("Ease name (e.g. LINEAR, QUAD_IN_OUT, BOUNCE_OUT, ELASTIC_OUT)")},
                {"easings", {
                    {"type", "array"},
                    {"description", "Complete replacement easing list, one ease name per segment"},
                    {"items", {{"type", "string"}}}
                }}
            }),
            false
        },
        {
            "set_keyframe_track",
            "Replace every key of a keyframe track entity in one undo step: its times, one value per time for its Translate/Rotate/Scale tracks and optional per-segment easings. Values are the target's local position, rotation and scale, or offsets from its starting pose when KeyframeTracksComponent.relative is set.",
            objectSchema({
                {"scene_id", integerSchema("Scene id. Omit to use the selected scene")},
                {"entity_id", integerSchema("Track entity id with KeyframeTracksComponent")},
                {"entity_name", stringSchema("Track entity name, used only when entity_id is omitted")},
                {"times", {
                    {"type", "array"},
                    {"description", "Key times in seconds, ascending"},
                    {"items", {{"type", "number"}}}
                }},
                {"positions", {
                    {"type", "array"},
                    {"description", "TranslateTracks values, one local position per time"},
                    {"items", vector3Schema("Local position")}
                }},
                {"rotations", {
                    {"type", "array"},
                    {"description", "RotateTracks values as quaternions, one per time"},
                    {"items", quaternionSchema("Local rotation")}
                }},
                {"rotations_euler", {
                    {"type", "array"},
                    {"description", "RotateTracks values as Euler angles in degrees, one per time. Keys turn the shortest way, so a full turn needs at least three segments (0, 120, 240, 360)"},
                    {"items", vector3Schema("Local rotation in degrees")}
                }},
                {"scales", {
                    {"type", "array"},
                    {"description", "ScaleTracks values, one local scale per time"},
                    {"items", vector3Schema("Local scale")}
                }},
                {"easings", {
                    {"type", "array"},
                    {"description", "Ease name per segment (key i to key i+1), e.g. SINE_IN_OUT. Missing entries are LINEAR, omit it to keep the current easings"},
                    {"items", {{"type", "string"}}}
                }}
            }, {"times"}),
            false
        },
        {
            "undo_editor",
            "Undo the last editor command in scene or project scope.",
            objectSchema({
                {"scope", stringSchema("scene or project. Defaults to scene")},
                {"scene_id", integerSchema("Scene id for scene scope. Omit to use the selected scene")}
            }),
            false
        },
        {
            "redo_editor",
            "Redo the last undone editor command in scene or project scope.",
            objectSchema({
                {"scope", stringSchema("scene or project. Defaults to scene")},
                {"scene_id", integerSchema("Scene id for scene scope. Omit to use the selected scene")}
            }),
            false
        },
        {
            "search_engine_source",
            "Grep the authoritative Doriax engine source (the real C++ headers and Lua binding files under the editor's engine/ tree) for exact ground-truth signatures, overloads, enum values, macros, and key codes. Prefer this over guessing: search_engine_api is a curated index that uses Lua-style names and omits C++ overloads, so verify real signatures here before writing engine API code. Note key codes are Input.KEY_* in Lua but D_KEY_* macros in C++.",
            objectSchema({
                {"query", stringSchema("Case-insensitive text to find in the engine source, e.g. 'Quaternion(', 'D_KEY_', 'isKeyPressed', 'setPosition'")},
                {"path_filter", stringSchema("Optional substring the file path must contain, e.g. 'Input.h', 'math/', 'binding'")},
                {"max_results", integerSchema("Maximum matching lines to return, 1-80. Defaults to 40")}
            }, {"query"}),
            true
        },
        {
            "read_engine_source",
            "Read a file from the authoritative Doriax engine source tree. Paths are relative to the engine/ root, e.g. core/math/Quaternion.h, core/Input.h, core/object/Object.h, or core/script/binding/CoreClassesLua.cpp. Use after search_engine_source to see full signatures and enums in context.",
            objectSchema({
                {"path", stringSchema("Engine-source-relative file path, e.g. core/math/Quaternion.h")},
                {"start_line", integerSchema("Optional 1-based first line to return")},
                {"end_line", integerSchema("Optional 1-based last line to return")}
            }, {"path"}),
            true
        },
        {
            "read_output_log",
            "Read the editor's recent output log: build/compiler messages, warnings, errors, and runtime script crashes. Use this to VERIFY a script after starting the scene with control_play_mode -- a C++ compile error appears here as a build failure ('C++ script build failed' plus compiler output), and a Lua or C++ runtime error appears as a 'Script crash in scene ...' entry. Lines the running project wrote (Log calls, script crashes, engine messages during play) start with [Project], as in '[Project] [Error] ...'; the others come from the editor. If you see errors, stop play, fix the script, and verify again.",
            objectSchema({
                {"max_lines", integerSchema("Maximum number of recent log entries to return, 1-600. Defaults to 150")},
                {"errors_only", boolSchema("When true, return only error/warning/build entries")}
            }),
            true
        },
        {
            "clear_output_log",
            "Clear the editor's Output window, so read_output_log returns only what comes after.",
            objectSchema({}),
            false
        }
    };

    static const std::set<std::string> inProject = {
        "create_folder", "rename_resource", "delete_resource", "import_resource_file", "create_material_file",
        "write_sprite_sheet", "delete_scene", "copy_resource", "update_material_file"
    };
    static const std::set<std::string> atOnce = {
        "select_entities", "add_project_scene", "create_scene", "save_scene", "save_all_scenes", "set_start_scene",
        "control_play_mode", "load_child_scene_inline", "create_script", "update_script_file", "create_source_file",
        "set_project_script_dirs", "set_project_asset_dirs", "set_project_cxx_standard", "set_project_logic_language",
        "update_project_build_file", "set_standalone_bundle", "export_project", "set_export_shaders", "generate_shaders",
        "write_shader_file", "edit_graph", "download_curated_asset", "open_scene", "select_scene", "close_scene", "save_project",
        "set_project_settings", "create_project", "open_project", "undo_editor", "redo_editor", "clear_output_log"
    };
    for (ToolDefinition& tool : definitions) {
        if (tool.readOnly || atOnce.count(tool.name)) tool.undo = "none";
        else tool.undo = inProject.count(tool.name) ? "project" : "scene";
    }
    return definitions;
}

const std::vector<ToolDefinition>& cachedTools() {
    static const std::vector<ToolDefinition> definitions = listTools();
    return definitions;
}

bool hasString(const Json& args, const char* key) {
    return args.contains(key) && args[key].is_string() && !args[key].get<std::string>().empty();
}

// Json::value() throws type_error.302 on a present wrong-typed key; read it as absent.
std::string stringArg(const Json& args, const char* key) {
    if (!args.is_object()) return {};
    const auto it = args.find(key);
    if (it == args.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

// Wrong type, excluding null: models spell "no value" as null, but a number is a mistake.
bool isWrongTypedString(const Json& args, const char* key) {
    if (!args.is_object()) return false;
    const auto it = args.find(key);
    return it != args.end() && !it->is_string() && !it->is_null();
}

bool hasObject(const Json& args, const char* key) {
    return args.contains(key) && args[key].is_object();
}

bool hasAnyValueField(const Json& args) {
    static const char* keys[] = {
        "bool_value", "int_value", "number_value", "string_value",
        "vector2_value", "vector3_value", "vector4_value", "quat_value",
        "texture_path", "font_paths", "entity_value", "points_value", "instances_value", "bursts_value", "gradient_value"
    };
    for (const char* key : keys) {
        if (args.contains(key)) return true;
    }
    return false;
}

bool hasEntitySelector(const Json& args) {
    return args.contains("entity_id") || hasString(args, "entity_name");
}

bool hasSceneId(const Json& args, const char* key) {
    return args.contains(key) && (args[key].is_number_integer() || args[key].is_number_unsigned());
}

ValidationResult ok() {
    return {true, {}};
}

ValidationResult fail(const std::string& error) {
    return {false, error};
}

} // namespace

std::vector<ToolDefinition> EditorActionRegistry::tools() {
    return cachedTools();
}

// McpServer sends its opening lines plus this as the instructions, which Claude Code cuts at 4096 characters
std::string EditorActionRegistry::essentialGuidance() {
    std::ostringstream text;
    text
        << "Assemble the game in the editor, not in scripts: a scene opened in the editor should already show every entity it uses, in place and with its real properties. Build scenes with the editor tools and leave scripts to drive what is already there, reaching it through entity properties (a C++ DPROPERTY pointer member such as doriax::Text*, or a Lua property of type \"entity\" or a wrapper name such as \"Text\") set with set_component_property on ScriptComponent (scripts[i].<name>, entity_value). Place what only appears later, such as a door or a reward, with Transform visible off on it, and show it from the script (hiding leaves its physics body active). A hidden entity hides its children too, and each child keeps its own flag. Create entities from a script only when their number or timing cannot be known in advance, such as projectiles, enemy waves or drops, and then spawn a bundle with BundleManager::createBundle instead of assembling entities and components in code.\n"
        << "Share entities between scenes through bundles: when the same entity or group (the player, an enemy, a pickup, a door, a recurring prop) appears in more than one scene, or more than once in a scene, build it once, turn it into a .bundle with create_bundle_from_entity and place every other copy with import_bundle_instance instead of rebuilding or duplicating it. Instances read their shared components from the .bundle, so one edit updates every instance in every scene; give one instance its own value with make_bundle_component_unique and share it again with revert_bundle_component.\n"
        << "UI entities (text, image, button, ...) are laid out in their scene's camera space: the canvas in a 2D or UI scene, but the world in a 3D scene. A HUD (score, health, timers, on-screen controls) therefore always goes in its own UI scene, in 2D and 3D games alike: make it with create_scene type ui and attach it with add_child_scene to every gameplay scene that shows it, never as UI entities inside a gameplay scene, where they move with its camera and each level needs its own copy. A script in the HUD scene reaches its texts and images through entity properties and reads gameplay values from state the scenes share (static members of a C++ class, or a Lua module both scripts require). An overlay shown on demand, such as a pause menu, is a child scene too, attached with start_active false and shown or hidden with SceneManager::addChildScene/removeChildScene.\n"
        << "Style parts of a text with TextComponent richText and BBCode tags in its text, not with text entities side by side: [b], [i], [u], [s], [color=gold], [size=150%], [center], [ul], [table=2], [wave], [img=coin], [hint=tip], [url=value], which calls onLinkClick with the value. [img=name] finds its icons in iconTexture, the texture_path of write_sprite_sheet. An Image shows a frame of a sheet through add_sprite_sheet_frames, which setFrame(name) of a script changes, or any part of a texture through ImageComponent frame.rect, in pixels. A look several texts share goes to text_styles of set_project_settings and is used as [style=name]. A typewriter raises visibleCharacters up to getNumChars(), and text typed by players goes through Text.escapeTags.\n"
        << "A list, a chat or a page longer than its place goes in create_entity scrollview: parent the items to its Content container, or delete Content and parent one text to the view. followEnd keeps a chat at its last line.\n"
        << "Animate with the native animation system, never with animation code in scripts. Motion that can be authored ahead of time (spinning, bobbing, patrols, opening doors, fades, flashes, UI transitions, sprite frame cycles) belongs in animation and action entities, which show in the Properties panel and the Animation window and preview in the editor. A script only starts, stops or restarts them when the game calls for it; it never tweens a transform, color or alpha per frame, or steps sprite frames on a timer, to play such motion. Per-frame script movement is for what follows live input, physics or game state, such as a player controller or a camera following its target.\n";
    return text.str();
}

std::string EditorActionRegistry::guidance() {
    std::ostringstream text;
    text
        << essentialGuidance()
        << "Prefer project-relative paths.\n"
        << "Use read_resource_file before editing existing scripts or materials. Use inspect_scene for scene-level settings.\n"
        << "Create an animation with create_entity animation and add its frames with add_animation_action; each frame points at an action entity: position/rotation/scale/color/alpha_action, or translate/rotate/scale_tracks keyed with set_keyframe_track, whose target is create_entity's parent_id. Frame-by-frame sprite animation is a sprite_animation entity whose parent_id is the sprite or UI image: frames[i] are indices into the sprite's SpriteComponent framesRect, or the image's ImageComponent frames, and framesTime[i] are milliseconds. With one image per frame, write_sprite_sheet packs them and add_sprite_sheet_frames gives the sprite its frames. Each list's entries exist only up to its size (framesSize, framesTimeSize, the sprite's numFramesRect), so set the sizes in one call and the entries in the next. An imported model's own clips play with Model::playAnimation(name, fadeTime) (model:playAnimation in Lua). A single action also runs on its own: TimedActionComponent.loop, TimedActionComponent.pingPong (there and back, so a bob is one position_action), KeyframeTracksComponent.loop, and RotationActionComponent.spin with axis and angle in degrees for full turns. Track values are the target's absolute local values unless KeyframeTracksComponent.relative is set: then they are offsets from the target's pose when the track starts, so one animation works wherever the target is placed and moves anchored UI by its layout offset. ActionComponent.state 0 (Running) starts an action or animation with the scene (Play on start in Properties), ActionComponent.randomStart or startOffset keep copies out of sync, and AnimationComponent.loop repeats an animation. Scripts reach one through a doriax::Animation* property; restart() replays it. A kinematic body moved by an animation carries and pushes other bodies.\n"
        << "2D scenes have a dedicated lighting model: create_entity light_2d adds a Light2DComponent (radius/falloff point light) and occluder_2d adds an Occluder2DComponent (shadow caster). Light2D adds on top of the scene's 2D ambient (set_scene_property ambient_light_2d_color/ambient_light_2d_intensity), so dim the ambient to make 2D lights visible. Occluder2D shape AUTO_QUAD derives its outline from a sibling mesh; POLYGON uses its own points, set with set_component_property and points_value. Enable a Light2D's shadows property to cast from occluders. Shadow edge smoothness is per scene: shadows_quality (3D) and shadows_2d_quality (2D) take int_value 0=none/1=low/2=medium/3=high. These are separate from the 3D Light/global_illumination path.\n"
        << "For requested 3D physics or collisions on an existing visible model/mesh, inspect the entity and use add_body3d_shape. It adds Body3DComponent and its collision Shape3D to that SAME entity atomically; never create a separate body entity unless the user explicitly asks for one. A Body3DComponent without at least one shape does not collide. Use dynamic for rigid-body actors and static for floors, terrain, and level geometry; a dynamic body needs a static collision shape under it. Shape dimensions and local position are in mesh-local units and the engine multiplies them by the entity's transform scale on its own, so NEVER pre-divide or pre-multiply a size by the scale to compensate. Never guess a collider size: omit the size arguments so the shape is fitted to the mesh's measured bounds, or read mesh_bounds.local_size from inspect_entity and pass that. If the user says a collider is too big or too small, do not nudge numbers by feel; re-read mesh_bounds and set the shape to the measured local size. Growing a shape's height expands it equally up and down about its centre, so shift the shape position by half the added height to keep the bottom in place. For physics-based jumping of a body, add the body and collision shape before editing the controller, use confirmed Body3D physics APIs, and never describe manually changing an entity transform as physics.\n"
        << "A walking 3D player or NPC is a Character3DComponent on its model entity, with no Body3D: a capsule standing on the entity origin that climbs steps up to stepUp, walks ramps up to maxSlopeAngle and keeps to the ground going down. A script drives it with Character3D moveVelocity (along the ground, kept until changed), jump(speed) and isOnGround(); gravity is applied for it. Characters that should pass through each other, like teammates, share a category bit left out of their maskBits (categoryBits 2, maskBits 65533); they still collide with everything else, and a Ragdoll3DComponent or cape on them needs the same bits set on it too.\n"
        << "A car, truck, kart or anything on wheels is a Vehicle3DComponent on its root entity, with a dynamic Body3DComponent on the same entity and the wheels as separate entities under it, placed where they rest on flat ground; it faces +Z and the left is +X. create_entity vehicle3d makes one ready to drive. For a model or meshes of your own call find_vehicle3d_wheels on the root: it finds the wheels by name, sizes them, and adds a body around the rest when there is none. Never put the wheels in the body's collision shape, it would drag on the ground: keep the shape above the axles. A script only drives: Vehicle3D throttle (-1 to 1, below 0 brakes and then reverses), steering (-1 to 1, 1 is right), brake and handbrake (0 to 1), and reads getSpeed(), getGear(), getRPM(), isOnGround() and getWheelSlip(wheel), past 1 when a tire slides, for engine and skid sounds. Tune with topSpeed, acceleration, braking, gears, grip, steerTime, bodyRoll and assist (1 is easy to drive, 0 leaves it all to the driver), and per axle axles[N].steerAngle, driven, handbrake, grip (less at the back drifts), suspensionTravel, suspensionFrequency and suspensionDamping. Its mass is its body's. Never move its Transform or set its velocity to drive it. Boats, planes and hovercraft are a Body3D with forces from a script instead.\n"
        << "Cloth, flags and squishy bodies are a SoftBody3DComponent on the mesh entity itself; it simulates that mesh's own vertices, so the mesh needs enough of them (a plane is one quad unless created with segments, as create_entity cloth3d does). pinnedVertices lists welded vertex indices that follow the entity, or its skin on a skinned mesh, like a cape's shoulders; set_component_property cannot write it: use pin_soft_body_vertices, which pins the vertices inside a local box (the user can also paint them with Paint Pins in the soft body's Properties, and scripts call SoftBody3D:setVertexPinned). pressure is the air in a closed mesh: without it a ball folds up like an empty bag, so adding the component to a closed mesh that is not skinned already sets pressure for its size and mass (100 for 1 kg and radius 1), bendStiffness 0.5 and 10 iterations. windFactor 1 makes it feel the scene wind, in m/s in shader_parameter:Wind.velocity of set_scene_property, and windVelocity is a wind of its own. On a skinned mesh it needs pins or maxDistance, or it falls off its skin; backstopDistance only keeps it from going behind the skin. A ragdoll is a Ragdoll3DComponent on the model entity: adding the component to a skinned model already fits capsules to its skeleton, generate_ragdoll_parts fits them again with another minimum bone size, and set_component_property tunes a part through names like parts[0].radius; mode KINEMATIC follows the animation (hit boxes), DYNAMIC falls limp and POWERED falls while its motors turn to the animation; switch to DYNAMIC on death. Feet on uneven ground, hands on handles and heads turned to something are an IK3DComponent on the model entity: add_ik3d_chain adds a chain by bone name, reach with chain_length 2 for a leg or an arm (a pole entity in front of the knee keeps it bending forward) or look_at for a head; move the target entities while the scene runs, from onPostAnimation where the clip's pose is readable.\n"
        << "A 2D skeleton is plain entities with a Bone2DComponent (create_entity bone_2d), parented into chains under one root entity; each bone points along its local +X for its length and its children usually sit at (length, 0). Pose bones by their Transform rotation and animate them with rotate_tracks like any entity. Every bone keeps a rest pose (restPosition, restRotation, restScale; while hasRest is false it is taken from the pose the bone has when the scene starts running or bind_skin_2d binds it): skinned polygons and ragdoll joints measure from it, so set it again after reshaping the skeleton. An IK2DComponent on the LAST bone of a chain turns it and its parents (chainLength, 2 for an arm or a leg, flip bends the other way) so the end of that bone reaches the target entity; move the target to move the limb, weight 0 gives the pose back to the animation. A Ragdoll2DComponent goes on the root entity: generate_ragdoll_parts gives each named bone a capsule, joined to the part above with lowerAngle and upperAngle limits around the rest pose; mode KINEMATIC follows the animation (pushing bodies), DYNAMIC falls limp and POWERED falls while its joints spring to the animation, so switch to DYNAMIC on a knockout and push it with Ragdoll2D applyImpulse. A Skin2DComponent on a mesh polygon (not under a bone) bends it with the bones: bind_skin_2d sets its skeleton and weighs each polygon point by the bones near it. Bone names must be unique under the root, parts and skins find bones by name.\n"
        << "For requested 2D physics or collisions on an existing sprite, tilemap, or 2D mesh, inspect the entity and use add_body2d_shape. On a tilemap use shape_type tilemap instead of one box per tile, and set TilemapComponent tilesRect[i].collision false for decoration tiles that should not collide. It adds Body2DComponent and its Shape2D to that SAME entity atomically; never create a separate body entity unless explicitly requested. A Body2DComponent without a shape does not collide. Use dynamic for actors and static for ground/platforms, and use the requested primitive or polygon/chain points in entity-local 2D units. As in 3D these are mesh-local and the engine multiplies them by the entity scale, so never pre-divide a size to compensate; read mesh_bounds.local_size from inspect_entity instead of guessing. Do not confuse Body2D with Body3D or claim transform-only movement is physics.\n"
        << "A walking 2D player or NPC is a Character2DComponent on its root entity, with no Body2D on that entity and its sprite as a child (the capsule needs a uniform positive scale, so the sprite flips or turns on its own): a capsule of height and radius in points standing on the entity origin, upright against gravity, that walks ramps up to maxSlopeAngle, keeps to the ground going down by up to stepDown and rides moving platforms. A script drives it from onFixedUpdate with Character2D moveVelocity (points/s along the ground, kept until changed), jump(speed) and isOnGround(); gravity is applied for it. Sensors never block it and get no events from it, and it does not push dynamic bodies. Wind on 2D bodies is set_scene_property physics_wind_2d_enabled and physics_wind_2d_velocity plus Body2DComponent affectedByWind on each body it should push (windDrag, windLift); it never moves a Character2D, whose script can add wind to moveVelocity itself.\n"
        << "Box2D reports begin/end contacts (PhysicsSystem beginContact2D/endContact2D) only for pairs where at least one shape has contactEvents on, and it is off by default: set shapes[i].contactEvents with set_component_property first.\n"
        << "For external assets, use curated sources only and preserve license/author/source attribution.\n"
        << "For scripts and engine API code, the Doriax engine source under the editor's engine/ directory (read it with search_engine_source and read_engine_source) is the ONLY source of truth. Use ONLY classes, methods, properties, enums, macros, and constructor overloads you have confirmed exist in that source; if a symbol is not present there it does not exist in Doriax, so do not use it. Never invent APIs or carry over names, macros, or patterns from other engines or frameworks (e.g. Godot GDCLASS, Unreal GENERATED_BODY/UPROPERTY, Qt Q_OBJECT). search_engine_api is only a quick index into that same source; when a symbol is unfamiliar or you are unsure of its exact spelling or overloads, confirm it in the source before writing it (e.g. key codes are Input.KEY_* in Lua but D_KEY_* macros in C++, and Quaternion's axis-angle constructor takes the angle first: Quaternion(angle, axis)).\n"
        << "A C++ method existing on a class does NOT mean Lua can call it. LuaBridge binds many accessors as properties instead of methods, and calling the accessor from Lua fails at runtime with \"attempt to call a nil value (method 'x')\". search_engine_api marks this: kind 'Method' with a ':' in the detail (Body2D:getMass()) is Lua-callable, while kind 'CppMethod' with '::' in the detail (Object::getPosition(), Body3D::setLinearVelocity()) is C++ only and carries lua_callable=false plus a lua_note naming the property to use (object.position, body.linearVelocity). In Lua, read and assign those properties (self.sphere.position = p, body.linearVelocity = Vector3(0,0,0)); never translate a CppMethod into obj:getX()/obj:setX(). If a class has no bound property for what you need either, check the LuaBridge binding source under engine/core/script/binding/ before writing the call.\n"
        << "A .scene file only belongs to the project while project.yaml lists it; an unlisted one is not built, exported, opened, or usable as a child scene, so a scene file that arrived from outside the editor needs add_project_scene first.\n"
        << "A bundle is only built and registered when a scene instantiates it or when it is listed as standalone, so a bundle that exists only to be spawned from a script with BundleManager needs set_standalone_bundle before createBundle can find it by name. Every createBundle call creates its own instance root and returns it, so the same bundle can be spawned repeatedly; the optional third argument is only the entity the new root is parented to (a name resolved in that scene, an entity id of that scene, or an object carrying its own scene), never the root itself. destroyBundle(scene, root) removes what that spawn created and anything parented under it since, bundles spawned there included, and leaves the parent alone.\n"
        << "When you create a script for requested behavior, write the complete script with update_script_file instead of asking the user to edit it manually.\n"
        << "A ScriptComponent holds a list of script entries; inspect_component on ScriptComponent lists them with index, class name, and file paths. attach_script adds an entry, so use it only for a script the entity does not have yet: to rename or repoint an entry it already has use update_script_entry, and to detach one use remove_script_entry. rename_resource already repoints the attached entries at the renamed file, so after renaming a script only its class name is left to fix with update_script_entry.\n"
        << "Choose a project's script language once. If it already has scripts (search_resources with type script, or ScriptComponents in its scenes), keep their language. In a project with none yet, prefer C++ (cpp_script_class or cpp_subclass) unless the user asks for Lua, but first make sure this machine can build it: call check_cpp_build_tools, and after writing the first C++ script start the scene with control_play_mode and read_output_log. If the tools are missing, or the build fails for reasons outside your code (CMake cannot configure, the compiler or linker does not run, the editor's compatibility check fails), switch to Lua at once. If it fails on your code, fix it, but when it still does not compile after two fixes, switch to Lua as well, even though check_cpp_build_tools found the tools. To switch, detach the C++ scripts with remove_script_entry, delete their files with delete_resource, write the Lua versions, and tell the user why so they can switch back later.\n"
        << "A project can declare C++ script directories: get_project_summary reports them as script_dirs and set_project_script_dirs changes them. Each root is an include directory and every source under it is compiled without any ScriptComponent referencing it, so shared helper, utility, and library classes belong there. Create one with create_source_file, which writes a source or header without attaching it to an entity; create_script is only for a script an entity actually runs. A .cpp that is neither under a root nor included by an attached script is not compiled at all, so add the root instead of assuming it builds. The editor also only runs a C++ build when an enabled C++ script is attached to an entity somewhere in the project: Lua scripts never trigger one, so in a Lua-only project the helper sources are compiled first by an export, and a clean startup log is no proof they built.\n"
        << "An export ships what is inside the project's assets and Lua directories (get_project_summary reports assets_dir and lua_dir). A new project keeps both at the project root (.), where the export also picks up the scenes, project.yaml, notes and source art, and every .json or .txt file for the Lua side. So when a project still has either at the root, give it its own folder with set_project_asset_dirs, such as assets and scripts, before adding files: asset paths are then relative to assets and require() names to scripts. Leave directories the user already chose alone. If the project already has content at the root, ask the user first, since files move: only the files the project references move and get rewritten, so check scripts for asset paths and require() names written against the old root, and move those files too (copy_resource, then delete_resource).\n"
        << "The project C++ language standard is get_project_summary's cxx_standard (" << cxxStandardList() << ") and set_project_cxx_standard changes it. The next play or export builds with it, and an export compiles the engine with it too. Do not edit CMAKE_CXX_STANDARD in the generated CMakeLists.txt.\n"
        << "The project CMakeLists.txt is generated on every build and any edit to it is lost, so never edit it or ask the user to. Custom build settings -- extra include directories, linked libraries, compile definitions -- go in ProjectBuild.cmake at the project root: read the current one with read_resource_file and rewrite it whole with update_project_build_file. Attach settings to ${DORIAX_TARGET} rather than a literal target name (it differs between the editor and exported builds) and use ${DORIAX_SCRIPTS_DIR} as the root of script paths, e.g. target_include_directories(${DORIAX_TARGET} PRIVATE ${DORIAX_SCRIPTS_DIR}/Source/Public) and target_link_libraries(${DORIAX_TARGET} PRIVATE mylib).\n"
        << "After creating or editing ANY script (C++ or Lua), verify it before telling the user it is ready: start the scene with control_play_mode (action=start), then call read_output_log to inspect the editor output. A C++ compile error appears as a build failure with compiler messages; a Lua or C++ runtime error appears as a 'Script crash in scene ...' entry. If the scene is still building, read_output_log again. If you find errors, stop play with control_play_mode (action=stop), fix the script with update_script_file, and verify again -- repeat until the log is clean, then stop play. Do not claim the script works without reading the log.\n"
        << "Doriax Lua scripts are plain returned module tables: local Name = { properties = {} }; function Name:init() ... end; return Name.\n"
        << "Editor-exposed Lua properties go in the properties array as { name = \"speed\", displayName = \"Speed\", type = \"float\", default = 5.0 } and are read at runtime as self.speed.\n"
        << "Choose Lua update events by timing domain. Variable-frame logic such as UI and direct non-physics transform movement uses RegisterEngineEvent(self, \"onUpdate\") with Name:onUpdate(); a camera that follows something uses RegisterEngineEvent(self, \"onPostUpdate\") with Name:onPostUpdate(), which runs after the animations and before drawing; scale continuous non-physics movement by Engine.deltatime. Physics-step logic uses RegisterEngineEvent(self, \"onFixedUpdate\") with Name:onFixedUpdate(). Any continuously applied body force or torque MUST run in onFixedUpdate, never onUpdate or onPostUpdate: each physics world accumulates force calls until its next fixed step, so calling them from either makes the effective force depend on render FPS. The two body types spell these differently and are not interchangeable: Body3D has applyForce(force) for a centre force plus applyForce(force, point) and applyTorque(torque), and has NO applyForceToCenter; Body2D has applyForceToCenter(force, wake) plus applyForce(force, point, wake) (no single-argument overload exists) and applyTorque(torque, wake). Prefer onFixedUpdate for velocity control and held-input polling that drives physics too. Do not multiply forces or torques by Engine.deltatime; the physics engine integrates them over the fixed step. Never move a physics body by writing its entity transform from onFixedUpdate (object.position, object:setPosition): the body is synced from the transform before the step and written back after it, so the write is silently discarded. Teleport with body.position / body.rotation (Body3D) or body.position / body.angle (Body2D), which write the simulation directly; entities with no body have no such restriction. One-shot impulses must be emitted once, not every held-input update. No manual Lua unregister is needed.\n"
        << "For component/UI events in Lua use the global RegisterEvent(self, eventObject, \"method\"), e.g. RegisterEvent(self, Button(self.scene, self.entity):getButtonComponent().onPress, \"onPress\"). RegisterEngineEvent/RegisterEvent are Lua globals (not bindings); find them with search_engine_api.\n"
        << "Lua script instances receive self.scene and self.entity; self.entity is a numeric Entity id, not an object. Never call self.entity:... or self.entity....\n"
        << "They do not use Dori.Script, on_start, get_entity, get_component/getComponent, or set_property/setProperty.\n"
        << "Do not put editor property paths such as submeshes[0].material.baseColorFactor inside Lua scripts; use runtime wrappers and APIs from search_engine_api instead.\n"
        << "For Mesh/Shape color at runtime use Shape(self.scene, self.entity) then setColor(1,0,0,1) or setColor(Vector4(1,0,0,1)); do not call methods on self.entity directly.\n"
        << "Doriax C++ scripts use flat quoted headers from .doriax/engine-api (e.g. \"Mesh.h\", \"ScriptBase.h\", \"Engine.h\"). Never use #include <core/...>.\n"
        << "For mesh/cube behavior use cpp_subclass inheriting Mesh (or Shape) and call setColor() on this; do not use ScriptBase as if it had mesh APIs or onInit().\n"
        << "cpp_script_class inherits ScriptBase for general logic. Use REGISTER_ENGINE_EVENT(onUpdate) for variable-frame logic, REGISTER_ENGINE_EVENT(onPostUpdate) for a camera that follows something, and REGISTER_ENGINE_EVENT(onFixedUpdate) for physics-step logic, with the matching UNREGISTER_ENGINE_EVENT in the destructor. Continuous Body2D/Body3D forces and torques must run in onFixedUpdate (velocity control and physics-driving input polling belong there too); never multiply forces or torques by Engine::getDeltatime(). Never move a physics body by writing its entity transform from onFixedUpdate (Object::setPosition/setRotation): the body is synced from the transform before the step and written back after it, so the write is silently discarded. Teleport with Body3D::setPosition/setRotation or Body2D::setPosition/setAngle; entities with no body have no such restriction.\n"
        << "A dynamic body's mass is never authored directly, it comes from the shape and its density, and the two dimensions do NOT share a formula or a default. In 3D mass is volume * density with default density 1000 (kg/m3, water), so a radius-1 sphere weighs about 4189 kg and a radius-0.5 sphere about 524 kg. In 2D mass is area * density with default density 1, and 2D shape sizes are points scaled to metres by pointsToMeterScale2D (64 by default), so a 100x100 point box weighs about 2.4 kg. Never apply 3D reasoning or the 3D default to a Body2D. Size forces from F = mass * desired acceleration, reading the real mass rather than guessing: a few hundred newtons on a multi-tonne body looks like a broken script. Mass is getMass() in C++, but in Lua it is the property body.mass on Body3D and the method body:getMass() on Body2D, so confirm the spelling in the bindings. If the user reports that movement needs an implausibly large force or feels sluggish, lower the shape density (or shrink the shape) instead of inflating the force, and say what the body actually weighs. Body3D::setMass only writes the live Jolt body and is lost on reload, so persist mass by authoring density.\n"
        << "A Doriax script class needs no class-declaration or reflection macro (no D_OBJECT/GDCLASS/GENERATED_BODY/Q_OBJECT): just inherit the base class and declare a (Scene*, Entity) constructor. Prefer editing the class skeleton create_script generated rather than rewriting it.\n"
        << "For component/UI events (button press, click, scrollbar change) use REGISTER_COMPONENT_EVENT(Component, event, method) or shortcuts REGISTER_UI_EVENT/REGISTER_BUTTON_EVENT/REGISTER_SCROLLBAR_EVENT/REGISTER_PANEL_EVENT in the constructor, paired with UNREGISTER_* in the destructor. A button click is the UIComponent event onClick(float x, float y), registered with REGISTER_UI_EVENT(onClick, method): it fires only on a release over the button, while ButtonComponent onRelease fires on every release, even off the button. These macros and DPROPERTY are C++ script macros (not Lua bindings); find them with search_engine_api.\n"
        << "Cameras orient by target, not by rotation: CameraComponent.useTarget defaults to true and Camera::setTarget re-enables it, so while it is on the view is lookAt(position, target, up) and the entity's rotation is ignored. Call disableTarget() first if you want the rotation to drive the view (forward = rotation * Vector3(0, 0, -1)). For a third-person or orbit camera, place the camera around the target with spherical coordinates -- offset = (cos(pitch)*sin(yaw), sin(pitch), cos(pitch)*cos(yaw)); position = target + offset*distance -- then call setTarget(target), so a positive pitch means the camera sits ABOVE the target. Do not derive the position by subtracting a rotated forward vector (target - forward*distance): rotations are right-handed, so a positive pitch tilts the VIEW up and that formula silently puts the camera below the target.\n"
        << "Engine angle arguments are in the engine's default unit, which is DEGREES unless Engine::setUseDegrees(false) was called: Quaternion(angle, axis), Quaternion::fromEulerAngles, Camera::rotateView and similar all pass their angle through Angle::defaultToRad, so never assume they take radians. Convert explicitly with Angle::degToDefault/Angle::radToDefault, and note that std::sin/std::cos always want radians (Angle::defaultToRad).\n"
        << "To print or log from scripts use the Log class: C++ Log::print(\"pos %f %f %f\", p.x, p.y, p.z) with #include \"Log.h\" (Log::warn/Log::error for severity); Lua Log.print(\"pos \" .. tostring(p)). Engine has no log method; never use Engine::log, printf, std::cout, or bare print().\n"
        << "A mesh material draws with a shader file: submeshes[N].material.shader is one .glsl that starts with \"#pragma shader mesh\" and fills hooks in its stages; text before the first \"#pragma stage vertex\" or \"#pragma stage fragment\" line is shared by both. Vertex hooks: vec3 getVertexOffset(VertexContext context) returns a world-space offset; void getVaryings(VertexContext context, out Varyings varyings) fills values declared with \"#pragma varying vec3 tint\" (at most 4, float or vec2-4) that the fragment stage reads as varyings.tint; vec4 getClipPosition(VertexContext context, vec4 clipPosition) changes the clip-space position in the camera passes, with y up on every backend, never in shadow maps. VertexContext has localPosition, worldPosition (before the offset), normal (world space), uv1, uv2 (the second UV set, 0 without it), color (vertex color times instance color), instance (a vec4 set per instance of an instanced mesh, InstancedMeshComponent instances[N].custom or mesh:setInstanceCustom(index, Vector4), 0 without instancing), objectPosition and objectScale (the object's origin in world space and its scale), and objectToWorld (a mat3 turning a direction of the object's own axes into world space without its scale, so context.objectToWorld * vec3(x, 0.0, 0.0) moves a vertex sideways whichever way the object is turned); these three are an instance's own with instancing. Fragment hooks: float getCoverage(FragmentContext context) returns how much of each fragment stays (1 kept, 0 removed; opaque surfaces dither in between, blended ones fade); void getSurface(FragmentContext context, inout Surface surface) changes baseColor, alpha, normal (world space), metallic, roughness, occlusion and emissive before lighting; vec3 getLight(FragmentContext context, Surface surface, LightContext light) returns what one light adds in the color pass, replacing the built-in shading of each light (LightContext has direction toward the light, color times intensity and attenuation, shadow from 1 lit to 0 shadowed, and type LIGHT_DIRECTIONAL, LIGHT_POINT or LIGHT_SPOT; ambient light and reflections stay physically based); vec4 getColor(FragmentContext context, vec4 color) changes the final linear color after lighting and fog, in the color pass; float getDepthOffset(FragmentContext context) pushes the depth away from the eye by that many world units, not in shadow maps. FragmentContext has worldPosition, normal, tangent and bitangent (world space, the mesh's tangents or else derived from uv1, so mat3(context.tangent, context.bitangent, surface.normal) * n applies a tangent-space normal map), uv1, uv2, color, instance, view (toward the eye), eye, forward, perspective, pixel, screenUV (where the camera sees it, 0 at the top left), frontFacing, nearPlane and farPlane (the camera's clip planes as distances) and worldToView (a mat3 turning a world direction into the camera's space, z toward the eye). In the color pass the hooks can call vec4 sceneColor(vec2 screenUV) (the scene drawn before the mesh, linear; in 3D its opaque part) and float sceneDepth(vec2 screenUV) (distance from the eye along the view in world units, comparable with dot(context.worldPosition - context.eye, context.forward)); a mesh calling either draws after the scene like a transparency and stays out of the depth prepass and G-buffer, and the other passes read black and a far distance. \"#pragma shading unlit\" draws without lights; \"#pragma surface_replaces baseColor alpha normal metallic roughness occlusion emissive\" (any of them) leaves out the material maps the surface hook sets from scratch; \"#pragma coverage_shadows apply\" in the fragment stage makes the shadow maps follow the coverage, otherwise they keep the whole silhouette. The hooks run in the color, depth and G-buffer passes alike, so shadows, GTAO and SSR follow; IN_COLOR_PASS, IN_DEPTH_PASS and IN_GBUFFER_PASS are defined per pass, and Engine.pass is PASS_COLOR, PASS_DEPTH, PASS_SHADOW or PASS_GBUFFER at runtime. Set the mesh's vertexOffsetMax to the longest offset: longer ones are clamped and culling widens the bounds by it. Shader files declare their values with #pragma lines, never in uniform blocks: \"#pragma param float strength = 0.5 [0, 2]\" is read as params.strength (set it with set_shader_uniform), \"#pragma param texture2D detail = white linear repeat\" is a texture (white, black or normal default; nearest, linear or trilinear; repeat, clamp or mirror) sampled with texture(detail, uv) and set with set_component_property submeshes[N].material.shaderTextures[detail], \"#pragma scene vec3 Wind.velocity\" a scene parameter read as Wind.velocity (set with set_scene_property shader_parameter:Wind.velocity) and \"#pragma view float SeeThrough.radius\" a per-camera parameter read as SeeThrough.radius (set with set_component_property CameraComponent shader_parameter:SeeThrough.radius). A declaration belongs to the stage it is written in. Engine.time is the scene clock, and includes/coverage_helpers.glsl has coverageBelowHeight, coverageNoise and coverageViewOpening. The engine ships shaders/wind.glsl (uniforms windSway and windSwayHeight, scene Wind.velocity), shaders/interaction.glsl (scene Interaction.position and Interaction.radius, which a script updates), shaders/see_through.glsl (view SeeThrough.target, radius, opacity and margin, which a script updates with scene:setMainViewShaderParameter), shaders/height_clip.glsl (scene Clip.height and Clip.softness) and shaders/dissolve.glsl (uniforms dissolve, dissolveScale, dissolveEdge); their functions are in effects/ (windSway, interactionPush, seeThrough, heightClip, dissolve), so one file can combine them by including effects/wind.glsl in its vertex stage and effects/see_through.glsl in its fragment stage. For post-process passes it ships shaders/vignette.glsl (uniforms intensity, radius, softness, roundness, tint), shaders/film_grain.glsl (amount, size, speed, highlights), shaders/scanlines.glsl (lines, intensity, scroll), shaders/chromatic_aberration.glsl (strength, radial), shaders/crt.glsl (curvature, scanlines, lines, mask, bleed, vignette, brightness), shaders/vhs.glsl (distortion, colorBleed, noise, tracking, dropouts) and shaders/depth_of_field.glsl (focusDistance, focusRange, falloff, blur, quality; reads the scene depth, so 3D only), shaders/outline.glsl (lineColor, thickness, depthSensitivity, colorSensitivity, fadeDistance; lines from the scene depth in 3D, and from color changes when colorSensitivity is above 0, which also works in 2D), shaders/pixelate.glsl (pixelSize, colorLevels, dither), shaders/color_adjustments.glsl (brightness, contrast, saturation, hueShift, tint), shaders/sharpen.glsl (strength) and shaders/antialiasing.glsl (threshold, softness; smooths jagged edges, so it goes before passes that add detail); give one to a pass with set_post_process_pass and stack several in the chain. Their functions are in effects/ (vignette, filmGrain, scanlines, chromaticAberration, crt, vhs, depthOfField, outline, pixelate, colorAdjustments, sharpen, antialias), and effects/scene_blur.glsl has sceneBlur(uv, radius, samples), the Scene Blur graph node, for mesh and post-process files.\n"
        << "UI, Points, Lines, Sky and Water components take a shader file the same way through their shader property: one .glsl starting with \"#pragma shader ui\" (or points, lines, sky, water), its values in shaderUniforms and its textures in shaderTextures[name]; an empty shader uses the scene's default_<type>_shader, else the built-in. UI, points and lines run vec3 getVertexOffset(VertexContext context) (world units; VertexContext has localPosition, worldPosition, uv1 on a UI and color) and vec4 getColor(FragmentContext context, vec4 color), where FragmentContext has worldPosition, uv1 (a point's coordinate after its rotation and atlas rect), color (the vertex color), textureColor (the texture or font sample), tint (the UI color) and pixel, and color is tint times texture times vertex color, linear. Sky and water run getColor: the sky's FragmentContext has direction (the cube map direction, in the sky's own space), textureColor (the cube map sample), tint (the sky color), sunDirection (toward the strongest directional light, in the sky's own space), sunColor (its color times intensity, black without one) and sunIntensity (its intensity alone), all linear, and a sky drawn by a shader file lights the scene from a capture of itself, taken again when its values or the sun change: Engine.pass is PASS_SKY_CAPTURE while it is drawn, and vec4 skyCapture(vec3 direction) reads it back, so an expensive sky can run only in that pass. The engine ships shaders/gradient_sky.glsl (zenithColor, horizonColor, groundColor, skyCurve, groundCurve, sunSize, sunGlow, sunGlowSize, energy) and shaders/physical_sky.glsl (intensity, airColor, airDensity, haze, hazeGlow, ozone, groundColor, sunSize, altitude, samples), which follows the strongest directional light, takes its intensity but not its color since the air colors the sunlight, and is black without one: aim the light near the horizon for a sunset, and give a FogComponent skyBlend 1 so far things fade into the sky. For height fog set heightEnabled on FogComponent. Density stays constant below baseHeight (world Y) and decays above it at heightFalloff per world unit. Zero falloff keeps density uniform. Enable volumetricEnabled for light scattered by the air, shafts from the directional light and halos and beams from the lamps, with their shadows and masks; set volumetricTemporal to reuse shadow samples across frames, volumetricDistance for its range, volumetricAnisotropy for forward scattering and volumetricQuality (0 low, 1 medium, 2 high) for finer shafts. The sky shader functions are in effects/ (gradientSky, and earthAtmosphere, physicalSky, physicalSun). The water's has worldPosition, normal (the rippled surface), view and pixel, and its color is the lit, fogged water. A water file can also define vec4 getUnderwaterColor(UnderwaterContext context, vec4 color) for the fade a camera below the surface sees (needs the water's underwater on): UnderwaterContext has uv (of the view, 0 at the top left), sceneColor (the scene before the fade, linear), pathLength (water the view crosses, in world units) and pixel. Any other hook in such a file fails the build.\n"
        << "Shader files declare their values with #pragma lines: \"#pragma param float amplitude = 0.2 [0, 1] \\\"Wave height\\\"\" is read as params.amplitude; types are float, vec2-4, int and ivec2-4, and color, runtime and a [min, max] range are optional. Values are filled BY NAME from the material's or the component's shaderUniforms (or the pass uniforms), an unset one reads the scene default shader's value, else the declared default: set them with set_shader_uniform (undoable, no shader rebuild) and list them with inspect_shader_uniforms; scripts use mesh:setShaderUniform(\"amplitude\", 0.3) / scene:setPostProcessUniform(0, \"amount\", 0.5). A scene's post-process chain is read with list_post_process_passes and changed with set_post_process_pass (add, remove, move, enable, textures); each pass runs a shader file with a getColor hook, written with write_shader_file. A .shader file is a node graph that compiles to such a file and goes in the same slots: find nodes with list_graph_node_types, read one with read_graph and change or create one with edit_graph. A .shader of type function goes in no slot: other graphs call it through Subgraph nodes, so a part used in several graphs is built once. Engine.time (seconds of the scene clock, which holds in the editor view until Play) and Engine.resolution (xy = target size, zw = 1/size) are always readable, so an animated effect just reads Engine.time and moves once the scene plays. \"#pragma scene vec3 Weather.wind\" and \"#pragma view float Fade.amount\" read values shared by the scene or set per camera.\n";
    return text.str();
}

bool EditorActionRegistry::hasTool(const std::string& name) {
    for (const auto& tool : cachedTools()) {
        if (tool.name == name) return true;
    }
    return false;
}

bool EditorActionRegistry::isReadOnly(const std::string& name) {
    return getTool(name).readOnly;
}

ToolDefinition EditorActionRegistry::getTool(const std::string& name) {
    for (const auto& tool : cachedTools()) {
        if (tool.name == name) return tool;
    }
    return {};
}

ValidationResult EditorActionRegistry::validate(const std::string& name, const Json& arguments) {
    if (!hasTool(name)) {
        return fail("Unknown editor action: " + name);
    }
    if (!arguments.is_object()) {
        return fail("Action arguments must be a JSON object.");
    }

    if (name == "search_resources") {
        // Missing/empty/null query is a browse request; rejecting it only burned a step.
        if (isWrongTypedString(arguments, "query")) {
            return fail("search_resources query must be a string (omit it to list files).");
        }
        if (isWrongTypedString(arguments, "type")) {
            return fail("search_resources type must be a string.");
        }
        return ok();
    }
    if (name == "search_engine_api") {
        return hasString(arguments, "query") ? ok() : fail("search_engine_api requires query.");
    }
    if (name == "search_engine_source") {
        return hasString(arguments, "query") ? ok() : fail("search_engine_source requires query.");
    }
    if (name == "read_engine_source") {
        return hasString(arguments, "path") ? ok() : fail("read_engine_source requires path.");
    }
    if (name == "read_output_log") {
        return ok();
    }
    if (name == "inspect_entity" || name == "delete_entity" || name == "duplicate_entity" ||
        name == "reload_project_model") {
        return hasEntitySelector(arguments) ? ok() : fail(name + " requires entity_id or entity_name.");
    }
    if (name == "inspect_component" || name == "add_component" || name == "remove_component" ||
        name == "make_bundle_component_unique" || name == "revert_bundle_component") {
        if (!hasEntitySelector(arguments)) return fail(name + " requires entity_id or entity_name.");
        return hasString(arguments, "component") ? ok() : fail(name + " requires component.");
    }
    if (name == "add_body3d_shape") {
        if (!hasEntitySelector(arguments)) return fail("add_body3d_shape requires entity_id or entity_name.");
        return hasString(arguments, "shape_type") ? ok() : fail("add_body3d_shape requires shape_type.");
    }
    if (name == "find_vehicle3d_wheels") {
        return hasEntitySelector(arguments) ? ok() : fail("find_vehicle3d_wheels requires entity_id or entity_name.");
    }
    if (name == "generate_ragdoll_parts") {
        return hasEntitySelector(arguments) ? ok() : fail("generate_ragdoll_parts requires entity_id or entity_name.");
    }
    if (name == "add_ik3d_chain") {
        if (!hasEntitySelector(arguments)) return fail("add_ik3d_chain requires entity_id or entity_name.");
        return hasString(arguments, "bone") ? ok() : fail("add_ik3d_chain requires bone.");
    }
    if (name == "remove_ik3d_chain") {
        if (!hasEntitySelector(arguments)) return fail("remove_ik3d_chain requires entity_id or entity_name.");
        return arguments.contains("index") && arguments["index"].is_number_integer() ? ok() : fail("remove_ik3d_chain requires an integer index.");
    }
    if (name == "bind_skin_2d") {
        return hasEntitySelector(arguments) ? ok() : fail("bind_skin_2d requires entity_id or entity_name.");
    }
    if (name == "pin_soft_body_vertices") {
        if (!hasEntitySelector(arguments)) return fail("pin_soft_body_vertices requires entity_id or entity_name.");
        return hasObject(arguments, "min") && hasObject(arguments, "max") ? ok() : fail("pin_soft_body_vertices requires min and max.");
    }
    if (name == "add_body2d_shape") {
        if (!hasEntitySelector(arguments)) return fail("add_body2d_shape requires entity_id or entity_name.");
        return hasString(arguments, "shape_type") ? ok() : fail("add_body2d_shape requires shape_type.");
    }
    if (name == "rename_entity") {
        if (!hasEntitySelector(arguments)) return fail("rename_entity requires entity_id or entity_name.");
        return hasString(arguments, "new_name") ? ok() : fail("rename_entity requires new_name.");
    }
    if (name == "create_entity") {
        if (!hasString(arguments, "name") || !hasString(arguments, "type")) {
            return fail("create_entity requires name and type.");
        }
        return ok();
    }
    if (name == "set_entity_transform") {
        if (!arguments.contains("entity_id") && !hasString(arguments, "entity_name")) {
            return fail("set_entity_transform requires entity_id or entity_name.");
        }
        if (!hasObject(arguments, "position") && !hasObject(arguments, "rotation") && !hasObject(arguments, "scale")) {
            return fail("set_entity_transform requires position, rotation, or scale.");
        }
        return ok();
    }
    if (name == "reparent_entity") {
        return hasEntitySelector(arguments) ? ok() : fail("reparent_entity requires entity_id or entity_name.");
    }
    if (name == "move_entity_order") {
        if (!hasEntitySelector(arguments)) return fail("move_entity_order requires entity_id or entity_name.");
        if (!arguments.contains("target_id") && !hasString(arguments, "target_name")) return fail("move_entity_order requires target_id or target_name.");
        return hasString(arguments, "insertion") ? ok() : fail("move_entity_order requires insertion.");
    }
    if (name == "set_component_property") {
        if (!hasEntitySelector(arguments)) return fail("set_component_property requires entity_id or entity_name.");
        if (!hasString(arguments, "component") || !hasString(arguments, "property")) {
            return fail("set_component_property requires component and property.");
        }
        return hasAnyValueField(arguments) ? ok() : fail("set_component_property requires one typed value field.");
    }
    if (name == "set_texture_settings") {
        if (!hasEntitySelector(arguments)) return fail("set_texture_settings requires entity_id or entity_name.");
        if (!hasString(arguments, "component") || !hasString(arguments, "property")) {
            return fail("set_texture_settings requires component and property.");
        }
        if (!arguments.contains("min_filter") && !arguments.contains("mag_filter") &&
            !arguments.contains("wrap_u") && !arguments.contains("wrap_v") &&
            !arguments.contains("svg_scale")) {
            return fail("set_texture_settings requires at least one of min_filter, mag_filter, wrap_u, wrap_v, svg_scale.");
        }
        return ok();
    }
    if (name == "add_project_scene") {
        return hasString(arguments, "scene_path") ? ok() : fail("add_project_scene requires scene_path.");
    }
    if (name == "create_scene") {
        return hasString(arguments, "name") && hasString(arguments, "type")
            ? ok() : fail("create_scene requires name and type.");
    }
    if (name == "rename_scene") {
        return hasString(arguments, "new_name") ? ok() : fail("rename_scene requires new_name.");
    }
    if (name == "set_start_scene") {
        return hasSceneId(arguments, "scene_id") ? ok() : fail("set_start_scene requires scene_id.");
    }
    if (name == "set_scene_property") {
        if (!hasString(arguments, "property")) return fail("set_scene_property requires property.");
        return hasAnyValueField(arguments) ? ok() : fail("set_scene_property requires one typed value field.");
    }
    if (name == "control_play_mode") {
        return hasString(arguments, "action") ? ok() : fail("control_play_mode requires action.");
    }
    if (name == "add_child_scene" || name == "remove_child_scene") {
        return hasSceneId(arguments, "child_scene_id") ? ok() : fail(name + " requires child_scene_id.");
    }
    if (name == "set_child_scene_start_active") {
        if (!hasSceneId(arguments, "child_scene_id")) return fail("set_child_scene_start_active requires child_scene_id.");
        return arguments.contains("start_active") && arguments["start_active"].is_boolean()
            ? ok() : fail("set_child_scene_start_active requires start_active.");
    }
    if (name == "load_child_scene_inline") {
        if (!hasSceneId(arguments, "child_scene_id")) return fail("load_child_scene_inline requires child_scene_id.");
        return arguments.contains("load") && arguments["load"].is_boolean()
            ? ok() : fail("load_child_scene_inline requires load.");
    }
    if (name == "create_folder") {
        return hasString(arguments, "name") ? ok() : fail("create_folder requires name.");
    }
    if (name == "rename_resource") {
        return hasString(arguments, "path") && hasString(arguments, "new_name")
            ? ok() : fail("rename_resource requires path and new_name.");
    }
    if (name == "delete_resource") {
        return hasString(arguments, "path") ? ok() : fail("delete_resource requires path.");
    }
    if (name == "import_resource_file") {
        return hasString(arguments, "source_path") && hasString(arguments, "target_dir")
            ? ok() : fail("import_resource_file requires source_path and target_dir.");
    }
    if (name == "link_material") {
        if (!hasEntitySelector(arguments)) return fail("link_material requires entity_id or entity_name.");
        return hasString(arguments, "material_path") ? ok() : fail("link_material requires material_path.");
    }
    if (name == "unlink_material" || name == "remove_entity_from_bundle") {
        return hasEntitySelector(arguments) ? ok() : fail(name + " requires entity_id or entity_name.");
    }
    if (name == "create_material_file") {
        if (!hasEntitySelector(arguments)) return fail("create_material_file requires entity_id or entity_name.");
        return hasString(arguments, "target_dir") ? ok() : fail("create_material_file requires target_dir.");
    }
    if (name == "write_sprite_sheet") {
        return hasString(arguments, "path") ? ok() : fail("write_sprite_sheet requires path.");
    }
    if (name == "add_sprite_sheet_frames") {
        if (!hasEntitySelector(arguments)) return fail("add_sprite_sheet_frames requires entity_id or entity_name.");
        return hasString(arguments, "sheet_path") ? ok() : fail("add_sprite_sheet_frames requires sheet_path.");
    }
    if (name == "create_script") {
        if (!hasEntitySelector(arguments)) return fail("create_script requires entity_id or entity_name.");
        return hasString(arguments, "type") && hasString(arguments, "class_name")
            ? ok() : fail("create_script requires type and class_name.");
    }
    if (name == "attach_script") {
        if (!hasEntitySelector(arguments)) return fail("attach_script requires entity_id or entity_name.");
        return hasString(arguments, "type") && hasString(arguments, "class_name") && hasString(arguments, "path")
            ? ok() : fail("attach_script requires type, class_name, and path.");
    }
    if (name == "update_script_entry" || name == "remove_script_entry") {
        if (!hasEntitySelector(arguments)) return fail(name + " requires entity_id or entity_name.");
        const bool hasIndex = arguments.contains("index") && arguments["index"].is_number_integer();
        if (!hasIndex && !hasString(arguments, "class_name") && !hasString(arguments, "path")) {
            return fail(name + " requires index, class_name, or path.");
        }
        if (name == "update_script_entry" && !hasString(arguments, "new_class_name") &&
            !hasString(arguments, "new_path") && !hasString(arguments, "new_header_path")) {
            return fail("update_script_entry requires new_class_name, new_path, or new_header_path.");
        }
        return ok();
    }
    if (name == "update_script_file") {
        if (!hasString(arguments, "path")) return fail("update_script_file requires path.");
        if (!arguments.contains("content") || !arguments["content"].is_string()) {
            return fail("update_script_file requires string content.");
        }
        fs::path path = fs::path(arguments["path"].get<std::string>()).lexically_normal();
        if (!PathUtils::isSafeRelativePath(path)) {
            return fail("path must be a safe project-relative path.");
        }
        const std::string ext = path.extension().string();
        if (ext != ".lua" && ext != ".cpp" && ext != ".h" && ext != ".hpp") {
            return fail("update_script_file only supports .lua, .cpp, .h, and .hpp files.");
        }
        return ok();
    }
    if (name == "create_source_file") {
        if (!hasString(arguments, "path")) return fail("create_source_file requires path.");
        if (!arguments.contains("content") || !arguments["content"].is_string()) {
            return fail("create_source_file requires string content.");
        }
        fs::path path = fs::path(arguments["path"].get<std::string>()).lexically_normal();
        if (!PathUtils::isSafeRelativePath(path)) {
            return fail("path must be a safe project-relative path.");
        }
        // The same set update_script_file accepts, so a created file stays editable.
        const std::string ext = path.extension().string();
        if (ext != ".cpp" && ext != ".h" && ext != ".hpp") {
            return fail("create_source_file only supports .cpp, .h, and .hpp files.");
        }
        return ok();
    }
    if (name == "set_project_script_dirs") {
        const auto it = arguments.find("directories");
        if (it == arguments.end() || !it->is_array()) {
            return fail("set_project_script_dirs requires a directories array.");
        }
        // Only the executor sees the configured roots that decide which forms are allowed.
        for (const Json& entry : *it) {
            if (!entry.is_string() || entry.get<std::string>().empty()) {
                return fail("directories must contain only non-empty strings.");
            }
        }
        return ok();
    }
    if (name == "set_project_asset_dirs") {
        if (isWrongTypedString(arguments, "assets_dir") || isWrongTypedString(arguments, "lua_dir") ||
                isWrongTypedString(arguments, "terrain_maps_dir")) {
            return fail("assets_dir, lua_dir and terrain_maps_dir must be strings.");
        }
        return hasString(arguments, "assets_dir") || hasString(arguments, "lua_dir") || hasString(arguments, "terrain_maps_dir")
            ? ok() : fail("set_project_asset_dirs requires assets_dir, lua_dir or terrain_maps_dir.");
    }
    if (name == "set_project_logic_language") {
        const std::string language = arguments.value("language", "");
        return language == "lua" || language == "cpp" ? ok() : fail("set_project_logic_language requires language (lua or cpp).");
    }
    if (name == "set_project_cxx_standard") {
        if (!arguments.contains("cxx_standard") || !arguments["cxx_standard"].is_number_integer()) {
            return fail("set_project_cxx_standard requires cxx_standard (" + cxxStandardList() + ").");
        }
        const Json& standard = arguments["cxx_standard"];
        if (standard < cxxStandards[0] || standard > cxxStandards[std::size(cxxStandards) - 1]
                || !isSupportedCxxStandard(standard.get<int>())) {
            return fail("cxx_standard must be " + cxxStandardList() + ".");
        }
        return ok();
    }
    if (name == "update_project_build_file") {
        if (!arguments.contains("content") || !arguments["content"].is_string()) {
            return fail("update_project_build_file requires string content.");
        }
        return ok();
    }
    if (name == "create_bundle_from_entity") {
        if (!hasString(arguments, "bundle_path")) return fail("create_bundle_from_entity requires bundle_path.");
        return hasEntitySelector(arguments) ? ok() : fail("create_bundle_from_entity requires entity_id or entity_name.");
    }
    if (name == "import_bundle_instance") {
        return hasString(arguments, "bundle_path") ? ok() : fail("import_bundle_instance requires bundle_path.");
    }
    if (name == "add_entity_to_bundle") {
        if (!hasEntitySelector(arguments)) return fail("add_entity_to_bundle requires entity_id or entity_name.");
        return arguments.contains("bundle_root_id") ? ok() : fail("add_entity_to_bundle requires bundle_root_id.");
    }
    if (name == "set_standalone_bundle") {
        return hasString(arguments, "bundle_path") ? ok() : fail("set_standalone_bundle requires bundle_path.");
    }
    if (name == "export_project" || name == "generate_shaders") {
        if (arguments.contains("overwrite") && !arguments["overwrite"].is_boolean()) return fail(name + " overwrite must be a boolean.");
        return hasString(arguments, "target_dir") ? ok() : fail(name + " requires target_dir.");
    }
    if (name == "set_post_process_pass") {
        const std::string action = arguments.value("action", "set");
        if (action != "add" && action != "remove" && action != "move" && action != "set") {
            return fail("set_post_process_pass action must be add, remove, move, or set.");
        }
        if (action != "add" && !arguments.contains("pass_index")) return fail("set_post_process_pass requires pass_index.");
        if (action == "move" && !arguments.contains("to_index")) return fail("set_post_process_pass move requires to_index.");
        if (arguments.contains("shader") && !arguments["shader"].is_string()) return fail("set_post_process_pass shader must be a string.");
        if (arguments.contains("enabled") && !arguments["enabled"].is_boolean()) return fail("set_post_process_pass enabled must be a boolean.");
        if (arguments.contains("texture_name") && !arguments["texture_name"].is_string()) return fail("set_post_process_pass texture_name must be a string.");
        if (arguments.contains("texture_path") && !arguments["texture_path"].is_string()) return fail("set_post_process_pass texture_path must be a string.");
        return ok();
    }
    if (name == "inspect_shader_uniforms") {
        if (hasEntitySelector(arguments) || arguments.contains("pass_index")) return ok();
        return fail("inspect_shader_uniforms requires entity_id/entity_name, or pass_index for a post-process pass.");
    }
    if (name == "set_shader_uniform") {
        if (!hasEntitySelector(arguments) && !arguments.contains("pass_index")) {
            return fail("set_shader_uniform requires entity_id/entity_name, or pass_index for a post-process pass.");
        }
        if (!hasString(arguments, "name")) return fail("set_shader_uniform requires name.");
        if (arguments.contains("remove") && !arguments["remove"].is_boolean()) {
            return fail("set_shader_uniform remove must be a boolean.");
        }
        const bool remove = arguments.value("remove", false);
        const bool hasValue = arguments.contains("number_value") || hasObject(arguments, "vector2_value") ||
                              hasObject(arguments, "vector3_value") || hasObject(arguments, "vector4_value");
        if (!remove && !hasValue) {
            return fail("set_shader_uniform requires number_value, vector2_value, vector3_value or vector4_value (or remove=true).");
        }
        return ok();
    }
    if (name == "read_graph" || name == "edit_graph") {
        if (!hasString(arguments, "path")) return fail(name + " requires path.");
        fs::path path = fs::path(arguments["path"].get<std::string>()).lexically_normal();
        if (!PathUtils::isSafeRelativePath(path)) {
            return fail("path must be a safe project-relative path.");
        }
        if (path.extension() != ".shader" && path.extension() != ".logic") {
            return fail(name + " takes a .shader or .logic graph.");
        }
        if (name == "edit_graph" && (!arguments.contains("operations") || !arguments["operations"].is_array())) {
            return fail("edit_graph requires an operations array.");
        }
        return ok();
    }
    if (name == "write_shader_file") {
        if (!hasString(arguments, "path")) return fail("write_shader_file requires path.");
        if (!arguments.contains("content") || !arguments["content"].is_string()) {
            return fail("write_shader_file requires string content.");
        }
        fs::path path = fs::path(arguments["path"].get<std::string>()).lexically_normal();
        if (!PathUtils::isSafeRelativePath(path)) {
            return fail("path must be a safe project-relative path.");
        }
        const std::string ext = path.extension().string();
        if (ext != ".glsl") {
            return fail("write_shader_file takes a .glsl file.");
        }
        return ok();
    }
    if (name == "create_terrain_heightmap") {
        std::string mode = arguments.value("mode", "middle");
        if (mode != "flat" && mode != "middle" && mode != "random_noise" && mode != "fractal_noise") {
            return fail("create_terrain_heightmap mode must be flat, middle, random_noise, or fractal_noise.");
        }
        return ok();
    }
    if (name == "import_project_model") {
        if (!hasString(arguments, "model_path")) {
            return fail("import_project_model requires model_path.");
        }
        if (!PathUtils::isSafeRelativePath(arguments["model_path"].get<std::string>())) {
            return fail("model_path must be a safe project-relative path.");
        }
        return ok();
    }
    if (name == "search_curated_assets") {
        return hasString(arguments, "provider") && hasString(arguments, "query")
            ? ok()
            : fail("search_curated_assets requires provider and query.");
    }
    if (name == "download_curated_asset") {
        if (!hasString(arguments, "provider") || !hasString(arguments, "asset_id") ||
            !hasString(arguments, "title") || !hasString(arguments, "source_url") ||
            !hasString(arguments, "download_url")) {
            return fail("download_curated_asset requires provider, asset_id, title, source_url, and download_url.");
        }
        const std::string url = arguments["download_url"].get<std::string>();
        if (url.rfind("https://", 0) != 0) {
            return fail("download_url must use HTTPS.");
        }
        return ok();
    }
    if (name == "read_resource_file") {
        return hasString(arguments, "path") ? ok() : fail("read_resource_file requires path.");
    }
    if (name == "inspect_scene") {
        return ok();
    }
    if (name == "set_main_camera") {
        if (arguments.value("clear", false)) return ok();
        return hasEntitySelector(arguments) ? ok() : fail("set_main_camera requires entity_id, entity_name, or clear.");
    }
    if (name == "open_scene") {
        return hasString(arguments, "scene_path") ? ok() : fail("open_scene requires scene_path.");
    }
    if (name == "select_scene" || name == "delete_scene" || name == "close_scene") {
        return hasSceneId(arguments, "scene_id") ? ok() : fail(name + " requires scene_id.");
    }
    if (name == "regenerate_mesh_geometry") {
        return hasEntitySelector(arguments) ? ok() : fail("regenerate_mesh_geometry requires entity_id or entity_name.");
    }
    if (name == "save_scene") {
        return isWrongTypedString(arguments, "path") ? fail("save_scene path must be a string.") : ok();
    }
    if (name == "save_project") {
        return isWrongTypedString(arguments, "path") || isWrongTypedString(arguments, "name")
            ? fail("save_project path and name must be strings.") : ok();
    }
    if (name == "set_project_settings") {
        for (const char* key : {"canvas_width", "canvas_height", "window_width", "window_height"}) {
            if (arguments.contains(key) && (!arguments[key].is_number_integer() || arguments[key].get<int>() <= 0)) {
                return fail(std::string("set_project_settings ") + key + " must be a positive integer.");
            }
        }
        if (arguments.contains("vulkan_upload_budget_mib")) {
            const auto& budget = arguments["vulkan_upload_budget_mib"];
            if (!budget.is_number_integer() || budget.get<int64_t>() < 16 || budget.get<int64_t>() > 256)
                return fail("set_project_settings vulkan_upload_budget_mib must be an integer from 16 to 256.");
        }
        if (arguments.contains("max_anisotropy") && (!arguments["max_anisotropy"].is_number_integer() || arguments["max_anisotropy"].get<int64_t>() < 1 || arguments["max_anisotropy"].get<int64_t>() > 16)) {
            return fail("set_project_settings max_anisotropy must be an integer from 1 to 16.");
        }
        if (arguments.contains("image_quality") && (!arguments["image_quality"].is_number_integer() || arguments["image_quality"].get<int64_t>() < 1 || arguments["image_quality"].get<int64_t>() > 100)) {
            return fail("set_project_settings image_quality must be an integer from 1 to 100.");
        }
        if (arguments.contains("loading_scene_id") && (!arguments["loading_scene_id"].is_number_integer() || arguments["loading_scene_id"].get<int64_t>() < 0)) {
            return fail("set_project_settings loading_scene_id must be a scene id, or 0 for none.");
        }
        for (const char* key : {"loading_delay", "loading_timeout", "splash_duration"}) {
            if (arguments.contains(key) && (!arguments[key].is_number() || arguments[key].get<double>() < 0.0)) {
                return fail(std::string("set_project_settings ") + key + " must be a non-negative number.");
            }
        }
        if (arguments.contains("web_max_pixel_ratio") && (!arguments["web_max_pixel_ratio"].is_number() || arguments["web_max_pixel_ratio"].get<double>() < 1.0)) {
            return fail("set_project_settings web_max_pixel_ratio must be a number of at least 1.");
        }
        for (const char* key : {"vsync", "async_loading", "web_resize_canvas", "web_hide_emscripten_ui", "physics_2d", "physics_3d", "lua", "splash_enabled", "compress_images"}) {
            if (arguments.contains(key) && !arguments[key].is_boolean()) {
                return fail(std::string("set_project_settings ") + key + " must be a boolean.");
            }
        }
        for (const char* key : {"scaling_mode", "texture_strategy"}) {
            if (isWrongTypedString(arguments, key)) {
                return fail(std::string("set_project_settings ") + key + " must be a string.");
            }
        }
        if (arguments.contains("text_styles")) {
            const Json& styles = arguments["text_styles"];
            if (!styles.is_array() || !std::all_of(styles.begin(), styles.end(), [](const Json& style) { return hasString(style, "name") && hasString(style, "tags"); })) {
                return fail("set_project_settings text_styles must be a list of name and tags.");
            }
        }
        if (arguments.contains("input_actions")) {
            const Json& actions = arguments["input_actions"];
            if (!actions.is_array() || !std::all_of(actions.begin(), actions.end(), [](const Json& action) {
                    return hasString(action, "name") && action.contains("inputs") && action["inputs"].is_array() &&
                           std::all_of(action["inputs"].begin(), action["inputs"].end(), [](const Json& input) { return input.is_string(); });
                })) {
                return fail("set_project_settings input_actions must be a list of name and inputs, a list of strings.");
            }
        }
        return ok();
    }
    if (name == "create_project" || name == "open_project") {
        return hasString(arguments, "path") ? ok() : fail(name + " requires path.");
    }
    if (name == "copy_resource") {
        return hasString(arguments, "source_path") && hasString(arguments, "target_dir")
            ? ok() : fail("copy_resource requires source_path and target_dir.");
    }
    if (name == "update_material_file") {
        if (!hasString(arguments, "path")) return fail("update_material_file requires path.");
        if (!arguments.contains("content") || !arguments["content"].is_string()) {
            return fail("update_material_file requires string content.");
        }
        return ok();
    }
    if (name == "query_entities") {
        for (const char* key : {"components", "fields"}) {
            if (arguments.contains(key) && !arguments[key].is_array()) return fail(std::string("query_entities takes ") + key + " as a list.");
        }
        return ok();
    }
    if (name == "set_entities_properties") {
        if (!arguments.contains("entity_ids") || !arguments["entity_ids"].is_array() || arguments["entity_ids"].empty()) {
            return fail("set_entities_properties requires a non-empty entity_ids list.");
        }
        if (!arguments.contains("properties") || !arguments["properties"].is_array() || arguments["properties"].empty()) {
            return fail("set_entities_properties requires a non-empty properties list.");
        }
        for (const Json& item : arguments["properties"]) {
            if (!item.is_object() || !hasString(item, "field")) return fail("Each properties entry requires field.");
            const bool values = item.contains("values");
            if (values == item.contains("value")) return fail("Each properties entry takes either values or value.");
            if (values && !item["values"].is_array()) return fail("values is a list with one value per entity.");
        }
        return ok();
    }
    if (name == "set_component_properties") {
        if (!hasEntitySelector(arguments)) return fail("set_component_properties requires entity_id or entity_name.");
        if (!arguments.contains("properties") || !arguments["properties"].is_array() || arguments["properties"].empty()) {
            return fail("set_component_properties requires a non-empty properties array.");
        }
        for (const Json& item : arguments["properties"]) {
            if (!item.is_object() || !hasString(item, "component") || !hasString(item, "property")) {
                return fail("Each properties entry requires component and property.");
            }
            if (!hasAnyValueField(item)) {
                return fail("Each properties entry requires one typed value field.");
            }
        }
        return ok();
    }
    if (name == "add_tilemap_tile") {
        if (!hasEntitySelector(arguments)) return fail("add_tilemap_tile requires entity_id or entity_name.");
        return arguments.contains("rect_index") ? ok() : fail("add_tilemap_tile requires rect_index.");
    }
    if (name == "remove_tilemap_tile" || name == "duplicate_tilemap_tile") {
        if (!hasEntitySelector(arguments)) return fail(name + " requires entity_id or entity_name.");
        return arguments.contains("tile_index") ? ok() : fail(name + " requires tile_index.");
    }
    if (name == "add_animation_action") {
        return hasEntitySelector(arguments) ? ok() : fail("add_animation_action requires entity_id or entity_name.");
    }
    if (name == "remove_animation_action") {
        if (!hasEntitySelector(arguments)) return fail("remove_animation_action requires entity_id or entity_name.");
        return arguments.contains("action_index") ? ok() : fail("remove_animation_action requires action_index.");
    }
    if (name == "set_keyframe_times") {
        if (!hasEntitySelector(arguments)) return fail("set_keyframe_times requires entity_id or entity_name.");
        if (arguments.contains("times") && arguments["times"].is_array()) return ok();
        if (arguments.value("append", false) && arguments.contains("time") && arguments["time"].is_number()) return ok();
        return fail("set_keyframe_times requires times array or append=true with time.");
    }
    if (name == "set_keyframe_easing") {
        if (!hasEntitySelector(arguments)) return fail("set_keyframe_easing requires entity_id or entity_name.");
        if (arguments.contains("easings") && arguments["easings"].is_array()) return ok();
        if (arguments.contains("segment") && arguments.contains("ease")) return ok();
        return fail("set_keyframe_easing requires easings array or segment + ease.");
    }
    if (name == "set_keyframe_track") {
        if (!hasEntitySelector(arguments)) return fail("set_keyframe_track requires entity_id or entity_name.");
        return arguments.contains("times") && arguments["times"].is_array() ? ok() : fail("set_keyframe_track requires a times array.");
    }
    if (name == "undo_editor" || name == "redo_editor") {
        return ok();
    }

    return ok();
}

std::string EditorActionRegistry::describe(const std::string& name, const Json& arguments) {
    std::ostringstream out;
    if (name == "get_editor_guidance") {
        return "Read editor guidance";
    }
    if (name == "get_project_summary") {
        return "Read project summary";
    }
    if (name == "search_resources") {
        const std::string query = stringArg(arguments, "query");
        const std::string type = stringArg(arguments, "type");
        if (!query.empty()) {
            return "Search resources for \"" + query + "\"";
        }
        return (type.empty() || type == "any")
            ? "List project resources"
            : "List project " + type + " resources";
    }
    if (name == "list_scene_entities") {
        return arguments.contains("scene_id")
            ? "List entities in scene " + std::to_string(arguments.value("scene_id", 0u))
            : "List entities in the selected scene";
    }
    if (name == "inspect_entity") {
        return arguments.contains("entity_id")
            ? "Inspect entity " + std::to_string(arguments.value("entity_id", 0u))
            : "Inspect entity \"" + arguments.value("entity_name", "") + "\"";
    }
    if (name == "inspect_component") {
        return "Inspect " + arguments.value("component", "component") + " properties";
    }
    if (name == "list_component_types") {
        return "List editor component types";
    }
    if (name == "search_engine_api") {
        return "Search engine API for \"" + arguments.value("query", "") + "\"";
    }
    if (name == "search_engine_source") {
        return "Search engine source for \"" + arguments.value("query", "") + "\"";
    }
    if (name == "read_engine_source") {
        return "Read engine source " + arguments.value("path", "");
    }
    if (name == "read_output_log") {
        return "Read editor output log";
    }
    if (name == "create_entity") {
        out << "Create " << arguments.value("type", "entity")
            << " entity \"" << arguments.value("name", "Entity") << "\"";
        return out.str();
    }
    if (name == "set_entity_transform") {
        if (arguments.contains("entity_id")) {
            out << "Set transform for entity " << arguments["entity_id"].get<uint64_t>();
        } else {
            out << "Set transform for entity \"" << arguments.value("entity_name", "") << "\"";
        }
        return out.str();
    }
    if (name == "rename_entity") {
        return "Rename entity to \"" + arguments.value("new_name", "") + "\"";
    }
    if (name == "delete_entity") {
        return "Delete entity";
    }
    if (name == "duplicate_entity") {
        return "Duplicate entity";
    }
    if (name == "reparent_entity") {
        return "Reparent entity";
    }
    if (name == "move_entity_order") {
        return "Move entity " + arguments.value("insertion", "relative to target");
    }
    if (name == "select_entities") {
        return arguments.value("clear", false) ? "Clear entity selection" : "Select entity";
    }
    if (name == "add_component") {
        return "Add " + arguments.value("component", "component");
    }
    if (name == "remove_component") {
        return "Remove " + arguments.value("component", "component");
    }
    if (name == "add_body3d_shape") {
        return "Add " + arguments.value("shape_type", "3D collision") + " shape to Body3D";
    }
    if (name == "find_vehicle3d_wheels") {
        return "Find vehicle wheels";
    }
    if (name == "generate_ragdoll_parts") {
        return "Generate ragdoll parts";
    }
    if (name == "add_ik3d_chain") {
        return "Add 3D IK chain to " + arguments.value("bone", "bone");
    }
    if (name == "remove_ik3d_chain") {
        return "Remove 3D IK chain";
    }
    if (name == "bind_skin_2d") {
        return "Bind polygon to 2D bones";
    }
    if (name == "pin_soft_body_vertices") {
        return arguments.value("pinned", true) ? "Pin soft body vertices" : "Unpin soft body vertices";
    }
    if (name == "add_body2d_shape") {
        return "Add " + arguments.value("shape_type", "2D collision") + " shape to Body2D";
    }
    if (name == "set_component_property") {
        return "Set " + arguments.value("component", "component") + "." + arguments.value("property", "property");
    }
    if (name == "set_texture_settings") {
        return "Set texture settings of " + arguments.value("component", "component") + "." + arguments.value("property", "property");
    }
    if (name == "add_project_scene") {
        return "Add scene " + arguments.value("scene_path", "") + " to the project";
    }
    if (name == "create_scene") {
        return "Create " + arguments.value("type", "scene") + " scene \"" + arguments.value("name", "Scene") + "\"";
    }
    if (name == "rename_scene") {
        return "Rename scene to \"" + arguments.value("new_name", "") + "\"";
    }
    if (name == "save_scene") {
        return hasString(arguments, "path") ? "Save scene to " + arguments["path"].get<std::string>() : "Save scene";
    }
    if (name == "save_all_scenes") {
        return "Save all scenes";
    }
    if (name == "set_start_scene") {
        return "Set startup scene " + std::to_string(arguments.value("scene_id", 0u));
    }
    if (name == "set_scene_property") {
        return "Set scene property " + arguments.value("property", "");
    }
    if (name == "control_play_mode") {
        std::string action = arguments.value("action", "control");
        if (!action.empty()) {
            action[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(action[0])));
        }
        return action + " play mode";
    }
    if (name == "add_child_scene") {
        return "Add child scene " + std::to_string(arguments.value("child_scene_id", 0u));
    }
    if (name == "remove_child_scene") {
        return "Remove child scene " + std::to_string(arguments.value("child_scene_id", 0u));
    }
    if (name == "set_child_scene_start_active") {
        return std::string(arguments.value("start_active", true) ? "Enable" : "Disable") + " child scene Start active";
    }
    if (name == "load_child_scene_inline") {
        return std::string(arguments.value("load", true) ? "Load" : "Unload") + " child scene inline";
    }
    if (name == "create_folder") {
        return "Create folder \"" + arguments.value("name", "") + "\"";
    }
    if (name == "rename_resource") {
        return "Rename resource " + arguments.value("path", "");
    }
    if (name == "delete_resource") {
        return "Delete resource " + arguments.value("path", "");
    }
    if (name == "import_resource_file") {
        return "Import file " + arguments.value("source_path", "");
    }
    if (name == "link_material") {
        return "Link material " + arguments.value("material_path", "");
    }
    if (name == "unlink_material") {
        return "Unlink material";
    }
    if (name == "create_material_file") {
        return "Create linked material file";
    }
    if (name == "write_sprite_sheet") {
        return "Write sprite sheet " + arguments.value("path", "");
    }
    if (name == "add_sprite_sheet_frames") {
        return "Add sprite sheet frames";
    }
    if (name == "set_terrain_textures") {
        return "Set terrain textures";
    }
    if (name == "set_editor_camera") {
        return "Move editor camera";
    }
    if (name == "set_terrain_foliage_layer") {
        if (arguments.value("remove", false)) return "Remove terrain foliage layer";
        return arguments.contains("layer_index") ? "Change terrain foliage layer" : "Add terrain foliage layer";
    }
    if (name == "create_terrain_blendmap") {
        return "Create terrain blendmap";
    }
    if (name == "add_terrain_collision") {
        return "Add terrain collision";
    }
    if (name == "create_script") {
        return "Create " + arguments.value("type", "script") + " script " + arguments.value("class_name", "");
    }
    if (name == "attach_script") {
        return "Attach script " + arguments.value("class_name", "");
    }
    if (name == "update_script_entry" || name == "remove_script_entry") {
        const std::string action = (name == "update_script_entry") ? "Update" : "Remove";
        std::string label = arguments.value("class_name", "");
        if (label.empty()) label = arguments.value("path", "");
        return label.empty() ? action + " script entry" : action + " script entry " + label;
    }
    if (name == "update_script_file") {
        return "Update script file " + arguments.value("path", "");
    }
    if (name == "create_source_file") {
        return "Create source file " + arguments.value("path", "");
    }
    if (name == "set_project_script_dirs") {
        const auto it = arguments.find("directories");
        if (it == arguments.end() || !it->is_array() || it->empty()) {
            return "Clear project script directories";
        }
        std::string list;
        for (const Json& entry : *it) {
            if (!entry.is_string()) continue;
            if (!list.empty()) list += ", ";
            list += entry.get<std::string>();
        }
        return list.empty() ? "Set project script directories"
                            : "Set project script directories: " + list;
    }
    if (name == "set_project_asset_dirs") {
        return "Set project asset directories";
    }
    if (name == "check_cpp_build_tools") {
        return "Check C++ build tools";
    }
    if (name == "set_project_cxx_standard") {
        if (arguments.contains("cxx_standard") && arguments["cxx_standard"].is_number_integer()) {
            return "Set project C++ standard to C++" + std::to_string(arguments["cxx_standard"].get<int>());
        }
        return "Set project C++ standard";
    }
    if (name == "set_project_logic_language") {
        return "Write logic graphs as " + std::string(arguments.value("language", "") == "cpp" ? "C++" : "Lua");
    }
    if (name == "update_project_build_file") {
        return "Update ProjectBuild.cmake";
    }
    if (name == "create_bundle_from_entity") {
        return "Create bundle " + arguments.value("bundle_path", "");
    }
    if (name == "import_bundle_instance") {
        return "Import bundle " + arguments.value("bundle_path", "");
    }
    if (name == "add_entity_to_bundle") {
        return "Add entity to bundle";
    }
    if (name == "remove_entity_from_bundle") {
        return "Remove entity from bundle";
    }
    if (name == "make_bundle_component_unique") {
        return "Make bundle component unique";
    }
    if (name == "revert_bundle_component") {
        return "Revert bundle component";
    }
    if (name == "set_standalone_bundle") {
        return "Set standalone bundle " + arguments.value("bundle_path", "");
    }
    if (name == "set_export_shaders") {
        return "Set export shader overrides";
    }
    if (name == "export_project") {
        return "Export project to " + arguments.value("target_dir", "");
    }
    if (name == "generate_shaders") {
        return "Generate shaders to " + arguments.value("target_dir", "");
    }
    if (name == "write_shader_file") {
        return "Write shader " + arguments.value("path", "");
    }
    if (name == "list_graph_node_types") {
        return "List shader graph node types";
    }
    if (name == "read_graph") {
        return "Read graph " + arguments.value("path", "");
    }
    if (name == "edit_graph") {
        return (arguments.value("create", false) ? "Create graph " : "Edit graph ") + arguments.value("path", "");
    }
    if (name == "inspect_shader_uniforms") {
        return "Inspect shader uniforms";
    }
    if (name == "list_post_process_passes") {
        return "List post-process passes";
    }
    if (name == "set_post_process_pass") {
        const std::string action = arguments.value("action", "set");
        if (action == "add") return "Add post-process pass " + arguments.value("shader", "");
        if (action == "remove") return "Remove post-process pass " + std::to_string(arguments.value("pass_index", 0));
        if (action == "move") return "Move post-process pass " + std::to_string(arguments.value("pass_index", 0));
        return "Set post-process pass " + std::to_string(arguments.value("pass_index", 0));
    }
    if (name == "set_shader_uniform") {
        const std::string verb = arguments.value("remove", false) ? "Remove" : "Set";
        if (arguments.contains("pass_index")) {
            return verb + " post-process uniform " + arguments.value("name", "") + " of pass " + std::to_string(arguments.value("pass_index", 0));
        }
        return verb + " shader uniform " + arguments.value("name", "");
    }
    if (name == "create_terrain_heightmap") {
        out << "Create " << arguments.value("mode", "middle")
            << " terrain heightmap";
        if (arguments.contains("entity_id")) {
            out << " for entity " << arguments["entity_id"].get<uint64_t>();
        } else if (arguments.contains("entity_name")) {
            out << " for \"" << arguments.value("entity_name", "") << "\"";
        }
        return out.str();
    }
    if (name == "import_project_model") {
        return "Import model " + arguments.value("model_path", "");
    }
    if (name == "reload_project_model") {
        return "Reload model";
    }
    if (name == "search_curated_assets") {
        return "Search " + arguments.value("provider", "curated assets") +
               " for \"" + arguments.value("query", "") + "\"";
    }
    if (name == "download_curated_asset") {
        return "Download curated asset \"" + arguments.value("title", "Asset") + "\"";
    }
    if (name == "read_resource_file") {
        return "Read resource " + arguments.value("path", "");
    }
    if (name == "inspect_scene") {
        return arguments.contains("scene_id")
            ? "Inspect scene " + std::to_string(arguments.value("scene_id", 0u))
            : "Inspect selected scene";
    }
    if (name == "set_main_camera") {
        return arguments.value("clear", false) ? "Clear main camera" : "Set main camera";
    }
    if (name == "open_scene") {
        return "Open scene " + arguments.value("scene_path", "");
    }
    if (name == "select_scene") {
        return "Select scene " + std::to_string(arguments.value("scene_id", 0u));
    }
    if (name == "close_scene") {
        return "Close scene " + std::to_string(arguments.value("scene_id", 0u));
    }
    if (name == "clear_output_log") {
        return "Clear output log";
    }
    if (name == "regenerate_mesh_geometry") {
        return "Regenerate mesh geometry";
    }
    if (name == "delete_scene") {
        return "Delete scene " + std::to_string(arguments.value("scene_id", 0u));
    }
    if (name == "save_project") {
        return hasString(arguments, "path") ? "Save project to " + arguments["path"].get<std::string>() : "Save project";
    }
    if (name == "set_project_settings") {
        return "Change project settings";
    }
    if (name == "create_project") {
        return "Create project " + arguments.value("path", "");
    }
    if (name == "open_project") {
        return "Open project " + arguments.value("path", "");
    }
    if (name == "copy_resource") {
        return "Copy " + arguments.value("source_path", "") + " to " + arguments.value("target_dir", "");
    }
    if (name == "update_material_file") {
        return "Update material file " + arguments.value("path", "");
    }
    if (name == "set_component_properties") {
        return "Set multiple component properties";
    }
    if (name == "query_entities") {
        return "Query entities";
    }
    if (name == "set_entities_properties") {
        return "Set properties of " + std::to_string(arguments.contains("entity_ids") ? arguments["entity_ids"].size() : 0) + " entities";
    }
    if (name == "add_tilemap_tile") {
        return "Add tilemap tile";
    }
    if (name == "remove_tilemap_tile") {
        return "Remove tilemap tile " + std::to_string(arguments.value("tile_index", 0));
    }
    if (name == "duplicate_tilemap_tile") {
        return "Duplicate tilemap tile " + std::to_string(arguments.value("tile_index", 0));
    }
    if (name == "add_animation_action") {
        return "Add animation action";
    }
    if (name == "remove_animation_action") {
        return "Remove animation action " + std::to_string(arguments.value("action_index", 0));
    }
    if (name == "set_keyframe_times") {
        return "Set keyframe times";
    }
    if (name == "set_keyframe_easing") {
        return "Set keyframe easing";
    }
    if (name == "set_keyframe_track") {
        return "Set keyframe track";
    }
    if (name == "undo_editor") {
        return "Undo " + arguments.value("scope", "scene") + " command";
    }
    if (name == "redo_editor") {
        return "Redo " + arguments.value("scope", "scene") + " command";
    }
    return name;
}

} // namespace doriax::editor::ai

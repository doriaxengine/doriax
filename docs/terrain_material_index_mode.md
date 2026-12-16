# Terrain Material Index Mode

Status: implemented
Scope: terrain data model, terrain shaders, forward/G-buffer terrain rendering, the editor's terrain tools, serialization, scripting bindings and the editor's AI terrain action.

## 1. Overview

The classic terrain shader addresses layers by position: three blend maps hold nine RGB
weight channels, and channel `m * 3 + c` always weights layer `m * 3 + c`. Every square
metre of a terrain therefore draws from the same nine textures, no matter how large the
map is.

Material index mode keeps the three-channel blend model but removes the fixed mapping
from channels to layers. A terrain in this mode stores:

- **one weight map** in `blendMaps[0]`, whose RGB channels are the weights of three
  material slots per texel;
- **one material map** in `materialMap`, holding three 8-bit material ids per terrain
  tile;
- **a material library** in `surfaceLayers`, addressed by those ids and holding up to
  `MAX_TERRAIN_MATERIALS` (64) entries.

Which layers a weight texel blends is therefore decided per tile by the material map,
not globally by the channel index. The mode is opt-in per terrain (`materialIndexMode`)
and the classic path is untouched: scenes without the mode flag render, load and export
exactly as before.

Both maps live in texture space and are sampled in the terrain fragment shader, so they
stay invariant across the terrain's LOD cuts and vertex morphing; no data is stored on
terrain vertices.

## 2. Data Model

| | Classic | Material index |
|---|---|---|
| Weight storage | 3 blend maps (`blendMaps[0..2]`), RGB = 9 fixed layers | 1 weight map (`blendMaps[0]`), RGB = 3 slots |
| Layer identity | positional: `layer = map * 3 + channel` | per tile: RGB ids read from `materialMap` |
| Library size | `MAX_TERRAIN_LAYERS` = 9 | `MAX_TERRAIN_MATERIALS` = 64 |
| Texture uniform inputs | height map, 3 blend maps, detail array | height map, weight map, material map, detail array |
| Per-layer parameters | `u_fs_terrainLayers` | `u_fs_terrainMaterials` |

### 2.1 `TerrainComponent` fields

```cpp
// engine/core/component/TerrainComponent.h
Texture materialMap;          // per-tile ids, RGB = slots 0..2, RGBA8, NEAREST
bool materialIndexMode = false;
std::vector<Texture> blendMaps;       // blendMaps[0] is the weight map in index mode
std::vector<TerrainSurfaceLayer> surfaceLayers; // material library, up to 64 in index mode
```

Constants:

| Constant | Value | Purpose |
|---|---|---|
| `MAX_TERRAIN_BLENDMAPS` | 3 | classic weight map slots; index mode reads slot 0 only |
| `MAX_TERRAIN_LAYERS` | 9 | classic layer limit |
| `MAX_TERRAIN_MATERIALS` | 64 | index-mode library capacity |
| `TERRAIN_WEIGHT_SUPERSAMPLE` | 4 | recommended weight samples per tile axis in each direction |

`getTerrainLayerLimit(terrain)` returns `MAX_TERRAIN_MATERIALS` in index mode and
`MAX_TERRAIN_LAYERS` otherwise. `hasTerrainSurfaceLayers(terrain)` always returns true
in index mode, so index terrains always compile the PBR terrain shader variant
(`HAS_TERRAIN_PBR`) that owns the material uniform block.

### 2.2 Material map

- **Format**: RGBA8, alpha opaque. R, G and B each store one 8-bit material id. The
  id is the index into `surfaceLayers`; `0` is a valid id.
- **Spatial meaning**: one texel per terrain tile (the terrain's detail-tile grid).
  All texels in a tile share the same ids.
- **Sampling**: `CLAMP_TO_EDGE`, nearest filtering, no mip chain. The shader executes
  `texelFetch` on it, so ids are never interpolated.
- **Sync rule**: the material map resolution is the tile grid. When the material map
  exists, the editor locks the id-map size to it and derives the weight map size as
  `tileGrid * TERRAIN_WEIGHT_SUPERSAMPLE`. When creating a new index terrain, the
  editor creates the material map at the current blend-map resolution and the weight
  map at `resolution * TERRAIN_WEIGHT_SUPERSAMPLE` (for example 512 × 512 ids over the
  tile grid and 2048 × 2048 weight samples).

### 2.3 Weight map (`blendMaps[0]`)

- **Format**: RGBA8, alpha opaque. RGB are the weights of slot 0, 1 and 2.
- **Spatial meaning**: a continuous weight field over the terrain. Its texel grid can
  be an integer multiple of the material map grid (`TERRAIN_WEIGHT_SUPERSAMPLE`);
  the shader derives the ratio from the two texture sizes (`weightSize / tileGrid`),
  so any weight map resolution works, including 1:1 maps inherited from classic mode.
- **Normalization**: each weight texel's three channels are expected to sum to 1.
  The editor's brush keeps this invariant while painting; the shader tolerates inputs
  whose sum differs by clamping the base contribution to zero and dividing by the
  accumulated weight.
- **Sampling**: bilinear, base level (`textureLod(..., 0.0)`), clamped to the terrain
  bounds. Each tile reads only the block of weight texels that belongs to it.

### 2.4 Material library entries (`TerrainSurfaceLayer`)

Every material keeps the existing layer fields:

| Field | Effect in index mode |
|---|---|
| `colorTexture` | Albedo, sRGB-decoded and multiplied by `colorFactor.rgb` |
| `colorFactor` | Linear tint, applied to both PBR and color-only materials |
| `uvScale`, `uvOffset` | Per-material tiling transform, applied to every map of the material |
| `pbr` | Enables normal/surface maps and PBR shading for the material |
| `normalTexture`, `normalStrength` | Tangent-space normal map when `pbr` |
| `roughness/metallic/occlusion` textures and factors | Packed into one surface slice when present (or passed as factors) |
| `heightTexture` | Height stored in the packed surface slice's alpha, used only as a blend bias when present |

A color-only material (`pbr == false`) still receives its sRGB-to-linear conversion and
tint in index mode. Its texture alpha is **not** treated as a blending height.

## 3. Shaders and Rendering

### 3.1 Uniform data

`fs_terrain_layers_t` (`u_fs_terrainLayers`) still carries the nine classic layers and a
`params` vector:

| Component | Meaning |
|---|---|
| `params.x` | `1.0` while the material map is loaded and index mode is active, else `0.0` |
| `params.y` | Material map width in texels (`0` when not loaded) |
| `params.z` | Material library size (capped at `MAX_TERRAIN_MATERIALS`) |
| `params.w` | Reserved |

`fs_terrain_materials_t` (`u_fs_terrainMaterials`) carries the full library keyed by id:

```glsl
uniform u_fs_terrainMaterials {
    vec4 colorFactor[MAX_TERRAIN_MATERIALS]; // rgb tint (linear), a = 1.0 on a PBR material
    vec4 uvTransform[MAX_TERRAIN_MATERIALS]; // xy scale, zw offset
    vec4 surface[MAX_TERRAIN_MATERIALS];     // roughness, metallic, normal strength, occlusion strength
    vec4 slices[MAX_TERRAIN_MATERIALS];      // color slice, normal slice, surface slice (-1 = none)
} terrainMaterials;
```

The block is only uploaded when index mode is active and the material map is loaded;
the classic path skips the upload. Both blocks index their member arrays with ids read
from the material map, which is legal in GLSL ES 3.00 and desktop GLSL because the
arrays are members of a uniform block, not standalone sampler arrays.

### 3.2 Detail texture array

`getTerrainDetailArray()` packs every layer's maps into one `sampler2DArray`:

- In index mode it allocates exactly one color slice per material (no rounding to
  groups of three), followed by any normal slice and one packed surface slice per PBR
  material. Missing maps get neutral slices (white color/surface, flat normal).
- `normalSlice[i]` and `surfaceSlice[i]` are recorded per material; `-1` means the map
  is absent. The slice table travels in `terrainMaterials.slices[id]`.
- Even a map-free index library builds a 1 × 1 neutral array, so every valid id still
  samples a defined slice instead of collapsing onto one fallback texture.
- The array is shared between terrains with identical source files, as in classic mode.
  Sizes are capped at `MAX_TERRAIN_DETAIL_SIZE` and an array that would exceed 512 MB
  falls back to 512 px sources.

### 3.3 Texture bindings

`loadTerrainTextures()` binds, for index mode:

1. `u_heightMap` (vertex stage);
2. `u_terrainDetail` (fragment) with the packed array or the white fallback array;
3. `u_terrainMaterialMap` (fragment) with nearest/clamp settings or the white fallback;
4. `u_blendMap` (fragment) with `blendMaps[0]` or black;
5. `u_blendMap1` / `u_blendMap2` are bound black: index mode never reads them, and
   leftover classic maps stay unbound so they cannot fail a texture set.

### 3.4 Fragment evaluation (`engine/shaderlib/includes/terrain_fs.glsl`)

`getTerrainSurface(baseColor, baseNormal, baseRoughness, baseMetallic)` is used by both
the forward color pass and the G-buffer pass. When `terrainLayers.params.x > 0.5`:

1. **Tile coordinates.** `v_terrainTextureCoords` spans the terrain. The fragment's
   position in tile space is `v_terrainTextureCoords * tileGrid - 0.5`; its integer
   part is the base tile and its fraction is the bilinear position inside that tile.
2. **Four-tile kernel.** The fragment evaluates the 2 × 2 tiles around it (`baseTile`
   plus `(0,0)`, `(1,0)`, `(0,1)`, `(1,1)`, clamped to the grid) weighted by
   `(1 - frac)` / `frac` on each axis. The four kernel weights sum to 1.
3. **Per-tile lookup.** For each of those four tiles:
   - Fetch its three ids with `texelFetch(u_terrainMaterialMap, tile, 0)`.
   - Clamp the weight-map sample coordinate to that tile's own block
     (`tile * superSample` to `tile * superSample + superSample - 1`) and sample the
     weight map bilinearly there. Clamping prevents a bilinear weight tap from reading
     a neighbouring tile's weights while keeping a smooth field inside the tile.
4. **Slot accumulation.** For each slot `c` with `weight = tileWeight[c] * kernel > 0`:
   - Decode `id = round(ids[c] * 255)`.
   - If `id >= materialCount`, the slot is invalid: its weight is skipped (the base
     color keeps that share), which keeps tiles valid when materials are removed or a
     library shrinks.
   - Otherwise subtract the weight from the base share, read the material's parameters
     from `terrainMaterials[id]`, sample its detail slices with its scale/offset, and
     accumulate color, normal, roughness, metallic and occlusion using the layer height
     bias.
5. **Base and normalization.** Any weight not claimed by a valid material slot goes to
   the terrain material's base color and factors. The accumulated color/normal/factors
   are divided by the total weight; if the total is zero the base surface is returned.
   Normal accumulation uses whiteout-style per-plane normals and is renormalized.

Why the four-tile kernel instead of sampling one tile's ids with the fragment's blended
weight: a fragment near a tile border sees weights from a neighbour. Indexing those
weights with only the base tile's ids would fade towards materials the base tile never
names. Evaluating each tile with its own ids and cross-fading by the bilinear kernel
lets neighbouring materials cross-fade over one tile width while preserving per-tile
id authority.

### 3.5 Material evaluation rules

`sampleTerrainLayer()` shares the surface rules between classic and indexed paths:

- **PBR material (`colorFactor.a > 0.5`)**: color is converted from sRGB and tinted;
  roughness/metallic start from the material factors; when a surface slice exists, the
  packed `.r/.g/.b/.a` multiply occlusion/roughness/metallic and supply blend height,
  respectively; normal maps replace the geometry normal through the layer's tiling
  transform.
- **Indexed color-only material**: color is sRGB-decoded and tinted; roughness,
  metallic, normal and occlusion remain the base values; blend height is 1.0, so the
  slot weight alone decides the blend.
- **Classic color-only layer**: keeps its raw color and uses texture alpha as the
  blending height, preserving classic terrain appearance.

`addTerrainSample()` applies `pow(height, TERRAIN_HEIGHT_CONTRAST)` only when height is
below 1.0, so the common case (no height map) skips the power entirely.

### 3.6 Renderer integration (`RenderSystem`)

- `getTerrainDetailArray()` builds the indexed slice layout when `materialIndexMode` is
  set and the array holds at least one material, even if no material owns a texture.
- `applyTerrainLayersUniform()` fills the classic arrays only while the classic branch
  is actually drawn (index mode with no loaded material map still falls back to the
  classic layout). It always writes `params`.
- `applyTerrainMaterialsUniform()` fills and uploads `fs_terrain_materials_t` only in
  index mode with a loaded material map, for both the forward and G-buffer passes.
- Uniform block indices (`FS_TERRAIN_MATERIALS`) are resolved in
  `ShaderData`/`Submesh` for both passes; missing blocks resolve to `-1` and skip upload.
- `loadTerrainTextures()` binds only the weight map, material map and detail array in
  index mode (`coveredMaps = 1`).
- Terrain entity destruction releases `materialMap` along with height/blend maps and
  the detail array.

## 4. Editor

### 4.1 Mode switch and map creation

`TerrainEditWindow::setMaterialIndexMode()` (Texture Paint → **Index mode**) toggles
the flag and, when enabling, creates any missing maps as part of the same undo group.
The Properties panel also exposes raw `materialIndexMode` and `materialMap` rows for
direct property edits; those do not create maps automatically, so the terrain editor
remains the convenient path. When the window toggle enables the mode:

- If the material map exists, its width is the tile grid.
- Else if `blendMaps[0]` exists, its width is taken as the tile grid (this is what a
  map inherited from classic mode is assumed to be, so switching modes does not
  silently rescale existing data).
- Otherwise the current blend-map resolution is used.
- A missing weight map is created at `grid * TERRAIN_WEIGHT_SUPERSAMPLE`; a missing
  material map is created at `grid × grid`.

The Texture Paint panel shows **Weight map** (`blendMaps[0]`) and **Material map**
rows. `drawMapSettings()` locks the material map to the weight map's tile grid (or
shows the weight map at `materialMapWidth * TERRAIN_WEIGHT_SUPERSAMPLE` when the
material map exists) and exposes create / recreate / remove with the other maps'
undo semantics.

### 4.2 Material list

- In index mode the list shows up to 64 entries as **Material N**; adding appends an
  empty `TerrainSurfaceLayer`.
- Removal is restricted to the last entry while index mode is on, because the material
  map stores absolute ids and erasing a middle entry would repoint every higher id.
  When `surfaceLayers` holds hidden entries above the current limit, removal waits
  until the mode exposes them again.
- All material parameters remain editable: tint, UV scale/offset, texture, and for PBR
  materials the normal/surface maps and factors.
- Removing the last material when it is still referenced by ids is harmless: ids beyond
  `materialCount` fall back to the base surface.

### 4.3 Painting

`TerrainEditWindow::applyBrush()` writes the weight map and, in index mode, the material
map in the same stamp:

- **Coverage.** In index mode, blend coverage is the brush falloff directly (the core
  reaches weight 1 in a single stamp), instead of the classic `brushStrength * flow *
  dt` trickle. `Normalize` is always on in index mode and its checkbox is disabled:
  the three slot weights are shares of the tile.
- **Tile lookup.** For each touched weight texel the brush maps it to its tile in the
  material map, then finds the selected material id among the tile's three ids.
- **Slot replacement.** If the selected material is not in the tile, the brush picks
  the slot with the least total weight over that tile's weight block, writes the
  selected id there, marks the tile dirty in the material map, and redistributes the
  replaced slot's old weight across the other two slots so every sampled texel keeps
  summing to 1.
- **Slot growth.** The active slot moves towards 1 by the coverage,
  `painted = current + (1 - current) * coverage`, and the other two slots are scaled
  to `(1 - painted) / otherSum` (or zeroed if no other weight exists). Rescaling
  instead of lerping each channel makes the sum invariant even for imported tiles
  whose weights did not sum to 1.
- **Whole-tile writeback.** The weight map writes every weight texel of each touched
  tile and extends the dirty region to full tile bounds, so ids and weights never
  disagree at tile edges. Sub-half-step (0.5/255) coverage skips touching ids so
  quantization cannot rewrite ids for no visible change.
- **Paint base** clears all three weight channels with the same coverage, leaving ids
  untouched so weight below 1 lets the terrain material base color show through.
- **Undo.** A stroke takes before-pixels for both maps and produces one
  `TerrainMapPatchCmd` per map; `endStroke()` wraps both in a `GroupCmd` so one
  Ctrl+Z restores the weight map and material map together. Patch commands apply only
  while the bound file matches the patch path/geometry.
- **Editable files.** Imported maps are edited in place now: `ensureEditableMap()`
  forces pixel loading and only converts/repoints when the file itself needs format
  conversion, instead of copying the scene's map into a new `terrain_edit_*` file on
  every first stroke. Maps owned by the editor keep their `terrain_edit_*` naming.

Painting a layer requires the weight map and, in index mode, the material map to
exist; `isEditingScene()` and the brush panel both check this so a stroke can never run
without a target.

### 4.4 Serialization, migration and code

- `Stream::encodeTerrainComponent()` writes `materialIndexMode: true` (omitted in
  classic mode) and `materialMap` when set. `decodeTerrainComponent()` resets both
  fields first, so absent keys mean classic mode.
- Loading keeps up to `MAX_TERRAIN_MATERIALS` surface layers regardless of mode, so a
  terrain switched back to classic keeps its hidden entries, and binding to classic
  never truncates the library.
- `Project` asset path migration and texture collection visit `materialMap`;
  `Factory` code generation emits `materialIndexMode` and `materialMap`; `Catalog` and
  `Properties` expose `materialMap` and `materialIndexMode` with terrain-texture update
  flags.
- C++ API on `Terrain`: `setMaterialMap(path)`, `setMaterialIndexMode(bool)`,
  `isMaterialIndexMode()`, `getNumMaterials()`, and the existing layer API uses the
  mode's layer limit. Lua bindings expose the same methods plus the
  `TerrainComponent` properties `materialMap` and `materialIndexMode`.
- Editor AI action `set_terrain_textures` accepts `material_index_mode` and
  `material_map_path` alongside the existing blend-map and layer fields; `layer_index`
  is validated against the active mode's limit.

### 4.5 File reliability

Terrain maps (PNG heightmaps, weight/material maps), generated thumbnails and
framebuffer-saved material thumbnails are written through
`FileUtils::writeFileAtomically()`: the encoder writes a sibling temporary file and
renames it over the destination. The UI polls thumbnails and map files by path; atomic
publication prevents readers from opening a half-written PNG and reporting a missing
texture. `TerrainMapFileWriter` performs the PNG encoding/writing on its background
worker and flushes pending writes before unused-map garbage collection.

### 4.6 Shader cache invalidation

The bundled shader cache directory version is bumped (`v110`) so existing installs
rebuild the terrain shaders. In addition, `ShaderBuilder` records a SHA-1 signature of
the embedded/bundled shader sources beside each cached `.sdat`
(`<cache>.sources.sha1`) and treats a cache entry as stale when the signature differs,
so future shader source edits invalidate built-in caches without another manual version
bump.

## 5. Compatibility and Limits

- **Classic mode is unchanged.** With `materialIndexMode == false`, the shader runs
  the classic branch over `blendMaps[0..2]`, 9 positional layers, and texture alpha
  blending height. Existing scenes, layers and Lua scripts behave identically.
- **Renderer fallback.** If index mode is enabled but the material map has no loaded
  width (missing file or still loading), `params.x` is 0 and the classic branch is
  drawn; ids are never sampled out of range.
- **Material count.** Up to 64 materials per terrain. Ids are stored as 8-bit values in
  the material map; a slot whose id is `>= materialCount` contributes no material and
  keeps its weight on the base. Each material can own up to three detail slices;
  64 × 3 = 192 slices stays below the guaranteed 256-layer minimum of
  `MAX_ARRAY_TEXTURE_LAYERS`.
- **Material removal.** Only the last material can be removed in index mode, because
  ids are absolute. Removing the last one leaves ids above the new count harmless
  (they fall back to base).
- **Weight map resolution.** Recommended size is 4 weight samples per tile in each
  direction (`TERRAIN_WEIGHT_SUPERSAMPLE`), which gives smooth falloff inside tiles;
  the shader derives the supersample factor from `weightSize / tileGrid` and works at
  1:1 as well.
- **Memory.** The detail array's total byte budget is checked when building; arrays
  above 512 MB fall back to 512 px slices. Detail sources are downscaled to the largest
  source's size capped at `MAX_TERRAIN_DETAIL_SIZE` (2048 px).
- **Hidden data when switching modes.** `blendMaps[1..2]` are ignored by indexed
  rendering but kept in the data model; `surfaceLayers` above 9 are ignored by classic
  rendering but kept for switching back.

## 6. Source Map

| Area | Files |
|---|---|
| Component / data model | `engine/core/component/TerrainComponent.h`, `engine/core/object/Terrain.h/.cpp` |
| Renderer enums and shader data | `engine/core/render/Render.h`, `engine/core/shader/ShaderData.cpp` |
| Uniform blocks, bindings, detail array, uploads | `engine/core/subsystem/RenderSystem.h/.cpp` |
| Terrain fragment shader | `engine/shaderlib/includes/terrain_fs.glsl` |
| Shader defines and cache invalidation | `editor/shader/ShaderBuilder.h/.cpp`, `editor/App.cpp` |
| Serialization / resource migration / codegen | `editor/Stream.cpp`, `editor/Project.cpp`, `editor/Factory.cpp` |
| Properties and catalog | `editor/Catalog.cpp`, `editor/window/Properties.cpp` |
| Terrain editor (mode switch, maps, brush, undo) | `editor/window/TerrainEditWindow.h/.cpp`, `editor/util/TerrainMapUtils.h/.cpp`, `editor/command/type/GroupCmd.h/.cpp` |
| Atomic file writes | `editor/util/FileUtils.h`, `editor/util/TerrainMapFileWriter.cpp`, `editor/util/GraphicUtils.cpp`, `editor/window/ResourcesWindow.cpp` |
| Script bindings | `engine/core/script/binding/ECSClassesLua.cpp`, `engine/core/script/binding/ObjectClassesLua.cpp` |
| Editor AI action | `editor/ai/EditorActionRegistry.cpp`, `editor/ai/EditorActionExecutor.cpp` |

## 7. Validation

Build the editor, then verify terrain shaders offline for desktop GLSL and GLSL ES:

```bash
doriax-editor-cmd shaders --out /tmp/shaders --format json \
  --backend opengl --backend opengles \
  --shader "mesh:Uv1,Puc,Shw,Nor,Ter,Tpb,Dlo" \
  --shader "gbuffer:Uv1,Nor,Ter,Tpb,Mrt"
```

All listed variants generate for `glsl410` and `glsl300es`.

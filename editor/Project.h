// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "Scene.h"
#include "service/WebPortal.h"
#include "Catalog.h"
#include "render/SceneRender.h"
#include "command/CommandHistory.h"
#include "render/preview/MaterialRender.h"
#include "Conector.h"
#include "Generator.h"
#include "ScriptDebugger.h"
#include "util/SourceMaps.h"
#include "Configs.h"
#include "util/EntityBundle.h"
#include "util/ScriptParser.h"
#include "util/ScopedDefaultEntityPool.h"
#include "util/CxxStandards.h"
#include "util/NativePlugins.h"
#include "logic/LogicGraphCompiler.h"
#include "util/ProjectLock.h"
#include "util/SpriteSheet.h"

#include "yaml-cpp/yaml.h"

#include <cfloat>
#include <filesystem>
#include <chrono>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <tuple>
#include <atomic>
#include <future>
#include <mutex>

namespace doriax::editor{

    struct LocalBuildSettings;

    enum class SceneType{
        SCENE_3D,
        SCENE_2D,
        SCENE_UI
    };

    enum class ScenePlayState {
        STOPPED,
        SAVING,
        LOADING,
        PLAYING,
        PAUSED,
        CANCELLING
    };

    enum class SceneReload {
        NONE,
        ASK,
        ASKED,
        NOW
    };

    enum class InsertionType{
        BEFORE,
        AFTER,
        INTO
    };

    enum class TabType{
        SCENE,
        CODE_EDITOR,
        IMAGE_VIEWER,
        GRAPH_EDITOR
    };

    struct TabEntry{
        TabType type;
        std::string filepath;
    };

    struct SceneMaxValues {
        unsigned int maxSubmeshes = 0;
        unsigned int maxTilemapTilesRect = 0;
        unsigned int maxTilemapTiles = 0;
        unsigned int maxTilemapFrames = 0;
        unsigned int maxExternalBuffers = 0;
        unsigned int maxSpriteFrames = 0;
        unsigned int maxSpriteAnimationFrames = 0;
        unsigned int maxContainerBoxes = 0;
        unsigned int maxBones = 0;
        unsigned int maxShapes2D = 0;
        unsigned int maxShapePoints2D = 0;
        unsigned int maxShapes3D = 0;
        unsigned int maxShapeVertices3D = 0;
        unsigned int maxShapeIndices3D = 0;
    };

    // An array of fixed size in exports: its row in Project Settings and the macro that sizes it
    struct Capacity {
        const char* label;
        const char* macro;
        unsigned int SceneMaxValues::* value;
        unsigned int engineDefault;
    };

    inline constexpr Capacity capacityRows[] = {
        {"Submeshes per Mesh", "MAX_SUBMESHES", &SceneMaxValues::maxSubmeshes, MAX_SUBMESHES},
        {"Tilemap Rects", "MAX_TILEMAP_TILESRECT", &SceneMaxValues::maxTilemapTilesRect, MAX_TILEMAP_TILESRECT},
        {"Tiles per Tilemap", "MAX_TILEMAP_TILES", &SceneMaxValues::maxTilemapTiles, MAX_TILEMAP_TILES},
        {"Tilemap Frames", "MAX_TILEMAP_FRAMES", &SceneMaxValues::maxTilemapFrames, MAX_TILEMAP_FRAMES},
        {"Sprite Frames", "MAX_SPRITE_FRAMES", &SceneMaxValues::maxSpriteFrames, MAX_SPRITE_FRAMES},
        {"Container Boxes", "MAX_CONTAINER_BOXES", &SceneMaxValues::maxContainerBoxes, MAX_CONTAINER_BOXES},
        {"External Buffers", "MAX_EXTERNAL_BUFFERS", &SceneMaxValues::maxExternalBuffers, MAX_EXTERNAL_BUFFERS},
        {"Bones per Skin", "MAX_BONES", &SceneMaxValues::maxBones, MAX_BONES},
        {"Shapes per 2D Body", "MAX_SHAPES_2D", &SceneMaxValues::maxShapes2D, MAX_SHAPES_2D},
        {"Points per 2D Shape", "MAX_SHAPE_POINTS_2D", &SceneMaxValues::maxShapePoints2D, MAX_SHAPE_POINTS_2D},
        {"Shapes per 3D Body", "MAX_SHAPES_3D", &SceneMaxValues::maxShapes3D, MAX_SHAPES_3D},
        {"Vertices per 3D Shape", "MAX_SHAPE_VERTICES_3D", &SceneMaxValues::maxShapeVertices3D, MAX_SHAPE_VERTICES_3D},
        {"Indices per 3D Shape", "MAX_SHAPE_INDICES_3D", &SceneMaxValues::maxShapeIndices3D, MAX_SHAPE_INDICES_3D},
    };

    struct ChildSceneRef {
        uint32_t id = NULL_PROJECT_SCENE;
        bool startActive = true;
    };

    // What a command found, for its undo
    struct ModifiedMark {
        bool modified = false;
        uint64_t save = 0;
    };

    class ModifiedFlag {
    private:
        bool modified = false;
        uint64_t save = 0; // the last save or load of the scene

    public:
        operator bool() const { return modified; }
        operator ModifiedMark() const { return {modified, save}; }

        ModifiedFlag& operator=(bool value) { modified = value; return *this; }
        // after a later save the file holds something else
        ModifiedFlag& operator=(const ModifiedMark& found) { return *this = found.modified || found.save != save; }

        void setSaved() {
            static std::atomic<uint64_t> saves{0};
            save = ++saves;
            modified = false;
        }
    };

    struct SceneProject{
        uint32_t id = NULL_PROJECT_SCENE;
        std::string name = "Unknown";
        Scene* scene = nullptr;
        SceneType sceneType;
        std::vector<Entity> entities;
        // a click in the viewport passes these and their children
        std::set<Entity> unselectableEntities;
        Entity mainCamera = NULL_ENTITY;
        Entity defaultCamera = NULL_ENTITY;
        // copy of the camera of the parent scene that shows this one inline
        Entity inlineViewCamera = NULL_ENTITY;
        SceneRender* sceneRender = nullptr;
        std::vector<Entity> selectedEntities;
        fs::path filepath;
        bool needUpdateRender = true;
        // Extra frames to keep drawing after a change so late async uploads still show.
        int renderSettleFrames = 0;
        // Bumped on structural changes so the Structure window can cache its tree.
        uint64_t structureVersion = 0;
        ModifiedFlag isModified;
        // The file as last read or written, to notice outside edits
        fs::file_time_type fileTime{};
        fs::file_time_type pendingFileTime{};
        std::string fileHash;
        SceneReload reload = SceneReload::NONE;
        // Closed by a failed reload, opened again once fixed
        bool reopenTab = false;
        bool reopenInline = false;
        // True while the id has never reached disk, so a scene replacing this one
        // can take it over instead of drawing a new one
        bool transientId = false;
        bool isVisible = false;
        bool opened = true;
        bool expandedInline = false;
        // parents whose undo steps changed it inline
        std::set<uint32_t> inlineHistories;
        SceneDisplaySettings displaySettings;
        ScenePlayState playState = ScenePlayState::STOPPED;
        YAML::Node playStateSnapshot;
        // track keys, which the snapshot may leave out
        std::unordered_map<Entity, ModelTrackKeys> playStateKeys;
        std::set<Entity> playStateEntities;
        // in the snapshot and not in the list
        std::vector<Entity> playModelNodes;
        // as Play found them, on the editor's scene
        std::map<std::filesystem::path, std::vector<EntityBundle::Instance>> playBundleInstances;
        Entity playMainCamera = NULL_ENTITY;
        // this runtime's entities before the unload
        std::vector<Entity> playBundleEntities;
        SceneMaxValues maxValues;
        std::set<ShaderKey> shaderKeys;
        // Keys may miss variants: file changed outside the editor, or saved before all of it loaded
        bool shaderKeysStale = false;
        // Loaded only while a file is renamed, and never drawn
        bool temporary = false;
        // Content hash of the bundle version its instances hold, by bundle path: the scene
        // stores only their roots, and the file can change while it is open
        std::map<std::string, std::string> bundleHashes;
        std::vector<ChildSceneRef> childScenes;
        std::vector<SceneScriptSource> cppScripts;
        std::vector<BundleSceneInfo> bundles;
        // FBX model path -> the import its saved model parts were built from
        std::map<std::string, std::string> imports;
        YAML::Node editorCameraState;
    };

    struct NestedBundleRecovery {
        std::filesystem::path path;
        Entity rootEntity = NULL_ENTITY;
        std::vector<EntityBundle::EntityMember> members;
    };

    struct NodeRecoveryEntry {
        YAML::Node node;
        size_t transformIndex = 0;
        std::vector<EntityBundle::EntityMember> members;
        std::map<Entity, ComponentMask> overrides;
        std::vector<NestedBundleRecovery> nestedBundles;
    };

    using NodeRecovery = std::map<std::string, NodeRecoveryEntry>;

    struct SharedMoveRecoveryEntry {
        Entity oldParent;
        size_t oldIndex;
        size_t hasTransform;
    };

    struct TerrainEditorSettings {
        int brushMode = 0;           // TerrainBrushMode::Raise
        int brushShape = 0;          // TerrainBrushShape::Circle
        int brushFalloff = 0;        // TerrainBrushFalloff::Smooth
        float brushSize = 4.0f;
        float brushStrength = 0.3f;  // normalized flow per second at full falloff
        float brushRotation = 0.0f;  // degrees, turns the brush mask
        std::string brushMaskPath;   // grayscale falloff, and the Stamp brush's relief
        float flattenHeight = 0.5f;
        int terraceSteps = 8;
        float noiseSize = 4.0f;      // width of one noise feature in world units
        int heightMapResolution = 512;
        int blendMapResolution = 512;
        int densityMapResolution = 512;
        bool normalizeBlendPaint = true;
        bool heightMapStartAtMiddle = true;
        bool flattenPickOnStroke = true;
        std::string placeAssetPath;
        bool placeInstanced = true;      // one draw per asset instead of one entity per object
        float placeSpacing = 2.0f;
        float placeMinScale = 1.0f;      // 1.0 keeps the scale the model file authored
        float placeMaxScale = 1.0f;
        float placeRotationJitter = 1.0f;
        float placeAlignToNormal = 0.0f;

        bool paintUseMask = false;       // restrict texture paint to a slope and height range
        float paintMinSlope = 0.0f;      // degrees
        float paintMaxSlope = 90.0f;
        float paintMinHeight = 0.0f;     // normalized against the terrain maxHeight
        float paintMaxHeight = 1.0f;
    };

    // Manual picks on top of the shaders every export mode collects from the scenes
    struct ShaderOverrides {
        std::set<ShaderKey> additions;
        std::set<ShaderKey> exclusions;
    };

    struct SourceCodeExportSettings {
        std::set<ShaderBackend> graphicBackends;
        bool graphicBackendsConfigured = false;
    };

    struct DesktopExportSettings {
        ShaderBackend graphicBackend = ShaderBackend::GLCore;
        bool graphicBackendConfigured = false;
    };

    struct ApplicationSettings {
        std::string name;  // empty = project name
        std::string identifier = "com.yourcompany.project";
        std::string version = "1.0";
        unsigned int build = 1;  // Apple build number and Android version code
    };

    // Name, identifier, version and build below are overrides: empty (or 0)
    // means the ApplicationSettings value.

    struct WebProjectSettings {
        std::string applicationName;
        std::filesystem::path favicon;
        std::filesystem::path customHtmlShell;
        std::string headInclude;
        bool resizeCanvasToWindow = true;
        bool hideEmscriptenUI = false;
        // Most framebuffer pixels per CSS pixel, 1 or more
        float maxPixelRatio = 2.0f;
        // Its SDK is loaded for the WebPortal class
        WebPortalType portal = WebPortalType::NONE;
        // For portals that identify the game, like GameDistribution
        std::string portalGameId;
    };

    struct LinuxProjectSettings {
        std::string applicationName;
        std::string comment;
        std::string categories = "Game;";
    };

    struct WindowsProjectSettings {
        std::string productName;
        std::string companyName;
        std::string fileVersion;
        std::string productVersion;
    };

    struct MacOSProjectSettings {
        std::string applicationName;
        std::string bundleIdentifier;
        std::string versionName;
        std::string buildNumber;
        std::filesystem::path icon;
        bool highDpi = true;
    };

    enum class IOSOrientation {
        Any,
        Portrait,
        Landscape
    };

    struct IOSProjectSettings {
        std::string applicationName;
        std::string bundleIdentifier;
        std::string versionName;
        std::string buildNumber;
        std::filesystem::path icon;
        IOSOrientation orientation = IOSOrientation::Any;
        bool hideStatusBar = true;
        bool hideHomeIndicator = true;
        bool supportsHighRefreshRate = true;
        // Google Mobile Ads is linked only when enabled
        bool admobEnabled = false;
        std::string admobAppId;
        // NSUserTrackingUsageDescription, which the consent form's IDFA message needs
        std::string trackingUsageDescription;
        // StoreKit 2 for InAppPurchase is compiled only when enabled
        bool storeKitEnabled = false;
    };

    enum class AndroidOrientation {
        Unspecified,
        Portrait,
        Landscape,
        SensorPortrait,
        SensorLandscape,
        FullSensor
    };

    struct AndroidProjectSettings {
        std::string applicationName;
        std::string packageName;
        unsigned int versionCode = 0;
        std::string versionName;
        std::filesystem::path launcherIcon;
        std::filesystem::path adaptiveIconForeground;
        std::filesystem::path adaptiveIconBackground;
        unsigned int minSdk = 21;
        unsigned int targetSdk = 36;
        AndroidOrientation orientation = AndroidOrientation::Unspecified;
        bool abiArmeabiV7a = true;
        bool abiArm64V8a = true;
        bool abiX86 = true;
        bool abiX86_64 = true;
        std::set<std::string> permissions;
        bool allowBackup = true;
        bool fullscreen = true;
        bool keepScreenOn = false;
        // Google Mobile Ads and Google Play Billing are compiled in only when enabled
        bool admobEnabled = false;
        std::string admobAppId;
        bool billingEnabled = false;
    };

    // Google's sample AdMob apps, which only serve test ads. Exports fall back to them.
    inline constexpr const char* androidSampleAdMobAppId = "ca-app-pub-3940256099942544~3347511713";
    inline constexpr const char* iosSampleAdMobAppId = "ca-app-pub-3940256099942544~1458002511";

    // Lowest Android API levels of Google Mobile Ads and Google Play Billing
    inline constexpr unsigned int admobMinAndroidSdk = 24;
    inline constexpr unsigned int billingMinAndroidSdk = 23;

    using SharedMoveRecovery = std::map<std::string, SharedMoveRecoveryEntry>;

    struct ComponentRecoveryEntry {
        Entity entity;
        YAML::Node node;
    };

    using ComponentRecovery = std::map<std::string, ComponentRecoveryEntry>;

    class Project{
    private:

        Conector conector;
        Generator generator;
        ScriptDebugger debugger;
        SourceMaps sourceMaps;

        std::string name;

        unsigned int canvasWidth;
        unsigned int canvasHeight;
        Scaling scalingMode;
        TextureStrategy textureStrategy;
        unsigned int maxAnisotropy;
        int vulkanUploadBudgetMiB = Engine::defaultVulkanUploadBudgetMiB;
        unsigned int appliedMaxAnisotropy; // used until the project is reopened
        std::map<std::string, std::string> textStyles;
        std::map<std::string, std::vector<std::string>> inputActions;
        bool vsyncEnabled;
        WindowMode windowMode;
        unsigned int windowWidth;
        unsigned int windowHeight;
        bool windowResizable;
        std::string windowTitle;  // empty = use the project name
        std::filesystem::path windowIcon;  // project-relative image path; empty = no icon
        std::filesystem::path assetsDir;
        std::filesystem::path luaDir;
        std::filesystem::path terrainMapsDir;  // inside the assets dir
        // given to one export from the command line, never saved
        std::filesystem::path luaDirOverride;
        std::vector<std::filesystem::path> scriptDirs;  // extra C++ include and source roots
        int cxxStandard;  // C++ standard for Play and exported builds
        LogicLanguage logicLanguage;  // what logic graphs are written as, unless one sets its own
        bool physics2DEnabled;  // Box2D in exported builds; Play always has it
        std::set<std::string> disabledPlugins;  // plugin folders the builds leave out
        std::map<std::string, std::string> libraryPlugins;  // plugin library ones it uses, by version
        bool physics3DEnabled;  // Jolt in exported builds; Play always has it
        bool luaEnabled;  // Lua in exported builds; Play always has it
        SceneMaxValues capacities;  // export floors, for what scripts make at runtime
        SceneMaxValues playCapacities; // what an export would hold of the scenes that play
        std::chrono::steady_clock::time_point playCapacitiesCheck;
        bool packNativeResources;
        bool compressImages;
        int imageQuality; // 100 keeps every pixel
        bool versionControlMetadata;
        ShaderOverrides shaderOverrides;
        SourceCodeExportSettings sourceCodeExportSettings;
        DesktopExportSettings desktopExportSettings;
        ApplicationSettings applicationSettings;
        WebProjectSettings webProjectSettings;
        LinuxProjectSettings linuxProjectSettings;
        WindowsProjectSettings windowsProjectSettings;
        MacOSProjectSettings macOSProjectSettings;
        IOSProjectSettings iosProjectSettings;
        AndroidProjectSettings androidProjectSettings;
        CommandHistory projectHistory;

        uint32_t startSceneId;
        LoadingSettings loadingSettings;
        TerrainEditorSettings terrainEditorSettings;
        bool simulateTouch;
        Vector2 playAspect;

        // True while project.yaml holds the only copy of this user's editor state
        bool workspaceMigrationPending = false;

        // True while the model describes what is on disk at projectPath.
        // createTempProject() resets it and then points projectPath at the project it
        // is about to open, so a non-empty projectPath alone does not imply it.
        bool modelLoaded = false;
        bool missingFilesWait = false;

        // True when the standalone build sources need an update on the main thread
        std::atomic<bool> generatedSourcesDirty{false};

        // a move made during Play, or frames renamed in a sheet
        struct PendingRename {
            std::filesystem::path from;
            std::filesystem::path to;
            std::string sheetPath;
            std::map<std::string, std::string> frames;
        };
        std::vector<PendingRename> pendingRenames;

        std::vector<SceneProject> scenes;
        uint64_t scenesRevision = 0;
        int sceneTypeChanges = 0;  // queued by setSceneType
        int modelLoads = 0;        // replaced models whose file is still read
        int stopCleanups = 0;      // queued by finalizeStop

        // Play or Debug waits for the programs beforePlay started
        struct PluginWait {
            bool active = false;
            bool debug = false;
            uint32_t sceneId = 0;
            std::string stop; // a plugin's reason not to start
        };
        PluginWait pluginWait;
        uint32_t debugScene = 0;

        // Scenes project.yaml lists that could not be loaded, the position they held
        // in that list and the view state kept for them. They never become a
        // SceneProject, so a save would otherwise drop them from the shared file.
        std::vector<std::pair<size_t, std::filesystem::path>> unresolvedScenes;
        std::map<std::string, YAML::Node> unresolvedSceneStates;
        std::vector<TabEntry> tabs;

        struct PlayRuntimeScene {
            uint32_t sourceSceneId = NULL_PROJECT_SCENE;
            SceneProject* runtime = nullptr; // Scene used by the Engine while playing
            bool ownedRuntime = false;       // true when runtime was cloned and must be deleted
            bool initialized = false;        // true when scripts and library are initialized
            bool initializing = false;       // true while its scripts run, to stop re-entrant init
        };

        struct PlaySession {
            uint32_t mainSceneId = NULL_PROJECT_SCENE;
            std::vector<PlayRuntimeScene> runtimeScenes;
            // What its viewport showed when another one took the engine
            bool hasStoredScenes = false;
            Scene* storedMainScene = nullptr;
            std::vector<Scene*> storedLayers;
            // Shader variants the copies retired by a reload loaded, recorded at Stop
            std::map<uint32_t, std::set<ShaderKey>> retiredShaderKeys;
            std::atomic<bool> cancelled{false};
            std::atomic<bool> startupThreadDone{false};  // Set when connect thread exits
            std::atomic<bool> startupSucceeded{false};   // True only if finalizeStart was called
            std::atomic<bool> faulted{false};            // A callback failed, Stop comes next
            bool started = false;                        // playStarted was sent
            std::set<std::string> dataTextures;          // given as pixels before Play
        };

        mutable std::mutex playSessionMutex;
        std::shared_ptr<PlaySession> activePlaySession;
        // Mirrors activePlaySession, read where the mutex may already be held
        std::atomic<bool> playSessionLive{false};
        // Call with playSessionMutex held
        void setActivePlaySession(std::shared_ptr<PlaySession> session);

        SceneProject* createRuntimeCloneFromSource(const SceneProject* source);
        void prepareRuntimeScene(PlayRuntimeScene& entry);
        void prepareRuntimeScripts(const PlayRuntimeScene& entry);
        // asChild: SceneManager::addChildScene puts the stack on top of the running scenes
        std::shared_ptr<PlaySession> buildRuntimeSceneStack(uint32_t sceneId, std::vector<size_t>& stackIndices, bool asChild = false);
        void retireRuntimeStack(uint32_t sceneId);
        Entity getSceneCamera(const SceneProject* sceneProject) const;
        void cleanupPlaySession(const std::shared_ptr<PlaySession>& session);
        void forgetPlayTextures(const PlaySession& session) const;

        SceneRender* createSceneRender(SceneType type, Scene* scene) const;
        Entity createDefaultCamera(SceneType type, Scene* scene) const;
        Entity createRuntimeCamera3D(Scene* scene, const SceneProject* source) const;
        void warnChildSceneCamera(const SceneProject* runtime) const;
        Ray screenToRayFromCamera(const CameraComponent& camera, float x, float y) const;
        // one of the open scenes, not a copy made for Play
        const SceneProject* getEditedScene(const Scene* scene) const;
        bool hasShownIcon(Scene* scene, Entity entity) const;
        // billboardView: the view, when another may have drawn last
        AABB getEntityWorldAABB(Scene* scene, Entity entity, Scene* mainScene, const CameraComponent* billboardView) const;
        // showsGuides: icons, bones and occluders of the scene
        AABB getEntityLocalAABB(Scene* scene, Entity entity, bool showsGuides = true, const CameraComponent* billboardView = nullptr) const;
        struct RayHit {
            Entity entity = NULL_ENTITY;
            int instance = -1;
            float distance = FLT_MAX;
            size_t index = 0;
        };
        // render: the scene's view, whose hidden gizmos are skipped
        void findBestEntityByRay(const std::vector<Entity>& entities, Scene* scene, const Ray& ray, Scene* mainScene, SceneType sceneType, const CameraComponent& view, const SceneRender* render, bool selectableOnly, bool precise, RayHit& best) const;
        // FLT_MAX for a miss, false when only the GPU knows the shape
        bool raycastMesh(Scene* scene, Entity entity, const Matrix4& matrix, const Ray& ray, float& nearest) const;
        bool raycastShape(Scene* scene, Entity entity, const Ray& ray, const CameraComponent& view, float& nearest, int& instance) const;
        bool selectEntitiesInRect(uint32_t sceneId, const std::vector<Entity>& entities, Scene* scene, const CameraComponent& view, Vector2 start, Vector2 end, bool inlineChild = false);
        uint32_t selectedScene;
        uint32_t selectedSceneForProperties;

        using MaterialLinkKey = std::tuple<uint32_t, Entity, unsigned int>;
        struct MaterialLinkEntry {
            std::string filePath;
            std::filesystem::file_time_type lastWriteTime;
            bool missing = false; // the link comes back with the file
        };

        std::filesystem::path projectPath;
        ProjectLock projectLock;
        // isTempProject() cache
        mutable std::filesystem::path tempCheckPath;
        mutable bool tempCheckResult = false;
        // triangles of the meshes under the mouse
        struct RayMesh {
            uint64_t signature = 0;
            std::vector<Vector3> corners;
        };
        mutable std::map<std::pair<const Scene*, Entity>, RayMesh> rayMeshes;
        bool resourcesFocused;
        std::map<MaterialLinkKey, MaterialLinkEntry> materialFileLinks;
        std::chrono::steady_clock::time_point lastMaterialRefreshTime;
        static constexpr double materialRefreshIntervalSec = 0.2;
        std::chrono::steady_clock::time_point lastSceneFileCheckTime;
        static constexpr double sceneFileCheckIntervalSec = 1.0;
        void askSceneOverwrite(const SceneProject& sceneProject, std::function<void()> onYes, std::function<void()> onNo);
        void checkSceneFiles();
        bool askSceneReload();

        std::map<std::filesystem::path, EntityBundle> entityBundles;
        std::vector<std::filesystem::path> standaloneBundles;  // built without a scene instance

        // FBX imports run on any thread; their models reload on the main one
        struct FbxImportFailure {
            uintmax_t size = 0;
            std::filesystem::file_time_type time;
        };
        // A glTF or OBJ model as it was read, by its file
        struct ModelFile {
            std::weak_ptr<const void> model;
            std::map<std::string, std::string> hashes; // of its file and the ones it links
            bool known = false; // the hashes were taken
            bool broken = false;
            std::function<std::shared_ptr<void>()> swap; // puts what was read again in the place of the model
        };
        struct ModelFileScan {
            std::map<std::filesystem::path, FbxImportFailure> failedImports;
            std::map<std::string, ModelFile> models;
        };
        std::mutex fbxImportMutex;
        std::mutex fbxImportCallMutex; // held for a whole importFbxModel call
        std::atomic<bool> fbxImportsPaused{false};
        std::set<std::filesystem::path> exportedImports; // FBX an export's scenes use, kept as they are
        std::set<std::filesystem::path> modelReloads; // files whose loaded models may be out of date
        std::map<std::filesystem::path, FbxImportFailure> failedFbxImports;
        std::map<std::string, ModelFile> modelFiles;
        std::chrono::steady_clock::time_point lastModelFileCheck;
        static constexpr double modelFileCheckIntervalSec = 1.0;
        // Declared last, so it waits for the scan before the members it uses go
        std::future<ModelFileScan> modelFileScan;

        struct SheetImport {
            PackedSheet packed;
            // of the packing the sprites may still have
            unsigned int previousWidth = 0;
            unsigned int previousHeight = 0;
            uint64_t generation = 0;
        };
        // by their path in the assets
        std::map<std::string, SheetImport> sheetImports;
        uint64_t sheetGeneration = 0;
        std::mutex sheetImportMutex; // one import at a time
        std::chrono::steady_clock::time_point lastSheetCheck;
        static constexpr double sheetCheckIntervalSec = 1.0;
        bool sheetScanAll = true;
        std::map<std::string, uint64_t> sheetScanBase; // generations the scan began with
        // after the mutex its scan locks
        std::future<std::map<std::string, SpriteSheetImporter::Result>> sheetImportScan;

        // packs the sheets whose source changed; any thread
        std::map<std::string, SpriteSheetImporter::Result> packSpriteSheets(const std::filesystem::path& assetsRoot,
            const std::filesystem::path& importRoot, const std::map<std::string, std::string>& known, bool all, bool powerOfTwo);
        void applySheetImport(const std::string& sheetPath, const SpriteSheetImporter::Result& result);
        void applySpriteSheets(const std::map<std::string, SpriteSheetImporter::Result>& results);
        // every sheet, after the assets root moved
        void repackSpriteSheets();
        // the frames as packed now; true when one changed
        bool syncSheetSprites(EntityRegistry* registry);
        void syncSheetSprites();
        // what stops the export of a sheet sprite, empty when nothing
        std::string findSheetSpriteProblem(EntityRegistry* registry, const std::string& place);
        // an empty new path removes them
        void moveSheetImports(const std::filesystem::path& oldRelative, const std::filesystem::path& newRelative);
        bool visitAssetPathsInSheetFiles(const std::function<bool(std::string&)>& transform, std::vector<std::filesystem::path>* failed = nullptr);

        // The glTF and OBJ models in memory, with what is known of their files
        std::map<std::string, ModelFile> collectModelFiles() const;
        // Reads the changed ones again, on any thread; one still being written waits, unless it has to be now
        static void checkModelFiles(std::map<std::string, ModelFile>& models, bool now);
        void takeModelFileScan(ModelFileScan&& scan);
        // Finds what changed since the last scan
        void checkModelFilesNow();
        void queueModelReload(const std::filesystem::path& modelPath);
        // Reloads the models loaded from an older file or import; false while one of them is still loading
        bool reloadModelFile(const std::filesystem::path& modelPath, bool synchronous = false);
        // Applies the queued reloads and returns a file left waiting for a model still loading
        std::filesystem::path applyModelReloads(bool synchronous);
        // FBX files the loaded scenes use, with the scenes where a model of one is not loaded
        std::map<std::filesystem::path, std::vector<const SceneProject*>> collectSceneModelFiles() const;
        void updateSceneImports(SceneProject* sceneProject);

        std::string libName;

        template<typename T>
        T* findScene(uint32_t sceneId) const;

        Entity createNewEntity(uint32_t sceneId, std::string entityName);
        bool createNewComponent(uint32_t sceneId, Entity entity, ComponentType component);
        // inPlay: only what the arrays hold now, not what a model file or a script can add
        void calculateMaxValues(const EntityRegistry* registry, SceneMaxValues& maxValues, bool inPlay = false) const;
        void resetEngineConfigs(bool executeViewChanged);
        void resetConfigs();

        void updateSceneCppScripts(SceneProject* sceneProject);
        void updateSceneBundles(SceneProject* sceneProject);
        void removeBundleInstanceTracking(uint32_t sceneId, Entity rootEntity);
        void removeBundleInstanceTracking(SceneProject* sceneProject, Entity rootEntity);

        std::vector<std::filesystem::path> collectLogicGraphs() const;
        std::vector<std::string> collectLogicLuaScripts() const;
        std::vector<SceneScriptSource> collectLogicCppScripts() const;
        std::vector<BundleSceneInfo> collectAllBundles() const;

        void pauseEngineScene(Scene* scene, bool pause) const;

        void registerSceneManager();
        ResourceList collectPlaySceneResources(uint32_t sceneId);
        void registerBundleManager();
        void keepPlayBundleInstances(SceneProject* sceneProject);
        void unloadOnDemandBundles(SceneProject* sceneProject);
        void restorePlayBundleEntities(SceneProject* sceneProject);
        void keepImportedInstances(SceneProject* sceneProject);
        void restorePlayBundleInstances(SceneProject* sceneProject);

        SceneProject* findSceneProjectByScene(Scene* scene);

        static bool matchesRelativePath(const fs::path& relativeBase, const fs::path& currentPath);
        static bool matchesRelativeString(const fs::path& relativeBase, const std::string& currentPath);
        static std::vector<ChildSceneRef>::iterator findChildScene(std::vector<ChildSceneRef>& childScenes, uint32_t childSceneId);
        static std::vector<ChildSceneRef>::const_iterator findChildScene(const std::vector<ChildSceneRef>& childScenes, uint32_t childSceneId);
        static bool eraseChildSceneReference(std::vector<ChildSceneRef>& childScenes, uint32_t childSceneId);
        static bool remapRelativePath(const fs::path& oldRelative, const fs::path& newRelative,
                          const fs::path& currentPath, fs::path& updatedPath);
        static bool remapScriptEntryPaths(ScriptEntry& scriptEntry, const fs::path& oldRelative,
                          const fs::path& newRelative);
        // Absolute paths: Lua entries match against the Lua root, C++ entries against the project.
        bool remapScriptPathsInRegistry(EntityRegistry* registry, const fs::path& oldPath,
                        const fs::path& newPath);
        bool cleanupScriptPathsInRegistry(EntityRegistry* registry, const fs::path& deletedPath);
        // Runs transform over every stored asset reference (component textures and cubemap
        // faces, model and sound filenames, text fonts), rewriting the value in place.
        static bool visitAssetPathsInRegistry(EntityRegistry* registry, const std::function<bool(std::string&)>& transform);
        // The files of those references
        static ResourceList collectResourcesInRegistry(EntityRegistry* registry, const std::unordered_set<Entity>& skipped = {});
        // without what is under an on-demand bundle
        ResourceList collectSceneResources(uint32_t sceneId, EntityRegistry* registry);
        // Same for Lua script entries; C++ ones are build inputs kept project-relative.
        static bool visitLuaPathsInRegistry(EntityRegistry* registry, const std::function<bool(std::string&)>& transform);
        // Unwritten files go in failed
        // of the project, or only those under root
        bool visitAssetPathsInMaterialFiles(const std::function<bool(std::string&)>& transform, std::vector<std::filesystem::path>* failed = nullptr,
            const std::filesystem::path& root = {});
        bool visitMaterialFiles(const std::function<bool(Material&)>& visit, std::vector<std::filesystem::path>* failed = nullptr,
            const std::filesystem::path& root = {});
        // Runs an asset transform over every scene, entity bundle and material file,
        // marking what changed.
        void applyAssetPathChange(const std::function<bool(std::string&)>& transform);
        // Applies a transform to every shader file path (materials, components, scene defaults
        // and post-process passes) across all scenes and entity bundles, flagging shader reloads
        // and marking affected scenes/bundles modified. The transform mutates the path in place
        // and returns whether it changed.
        void applyCustomShaderPathChange(const std::function<bool(std::string&)>& transform);
        void applyBundleMaterialChange(const std::function<bool(std::string&)>& transform);
        void remapSubgraphFunctions(const fs::path& oldRelative, const fs::path& newRelative);
        bool removeMissingChildSceneReferences(SceneProject& sceneProject);
        bool detachChildSceneFromParents(uint32_t childSceneId, const std::set<uint32_t>& skippedSceneIds);

        void destroyPlayCreatedEntities(SceneProject* sceneProject);
        void finalizeStart(SceneProject* mainSceneProject, PlaySession& session);
        void finalizeStop(SceneProject* mainSceneProject, std::vector<PlayRuntimeScene> runtimeScenes, const std::map<uint32_t, std::set<ShaderKey>>& playShaderKeys, bool started);
        void runPlayStartup(const std::shared_ptr<PlaySession>& session, uint32_t sceneId, const LocalBuildSettings& buildSettings);
        // beforePlay, then the start once its programs end
        void preparePlay(uint32_t sceneId, bool debug);
        void startPlay(uint32_t sceneId);
        void startDebugRun(uint32_t sceneId);
        void endPluginWait();
        void failPlayStartup(const std::shared_ptr<PlaySession>& session, uint32_t sceneId, const std::string& message,
                     const std::string& alertTitle = "", const std::string& alertMessage = "");
        bool saveSceneFile(SceneProject* sceneProject, const std::filesystem::path& path, bool stopTransientPreviews = true);
        bool saveSceneForPlayStartup(SceneProject* sceneProject);
        bool saveLoadedSceneOnStop(SceneProject* loadedSceneProject, SceneProject* editorScene, bool keepModified);
        bool saveSceneShaderKeys(const SceneProject* sceneProject);
        bool writeSceneToPath(uint32_t sceneId, const std::filesystem::path& path, bool stopTransientPreviews = true, bool deferGenerator = false);
        void writeSceneSource(const SceneProject* sceneProject);
        bool hasMissingSceneSources() const;
        void writeSceneSources(bool onlyMissing, std::string* unmade = nullptr);
        void configureGenerator();
        void saveModifiedChildScenes(uint32_t sceneId, std::function<void(bool)> callback = nullptr);
        bool hasSceneUnsavedChangesImpl(uint32_t sceneId, std::unordered_set<uint32_t>& visited) const;
        void saveSceneListSequentially(std::vector<uint32_t> sceneIds, std::function<bool(uint32_t)> needsSave, std::function<void(bool)> callback);
        void ensureStartScene();
        void clearSceneHistories();

        void collectStartActiveScenes(uint32_t sceneId, std::vector<uint32_t>& activeSceneIds);

        uint32_t createNewSceneInternal(std::string sceneName, SceneType type, uint32_t previousSceneId);

        // Restore the view state kept while a file was unreadable, put the scene back
        // at its listed position, and roll back what a failed load built. Reordering
        // invalidates pointers into scenes.
        void applyRetainedSceneState(SceneProject& sceneProject);
        void restoreUnresolvedScenePosition(const std::filesystem::path& filepath);
        void discardHalfLoadedScene(SceneProject* sceneProject, bool appended);

        void markReferencedSceneIdsPersisted(EntityRegistry* registry);
        bool clearEntityReferencesInScene(SceneProject& sceneProject, uint32_t sceneId);
        void purgeReferencesToScene(uint32_t sceneId);
        std::vector<std::filesystem::path> findProjectFiles(const std::function<bool(const std::string&)>& matches) const;
        struct SceneFile;
        std::future<std::shared_ptr<SceneFile>> pendingSceneOpen;
        void readSceneForOpen(fs::path path, uint32_t previous, bool confirmed);
        void openSceneInternal(fs::path filepath, uint32_t sceneToClose, const SceneFile* prepared = nullptr);
        bool loadSceneInternal(fs::path filepath, bool opened, bool isNewScene, bool loadSceneData, const SceneFile* prepared);
        // false when another editor holds the folder
        bool lockFolder(const std::filesystem::path& path, ProjectLock& lock) const;

        // the open scenes, and the copies Play runs of child scenes and layers
        void forEachLoadedScene(const std::function<void(SceneProject&)>& visit);
        // reloads what uses the shader, or any shader file when null
        void flagCustomShaderUsers(const std::string* shader);
        // what was built from the image's size or transparency
        void flagTextureUsers(const std::string& path);
        // the maps of the loaded terrains, and the images of their layers
        std::set<std::string> getTerrainImages();
        // the image files of loaded textures, as last seen
        std::unordered_map<std::string, std::filesystem::file_time_type> textureFileTimes;
        std::vector<std::string> textureChecks;
        std::chrono::steady_clock::time_point nextTextureRound;

    public:
        // with the files of the bundles nested in it
        static ResourceList collectBundleResources(const std::map<fs::path, EntityBundle>& bundles, const fs::path& bundlePath);

        // Factory defaults, also used by the settings dialog to restore a value
        static constexpr unsigned int defaultCanvasWidth = 1280;
        static constexpr unsigned int defaultCanvasHeight = 720;
        static constexpr Scaling defaultScalingMode = Scaling::FITWIDTH;
        static constexpr TextureStrategy defaultTextureStrategy = TextureStrategy::NONE;
        static constexpr unsigned int defaultMaxAnisotropy = 4;
        static constexpr bool defaultVSyncEnabled = true;
        static constexpr WindowMode defaultWindowMode = WindowMode::WINDOWED;
        static constexpr unsigned int defaultWindowWidth = defaultCanvasWidth;
        static constexpr unsigned int defaultWindowHeight = defaultCanvasHeight;
        static constexpr bool defaultWindowResizable = true;
        static constexpr const char* defaultWindowTitle = "";
        static constexpr const char* defaultAssetsDir = ".";
        static constexpr const char* defaultLuaDir = ".";
        static constexpr const char* defaultTerrainMapsDir = "terrain_maps";
        static constexpr bool defaultPackNativeResources = false;
        static constexpr bool defaultCompressImages = false;
        static constexpr int defaultImageQuality = 100;
        static constexpr bool defaultVersionControlMetadata = true;
        static constexpr bool defaultPhysics2DEnabled = true;
        static constexpr bool defaultPhysics3DEnabled = true;
        static constexpr bool defaultLuaEnabled = true;
        static constexpr int defaultCxxStandard = cxxStandards[0];
        static constexpr LogicLanguage defaultLogicLanguage = LogicLanguage::LUA;

        Project();

        // Live-derive the shader keys a scene needs from its current components
        // (used at scene save and by the Export window's pre-populated list).
        void collectSceneShaderKeys(const SceneProject* sceneProject, std::set<ShaderKey>& shaderKeys, bool includeRuntimeEntities = false) const;
        std::string hashShaderKeySources(const SceneProject* sceneProject, const YAML::Node& sceneNode, const std::string& contentHash = {}) const;
        bool hasStaleShaderKeys(const SceneProject* sceneProject, const YAML::Node& sceneNode, const std::string& contentHash = {}) const;
        // Changes not drawn yet or pending loads would leave a save without all its keys
        bool wouldSaveStaleShaderKeys(const SceneProject* sceneProject) const;
        // Listed keys the scenes do not use as they are; those of a scene not drawn yet count as used
        std::set<ShaderKey> findUnusedShaderKeys() const;
        void forgetShaderKeys(const std::set<ShaderKey>& shaderKeys);

        std::string getName() const;
        void setName(std::string name);

        void setCanvasSize(unsigned int width, unsigned int height);
        unsigned int getCanvasWidth() const;
        unsigned int getCanvasHeight() const;

        void setScalingMode(Scaling scalingMode);
        Scaling getScalingMode() const;

        void setTextureStrategy(TextureStrategy textureStrategy);
        TextureStrategy getTextureStrategy() const;

        void setMaxAnisotropy(unsigned int maxAnisotropy);
        unsigned int getMaxAnisotropy() const;
        void setVulkanUploadBudgetMiB(int mib);
        int getVulkanUploadBudgetMiB() const;

        // name and tags of the [style] tag, see TextStyles
        void setTextStyles(const std::map<std::string, std::string>& textStyles);
        const std::map<std::string, std::string>& getTextStyles() const;

        // name and inputs of each, see Input::setActionBindings
        void setInputActions(const std::map<std::string, std::vector<std::string>>& inputActions);
        const std::map<std::string, std::vector<std::string>>& getInputActions() const;

        void setVSyncEnabled(bool enabled);
        bool isVSyncEnabled() const;

        void setWindowMode(WindowMode windowMode);
        WindowMode getWindowMode() const;

        void setWindowSize(unsigned int width, unsigned int height);
        unsigned int getWindowWidth() const;
        unsigned int getWindowHeight() const;

        void setWindowResizable(bool resizable);
        bool isWindowResizable() const;

        // Stored title; empty means "use the project name"
        void setWindowTitle(const std::string& title);
        std::string getWindowTitle() const;

        void setWindowIcon(const std::filesystem::path& iconPath);
        std::filesystem::path getWindowIcon() const;

        // Window configuration for generated/exported desktop builds,
        // with the title fallback already resolved
        WindowSettings getWindowSettings() const;

        void setAssetsDir(const std::filesystem::path& assetsDir);
        std::filesystem::path getAssetsDir() const;

        void setLuaDir(const std::filesystem::path& luaDir);
        void setLuaDirOverride(const std::filesystem::path& luaDir);
        std::filesystem::path getLuaDir() const;

        // where the Terrain Editor writes its maps
        void setTerrainMapsDir(const std::filesystem::path& terrainMapsDir);
        std::filesystem::path getTerrainMapsDir() const;

        // Roots added to the C++ build: each is an include directory, and the
        // sources under it compile without a script component referencing them.
        void setScriptDirs(std::vector<std::filesystem::path> scriptDirs);
        const std::vector<std::filesystem::path>& getScriptDirs() const;
        // with the C++ that plugins make
        std::vector<std::filesystem::path> getBuildScriptDirs() const;
        bool isInsideScriptDirs(const std::filesystem::path& path) const;

        void setCxxStandard(int standard);
        int getCxxStandard() const;
        void setLogicLanguage(LogicLanguage language);
        LogicLanguage getLogicLanguage() const;
        // the C++ scripts of scenes and bundles, and C++ logic graphs
        std::vector<SceneScriptSource> collectAllSceneCppScripts(bool reportUnmade = false) const;

        void setPhysics2DEnabled(bool enabled);
        bool isPhysics2DEnabled() const;

        void setDisabledPlugins(const std::set<std::string>& plugins);
        const std::set<std::string>& getDisabledPlugins() const;
        void setLibraryPlugins(const std::map<std::string, std::string>& plugins);
        const std::map<std::string, std::string>& getLibraryPlugins() const;
        std::vector<NativePluginInfo> collectEnabledPlugins(bool warnInvalid) const;

        void setPhysics3DEnabled(bool enabled);
        bool isPhysics3DEnabled() const;

        void setLuaEnabled(bool enabled);
        bool isLuaEnabled() const;

        void setCapacities(const SceneMaxValues& capacities);
        const SceneMaxValues& getCapacities() const;

        // Absolute roots stored references are relative to: assets for textures, models,
        // sounds and fonts ("asset://"), Lua for script entries ("lua://").
        std::filesystem::path getAssetsPath() const;
        std::filesystem::path getLuaPath() const;

        std::filesystem::path normalizeToProjectRelative(const std::filesystem::path& path) const;
        std::filesystem::path resolveAssetPath(const std::filesystem::path& assetRelative) const;
        std::filesystem::path normalizeToAssetsRelative(const std::filesystem::path& path) const;
        static bool remapRelativeString(const std::filesystem::path& oldRelative, const std::filesystem::path& newRelative,
                        const std::string& currentPath, std::string& updatedPath);
        // False for files the assets root only reaches with "..", which the runtime cannot resolve.
        bool isInsideAssetsPath(const std::filesystem::path& path) const;
        std::filesystem::path resolveLuaPath(const std::filesystem::path& luaRelative) const;
        // a script entry's Lua file, or its logic graph's script
        std::filesystem::path resolveLuaSource(const std::filesystem::path& luaRelative) const;
        std::filesystem::path normalizeToLuaRelative(const std::filesystem::path& path) const;
        // a C++ script's header, or the one its plugin makes
        std::filesystem::path resolveScriptHeader(const std::filesystem::path& path, const std::filesystem::path& headerPath) const;

        // Applies new roots: referenced files outside them are moved in keeping their
        // layout, then every stored reference is rewritten and saved. False with error on failure.
        bool changeAssetRoots(const std::filesystem::path& newAssetsDir, const std::filesystem::path& newLuaDir, std::string* error = nullptr);
        std::string checkRootDir(const std::filesystem::path& dir, const std::string& name) const;
        // Moves the editor's maps, rewriting their references
        bool changeTerrainMapsDir(const std::filesystem::path& newDir, std::string* error = nullptr);
        std::string checkTerrainMapsDir(const std::filesystem::path& dir, const std::filesystem::path& assetsDir) const;

        void setPackNativeResources(bool enabled);
        bool shouldPackNativeResources() const;
        void setCompressImages(bool enabled);
        bool shouldCompressImages() const;
        void setImageQuality(int quality);
        int getImageQuality() const;

        void setVersionControlMetadata(bool enabled);

        bool hasVersionControlMetadata() const;

        ShaderOverrides& getShaderOverrides();
        const ShaderOverrides& getShaderOverrides() const;
        SourceCodeExportSettings& getSourceCodeExportSettings();
        const SourceCodeExportSettings& getSourceCodeExportSettings() const;
        DesktopExportSettings& getDesktopExportSettings();
        const DesktopExportSettings& getDesktopExportSettings() const;
        ApplicationSettings& getApplicationSettings();
        const ApplicationSettings& getApplicationSettings() const;

        // The platform override when set, otherwise the shared block.
        std::string getApplicationName(const std::string& platformOverride = {}) const;
        std::string getApplicationIdentifier(const std::string& platformOverride = {}) const;
        std::string getApplicationVersion(const std::string& platformOverride = {}) const;
        std::string getApplicationBuild(const std::string& platformOverride = {}) const;
        unsigned int getApplicationVersionCode(unsigned int platformOverride = 0) const;
        std::string getApplicationFileVersion(const std::string& platformOverride = {}) const;

        // Version shapes each platform requires, also used by the settings UI.
        static std::string toFourPartVersion(const std::string& version);
        static std::string toAppleVersion(const std::string& version);

        WebProjectSettings& getWebProjectSettings();
        const WebProjectSettings& getWebProjectSettings() const;
        LinuxProjectSettings& getLinuxProjectSettings();
        const LinuxProjectSettings& getLinuxProjectSettings() const;
        WindowsProjectSettings& getWindowsProjectSettings();
        const WindowsProjectSettings& getWindowsProjectSettings() const;
        MacOSProjectSettings& getMacOSProjectSettings();
        const MacOSProjectSettings& getMacOSProjectSettings() const;
        IOSProjectSettings& getIOSProjectSettings();
        const IOSProjectSettings& getIOSProjectSettings() const;
        AndroidProjectSettings& getAndroidProjectSettings();
        const AndroidProjectSettings& getAndroidProjectSettings() const;

        uint32_t getStartSceneId() const;
        void setStartSceneId(uint32_t sceneId);

        LoadingSettings& getLoadingSettings();
        const LoadingSettings& getLoadingSettings() const;

        TerrainEditorSettings& getTerrainEditorSettings();
        const TerrainEditorSettings& getTerrainEditorSettings() const;

        // Play acts as a touch device: the mouse is one finger and isTouchDevice() is true
        bool isSimulateTouch() const;
        void setSimulateTouch(bool simulateTouch);

        // Width and height proportion of the play view, zero to fill the panel
        Vector2 getPlayAspect() const;
        void setPlayAspect(const Vector2& playAspect);

        CommandHistory* getProjectCommandHistory();

        bool createTempProject(std::string projectName, bool deleteIfExists = false);
        bool saveProjectToPath(const std::filesystem::path& path);
        void clearTrash();

        // Keeps .gitignore and .gitattributes written, skipping either if it exists
        // and was not generated here
        bool writeVersionControlMetadata();
        void deleteSceneProject(SceneProject* sceneProject);
        void storeEditorCameraState(SceneProject* sceneProject);
        void loadSceneProjectData(SceneProject* sceneProject, const YAML::Node& sceneNode);
        bool saveProject(bool userCalled = false, std::function<void()> callback = nullptr);
        bool saveProjectFile();
        // Per-user editor state (.doriax/user/workspace.yaml), never project.yaml
        bool saveWorkspaceFile();

        bool loadProject(const std::filesystem::path path, bool updateLastOpened = true);
        bool isOpenInAnotherEditor(const std::filesystem::path& path) const;

        void refreshLinkedMaterials(bool force = false);
        // Reloads scenes changed on disk, asking first over unsaved edits
        bool refreshChangedSceneFiles();
        // Reloads the models whose file changed on disk, an FBX after it is imported again
        void refreshModelFiles();
        // Imports an FBX into its .glb when that is missing or stale, or always when forced. Any thread.
        bool importFbxModel(const std::filesystem::path& fbxPath, bool force = false);
        // An FBX model is imported when needed; false when it has nothing to load
        bool prepareModelFile(const std::string& modelPath);
        // The .glb an FBX is imported into
        std::filesystem::path getImportedModelPath(const std::filesystem::path& fbxPath) const;
        // Stops the reimports while an export reads the scenes
        void setFbxImportsPaused(bool paused);
        bool areFbxImportsPaused() const;
        // For exports: applies the reloads of files changed before, fails while one of their models loads
        bool flushModelReloads(std::string& error);
        // For exports, with all scenes loaded: makes the imports of their FBX models current or fails
        // sceneModels gets each FBX of the scenes and bundles, by
        // its shipped path, with the source id it was saved from
        bool prepareFbxModelsForExport(std::string& error, std::map<std::string, std::string>& sceneModels);
        // the image a sheet is packed into
        std::filesystem::path getPackedSheetPath(const std::string& sheetPath) const;
        // packed on first use, null when it cannot be
        const PackedSheet* getPackedSheet(const std::string& sheetPath);
        // the Texture Strategy would scale other sizes, blurring frames
        bool packsPowerOfTwo() const;
        // changes with every import of the sheet
        uint64_t getSheetGeneration(const std::string& sheetPath) const;
        // a sheet gives the image it is packed into
        std::string getTextureAssetPath(const std::string& assetPath);
        // when its image is missing or stale, or always when forced
        bool importSpriteSheet(const std::string& sheetPath, bool force = false);
        // in loaded scenes and bundles, or only the closed ones
        void renameSheetFrames(const std::string& sheetPath, const std::map<std::string, std::string>& renamed, bool closedOnly = false);
        // a frame named by its image takes the new name of the file
        void renameSheetImage(const std::string& oldImage, const std::string& newImage);
        // repacks changed sheets and updates their sprites
        void refreshSpriteSheets();
        // a scan runs, whose results the next frames apply
        bool hasPendingImports() const;
        // with all scenes loaded; leftOut gets the images kept out of
        // the assets directory the export ships
        bool prepareSpriteSheetsForExport(std::string& error, std::set<std::string>& leftOut, const std::filesystem::path& assetsSource);
        // images of the loaded scenes that are no color, as a normal map, relative to the assets
        std::set<std::string> findDataImages() const;
        void updateGeneratedSources();
        // the bundle files kept while a scene loads or plays
        void dropBundleSources();
        void markGeneratedSourcesDirty();
        // also before the first save, for an IDE opening the project
        void copyEngineApiToProject();
        // Imports every FBX in the assets, since scripts can load any of them by path
        bool importFbxModels();
        // allScenes: also the sources that a scene file may have outdated;
        // unmade takes what findUnmadeScript says of a closed scene
        bool writeGeneratedSources(bool allScenes = false, std::string* unmade = nullptr);
        // The standalone build reads shaders from the editor cache (DORIAX_SHADER_PATH)
        // and cannot compile, so a variant the editor never draws with is missing there.
        void buildStandaloneShaderCache();
        // a debugger may attach unless Debug Info is None
        void updateDebuggerAccess();

        //=== Linked Material part ===

        void linkMaterialFile(uint32_t sceneId, Entity entity, unsigned int submeshIndex, const std::string& filePath);
        bool isMaterialFileLinked(uint32_t sceneId, Entity entity, unsigned int submeshIndex) const;
        std::string getMaterialFilePath(uint32_t sceneId, Entity entity, unsigned int submeshIndex) const;
        void unlinkMaterialFile(uint32_t sceneId, Entity entity, unsigned int submeshIndex);
        void unlinkAllMaterialFiles(uint32_t sceneId, Entity entity);
        void unlinkAllMaterialFiles(uint32_t sceneId);

        //=== end Linked Material part ===

        //=== File path remapping ===

        void remapMaterialFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        void remapSceneFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        void remapEntityBundleFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        void remapScriptFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        void remapAssetFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        void remapShaderFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        bool remapSettingsFiles(const std::filesystem::path& from, const std::filesystem::path& to);
        // moves the open tabs of a file or folder
        void remapWindowFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        // See ClosedSceneRename
        void loadClosedScenes(std::vector<std::filesystem::path> files);
        void saveClosedScenes();
        // Whether closed scenes and bundles take the moves as text
        bool canRewriteClosedFiles(const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& moves) const;
        // canLoad false, after Play: an odd file keeps its path
        void rewriteClosedFiles(const std::filesystem::path& from, const std::filesystem::path& to, bool canLoad);
        // What is loaded follows a moved file or folder
        void remapFilePaths(const std::filesystem::path& from, const std::filesystem::path& to, bool isDir);
        // Closed scenes follow the moves of a Play once it stops
        void addPendingRename(const std::filesystem::path& from, const std::filesystem::path& to);
        void addPendingFrameRename(const std::string& sheetPath, const std::map<std::string, std::string>& renamed);
        void applyPendingRenames();
        // a closed scene loaded from file, with its bundles
        void loadTemporaryScene(size_t index, const std::filesystem::path& file);
        // Sheets with a frame of this image
        std::vector<std::filesystem::path> findSheetsWithImage(const std::filesystem::path& image) const;
        void cleanupMaterialFilePath(const std::filesystem::path& deletedPath);
        void cleanupSceneFilePath(const std::filesystem::path& deletedPath);
        void cleanupEntityBundleFilePath(const std::filesystem::path& deletedPath);
        void cleanupScriptFilePath(const std::filesystem::path& deletedPath);
        struct ClearedTextures {
            size_t visited = 0;
            std::vector<std::pair<size_t, Texture>> textures;
        };
        void cleanupAssetFilePath(const std::filesystem::path& deletedPath, ClearedTextures* cleared = nullptr);
        void restoreClearedTextures(const ClearedTextures& cleared);
        void cleanupShaderFilePath(const std::filesystem::path& deletedPath);
        bool isPluginImportSource(const std::filesystem::path& path) const;
        void reloadTextureFile(const std::string& path);
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> getPluginImportRenames(
            const std::filesystem::path& oldRelative, const std::filesystem::path& newRelative) const;

        //=== end File path remapping ===

        void checkUnsavedAndExecute(uint32_t sceneId, std::function<void()> action);

        // Changed outside the editor and not read since, so a save would lose that
        bool isSceneFileChanged(const SceneProject& sceneProject) const;
        // Takes the file as it is now for the one the scene came from
        void noteSceneFile(SceneProject* sceneProject);
        void reloadSceneFromFile(uint32_t sceneId);
        void saveScene(uint32_t sceneId, std::function<void(bool)> callback = nullptr);
        bool saveSceneToPath(uint32_t sceneId, const std::filesystem::path& path, bool stopTransientPreviews = true);
        void saveSceneToPathAsync(uint32_t sceneId, const std::filesystem::path& path, std::function<void(bool)> callback = nullptr);
        bool saveScenesForExport(const std::function<bool(size_t)>& beforeSave, std::string& error);
        void saveAllScenes(std::function<void(bool)> callback = nullptr);
        // Untouched scenes with no file, which saveAllScenes() skips
        void saveScenesWithoutFile(std::function<void(bool)> callback = nullptr);
        void saveLastSelectedScene(std::function<void(bool)> callback = nullptr);

        uint32_t createNewScene(std::string sceneName, SceneType type);
        // applied before the next frame draws
        void setSceneType(uint32_t sceneId, SceneType type, YAML::Node editorCamera = YAML::Node());
        // False when the scene could not be read, which does not mean it is gone:
        // the file may be unreadable only in this checkout
        bool loadScene(fs::path filepath, bool opened, bool isNewScene = true, bool loadSceneData = true);
        void openScene(fs::path filepath, bool closePrevious = true);
        // Interactive opens prepare the file off the UI thread. Automation needs the scene immediately.
        void requestOpenScene(fs::path filepath, bool closePrevious = true);
        bool isOpeningScene() const { return pendingSceneOpen.valid(); }
        void updateSceneOpen();
        void cancelSceneOpen() { pendingSceneOpen = {}; }
        void closeScene(uint32_t sceneId, bool systemClose = false);
        void removeScene(uint32_t sceneId);

        std::vector<std::filesystem::path> findSceneFiles() const;
        uint32_t findSceneByPath(const std::filesystem::path& filepath) const;
        // Another scene saved at filepath, or nullptr
        const SceneProject* findOtherSceneUsingFile(const std::filesystem::path& filepath, uint32_t sceneId) const;

        bool loadChildSceneInline(uint32_t childSceneId);
        void unloadChildSceneInline(uint32_t childSceneId);
        void discardInlineEdits(uint32_t sceneId);
        void forgetSceneEdits(SceneProject* sceneProject);

        bool addChildScene(uint32_t sceneId, uint32_t childSceneId, bool startActive = true);
        void removeChildScene(uint32_t sceneId, uint32_t childSceneId);
        // Dirties parents of a child scene and forces the Engine layers to rebuild.
        void markParentScenesNeedUpdate(uint32_t childSceneId);
        bool hasChildScene(uint32_t sceneId, uint32_t childSceneId) const;
        // True when sceneId is childSceneId or one of its descendants
        bool wouldCreateChildSceneCycle(uint32_t sceneId, uint32_t childSceneId);
        bool isChildSceneStartActive(uint32_t sceneId, uint32_t childSceneId) const;
        void setChildSceneStartActive(uint32_t sceneId, uint32_t childSceneId, bool startActive);
        std::vector<uint32_t> getChildScenes(uint32_t sceneId) const;
        // The scene and every scene below it
        void collectInvolvedScenes(uint32_t sceneId, std::vector<uint32_t>& involvedSceneIds);
        // A loaded inline child is drawn in the scene's view only while both are stopped
        bool isInlineChildDrawn(const SceneProject* sceneProject, const SceneProject* childScene) const;
        // One of the scene's type is drawn from its editor camera
        bool sharesSceneView(const SceneProject* sceneProject, const SceneProject* childScene) const;
        // The camera a drawn inline child of another type uses, the one Play would give it
        Entity getInlineGameCamera(const SceneProject* childScene) const;
        // An inline child without a tab draws from that camera, or the engine falls back to a UI camera
        void setInlineSceneCamera(SceneProject* childScene);
        // That child draws from a copy of the editor camera, another one from its game camera
        void syncInlineViewCamera(SceneProject* sceneProject, SceneProject* childScene);
        void releaseInlineViewCamera(SceneProject* childScene);
        // Entities of the scene and of its inline children of the same type, which share its view
        std::vector<std::pair<Scene*, Entity>> getViewEntities(uint32_t sceneId, bool onlySelected);
        // The scene, its ancestors and their descendants
        std::vector<uint32_t> getRelatedScenes(uint32_t sceneId);

        // precise: by the triangles of a mesh, not by its box
        Entity findObjectByRay(uint32_t sceneId, float x, float y, uint32_t* outSceneId = nullptr, bool selectableOnly = false, bool precise = false, int* outInstance = nullptr);
        // where a ray from inside the box meets the mesh or leaves
        float getInnerHitDistance(Scene* scene, Entity entity, const Ray& ray, const AABB& aabb) const;
        void clearRayMeshes();
        // A viewport click only lands on entities with a Transform and bounds of their own
        bool isEntityPickable(uint32_t sceneId, Entity entity) const;
        static bool isEntitySelectable(const SceneProject* sceneProject, Entity entity);

        bool selectObjectByRay(uint32_t sceneId, float x, float y, bool shiftPressed);
        bool selectObjectsByRect(uint32_t sceneId, Vector2 start, Vector2 end);

        std::vector<SceneProject>& getScenes();
        const std::vector<SceneProject>& getScenes() const;
        uint64_t getScenesRevision() const;

        // Flushes the compiled shader file caches and flags what uses one for reload,
        // so editing a shader file updates the viewport.
        void invalidateCustomShaders();
        // the same for one shader file or graph and its callers
        void invalidateCustomShader(const std::string& shader);
        // image files edited outside the editor, true when one was
        bool reloadChangedTextures();

        SceneProject* getScene(uint32_t sceneId);
        const SceneProject* getScene(uint32_t sceneId) const;
        SceneProject* getSelectedScene();
        const SceneProject* getSelectedScene() const;

        std::vector<TabEntry>& getTabs();
        const std::vector<TabEntry>& getTabs() const;
        void addTab(TabType type, const std::string& filepath);
        void removeTab(TabType type, const std::string& filepath);
        bool hasTab(TabType type, const std::string& filepath) const;

        // Ids reach other developers through .scene files, startSceneId and
        // childScenes, so they are drawn at random rather than from a counter two
        // branches would advance to the same value
        uint32_t allocateSceneId() const;
        void claimSceneId(SceneProject* sceneProject, uint32_t previousId);

        void setSelectedSceneId(uint32_t selectedScene);
        uint32_t getSelectedSceneId() const;

        void setSelectedSceneForProperties(uint32_t selectedScene);
        uint32_t getSelectedSceneForProperties() const;

        bool isTempProject() const;
        bool isModelLoaded() const;
        bool isTempUnsavedProject() const;
        std::filesystem::path getProjectPath() const;
        std::filesystem::path getProjectInternalPath() const;
        // what a plugin makes of its script types: Lua at its path in the
        // Lua folder, C++ at its path in the project
        std::filesystem::path getScriptOutputPath(const std::string& plugin) const;
        // of the plugins that run
        std::vector<std::filesystem::path> getScriptOutputPaths(bool cpp) const;
        // a chunk's file, in the Lua folder or the plugins' scripts
        std::filesystem::path resolveLuaChunk(const std::string& chunk) const;
        void removeScriptOutput(const std::filesystem::path& path) const;
        // why a script has no Lua or C++, as when its plugin is off
        std::string checkScriptOutput(const ScriptEntry& script) const;
        // the first such problem, in open scenes, bundles and `also`
        std::string findUnmadeScript(EntityRegistry* also = nullptr) const;
        // Where imported models are kept, out of the assets and version control
        std::filesystem::path getImportPath() const;

        // Where Play mode sends the engine's data:// writes, created on demand, so a
        // playtest does not dirty the working tree
        std::filesystem::path getUserDataPath() const;

        // A scene listed in project.yaml that this checkout could not load. Kept so
        // saving does not remove a scene just because its file is absent here.
        void addUnresolvedScene(size_t listPosition, const std::filesystem::path& filepath);
        bool clearUnresolvedScene(const std::filesystem::path& filepath);
        const std::vector<std::pair<size_t, std::filesystem::path>>& getUnresolvedScenes() const;

        void setUnresolvedSceneStates(std::map<std::string, YAML::Node> states);
        const std::map<std::string, YAML::Node>& getUnresolvedSceneStates() const;

        fs::path getTerrainMapsPath() const;
        fs::path getThumbsDir() const;
        fs::path getThumbnailPath(const fs::path& originalPath) const;

        std::vector<Entity> getEntities(uint32_t sceneId) const;
        // What the running scene made for itself: listed while playing, destroyed by Stop,
        // and never part of the authored entities a file keeps
        std::vector<Entity> getPlayCreatedEntities(const SceneProject* sceneProject) const;

        void replaceSelectedEntities(uint32_t sceneId, std::vector<Entity> selectedEntities);
        // A running scene and its Stop destroy entities the Structure lets the user select
        void deselectDestroyedEntities(SceneProject* sceneProject);
        void setSelectedEntity(uint32_t sceneId, Entity selectedEntity);
        void addSelectedEntity(uint32_t sceneId, Entity selectedEntity);
        bool isSelectedEntity(uint32_t sceneId, Entity selectedEntity);
        void clearSelectedEntities(uint32_t sceneId);
        void clearAllSelections(uint32_t sceneId);
        std::vector<Entity> getSelectedEntities(uint32_t sceneId) const;
        bool hasSelectedEntities(uint32_t sceneId) const;

        bool hasSelectedSceneUnsavedChanges() const;
        bool hasSelectedSceneUnsavedEntityBundles() const;
        bool hasLocalUnsavedChanges(uint32_t sceneId) const;
        bool hasSceneUnsavedChanges(uint32_t sceneId) const;
        bool hasUnsavedEntityBundles(uint32_t sceneId) const;
        bool hasScenesUnsavedChanges() const;
        bool hasUnsavedEntityBundles() const;

        void updateAllScriptsProperties(uint32_t sceneId);
        // Returns true when a script property definition changed.
        bool updateScriptProperties(SceneProject* sceneProject, Entity entity, std::vector<ScriptEntry>& scripts, const std::string& inMemoryContent = "", const std::string& inMemoryPath = "");
        // the scripts of bundle templates, as scenes have theirs
        void updateBundleScriptsProperties();
        // a script button, on the playing instance
        void callScriptMethod(uint32_t sceneId, Entity entity, size_t scriptIndex, const std::string& name);

        static std::vector<Entity> getTopLevelEntities(const EntityRegistry* registry, const std::vector<Entity>& orderedEntities);
        // Remaps every entity reference across a set of entities. References to a mapped
        // member are translated. By default references outside the map are cleared so raw
        // IDs cannot leak across a bundle boundary; recovery paths pass clearUnmapped=false
        // to preserve external references while repairing replacement IDs.
        static void remapEntityProperties(EntityRegistry* registry, const std::vector<Entity>& entities, const std::unordered_map<Entity, Entity>& entityMap, bool clearUnmapped = true);
        // Same rule as remapEntityProperties, scoped to one component. When `properties`
        // is non-empty only those are remapped; a request for an aggregate property (e.g.
        // "scripts") also covers the indexed references expanded from it.
        static void remapEntityPropertiesInComponent(EntityRegistry* registry, Entity entity, ComponentType componentType, const std::vector<std::string>& properties, const std::unordered_map<Entity, Entity>& entityMap);
        // Promotes to a per-instance override every member component holding an entity
        // reference that points outside the bundle (cross-scene, or a non-member local
        // entity). Such references cannot be shared, so overriding keeps and persists them.
        static void overrideExternalRefComponents(EntityRegistry* scene, EntityBundle::Instance& instance);

        //=== EntityBundle part ===

        bool createEntityBundle(uint32_t sceneId, fs::path filepath, YAML::Node entityNode);
        bool removeEntityBundle(const std::filesystem::path& filepath);

        const std::vector<std::filesystem::path>& getStandaloneBundles() const;
        void setStandaloneBundles(std::vector<std::filesystem::path> bundlePaths);
        bool isStandaloneBundle(const std::filesystem::path& filepath) const;
        // the bundle of a file, with no instance yet
        bool loadBundleFile(const std::filesystem::path& filepath);
        std::vector<std::filesystem::path> findBundleFiles() const;
        // files the scenes and bundles name that aren't there, and what names them
        std::vector<std::string> findMissingFiles() const;
        // of a project just opened, once its plugins imported
        bool waitsForMissingFiles() const;
        void reportMissingFiles();
        // the first ones, for a dialog
        static std::string shortenMissingFiles(const std::vector<std::string>& files);

        void saveEntityBundleToDisk(const std::filesystem::path& filepath);

        EntityBundle* getEntityBundle(const std::filesystem::path& filepath);
        const EntityBundle* getEntityBundle(const std::filesystem::path& filepath) const;
        std::map<std::filesystem::path, const EntityBundle*> getEntityBundles(uint32_t sceneId) const;
        // largest capacities the exported bundles use, also the ones only scripts spawn
        SceneMaxValues getBundleMaxValues() const;
        // The size an export gives each array
        SceneMaxValues getExportCapacities() const;
        // Play has no fixed arrays: tells what was made in it that an export would cut
        void warnPlayCapacities();
        std::filesystem::path findEntityBundlePathFor(uint32_t sceneId, Entity entity) const;

        YAML::Node encodeEntityBundleNode(const std::filesystem::path& filepath) const;

        std::vector<Entity> importEntityBundle(SceneProject* sceneProject, std::vector<Entity>* entities, const std::filesystem::path& filepath, Entity rootEntity, bool needSaveScene = true, const YAML::Node& bundleOverrides = YAML::Node(), const YAML::Node& bundleLocalEntities = YAML::Node(), const YAML::Node& bundleMembers = YAML::Node(), std::unordered_map<Entity, Entity>* entityRemap = nullptr);
        bool unimportEntityBundle(uint32_t sceneId, const std::filesystem::path& filepath, Entity rootEntity, const std::vector<Entity>& memberEntities);
        bool unimportEntityBundle(SceneProject* sceneProject, const std::filesystem::path& filepath, Entity rootEntity, const std::vector<Entity>& memberEntities, bool keepRoot = false);

        // The first goes under the parent, the others are clips and tracks that act on it
        bool addEntityToBundle(uint32_t sceneId, const std::vector<Entity>& entities, Entity parent, bool createItself = true);
        bool addEntityToBundle(uint32_t sceneId, const NodeRecovery& recoveryData, Entity parent,
            bool createItself = true, std::unordered_map<Entity, Entity>* entityRemap = nullptr,
            std::vector<Entity>* restoredEntities = nullptr);
        NodeRecovery removeEntityFromBundle(uint32_t sceneId, Entity entity, bool destroyItself = true);

        bool bundlePropertyChanged(uint32_t sceneId, Entity entity, ComponentType componentType, std::vector<std::string> properties, bool changeItself = false);
        bool bundleNameChanged(uint32_t sceneId, Entity entity, std::string name, bool changeItself = false);
        // After a model took other nodes, those that are not members are made by each load
        void bundleModelNodesChanged(uint32_t sceneId, Entity entity);
        bool isEntityInBundle(uint32_t sceneId, Entity entity) const;

        bool addComponentToBundle(uint32_t sceneId, Entity entity, ComponentType componentType, bool addToItself = true);
        bool addComponentToBundle(uint32_t sceneId, Entity entity, ComponentType componentType, const ComponentRecovery& recovery, bool addToItself = true);
        ComponentRecovery removeComponentFromBundle(uint32_t sceneId, Entity entity, ComponentType componentType, bool encodeComponent = true, bool removeToItself = true);

        // The bundles and the ones nested in them at any depth, as far as they are loaded
        std::unordered_set<std::string> withNestedBundles(std::unordered_set<std::string> bundlePaths) const;
        // True when the entity or an ancestor is an instance of one of the bundles
        bool isInsideBundle(uint32_t sceneId, Entity entity, const std::unordered_set<std::string>& bundlePaths) const;
        // A target of NULL_ENTITY is the scene root
        bool canMoveBundleEntity(uint32_t sceneId, Entity source, Entity target, InsertionType type, std::string* reason = nullptr) const;
        SharedMoveRecovery moveEntityFromBundle(uint32_t sceneId, Entity entity, Entity target, InsertionType type, bool moveItself = true);
        bool undoMoveEntityInBundle(uint32_t sceneId, Entity entity, const SharedMoveRecovery& recovery, bool moveItself = true);

        void cleanupEntityBundlesForScene(uint32_t sceneId);

        //=== end EntityBundle part ===

        YAML::Node clearEntitiesNode(YAML::Node node);
        YAML::Node changeEntitiesNode(Entity& firstEntity, YAML::Node node);

        bool isAnyScenePlaying() const;
        // once it runs, with a snapshot for Stop to bring back
        bool isScenePlaying(uint32_t sceneId) const;
        bool isPlaySessionActive() const;
        // main scene running on its game camera (not paused, detached or loading)
        bool isGameInputActive() const;
        bool isAnySceneSaving() const;
        bool isAnySceneLoading() const;
        bool isSceneTypeChanging() const;
        bool isAnyModelLoading() const;
        void addModelLoads(int count);

        void start(uint32_t sceneId);
        void pause(uint32_t sceneId);
        void resume(uint32_t sceneId);
        void stop(uint32_t sceneId);
        void stopActivePlay();
        void toggleCameraDetached(uint32_t sceneId);
        void waitForPlaySessionToFinish();

        // Runs the selected scene in a window of its own, with the debugger.
        // pause(), resume() and stop() act on it while it runs.
        // the selected scene when sceneId is 0
        void startDebug(uint32_t sceneId = 0);
        void stopDebug();
        bool isDebugging() const;
        ScriptDebugger& getDebugger();
        SourceMaps& getSourceMaps();
        // Play or Debug waits for programs of plugins, checked each frame
        bool isWaitingForPlugins() const;
        void updatePluginWait();
        bool stopFromPlugin(const std::string& reason);
        // What the Play controls show: the state of the scene, or of the debug run
        ScenePlayState getControlState(const SceneProject* sceneProject) const;

        // A runtime scene loaded in place of the played one comes back as mainScene
        std::vector<Scene*> getRunningRuntimeLayers(uint32_t sceneId, Scene*& mainScene);
        void storeRuntimeScenes(uint32_t sceneId);
        // scene may be a deleted one, it is only compared
        const SceneProject* getRuntimeScene(const Scene* scene) const;

        void debugSceneHierarchy();
    };

    // Closed scenes and bundles follow a move: as text, or
    // loaded and saved after it; during Play, after Stop
    class ClosedSceneRename {
    private:
        enum class Mode { NONE, TEXT, LOAD, LATER };
        Project* project;
        Mode mode = Mode::NONE;
        // the moves of a Play that closed scenes take after Stop
        std::vector<std::filesystem::path> later;

    public:
        // from and to of each move, before it is made
        ClosedSceneRename(Project* project, const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& moves);
        // after a move, before what is loaded follows it
        void moved(const std::filesystem::path& from, const std::filesystem::path& to);
        ~ClosedSceneRename();

        ClosedSceneRename(const ClosedSceneRename&) = delete;
        ClosedSceneRename& operator=(const ClosedSceneRename&) = delete;
    };

}

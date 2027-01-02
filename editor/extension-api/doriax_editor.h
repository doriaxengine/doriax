/* (c) Eduardo Doria and contributors
 * SPDX-License-Identifier: MIT
 *
 * The Doriax editor's interface for the C or C++ editor part of a plugin.
 * Experimental: it can change between editor versions. C++ plugins use
 * DoriaxEditor.h, which wraps it.
 *
 * Every function runs on the editor's main thread and takes api->host first.
 * Texts are UTF-8. A text the editor returns lives until the next call. */

#ifndef DORIAX_EDITOR_H
#define DORIAX_EDITOR_H

#include <stdint.h>

#define DORIAX_EDITOR_API_VERSION 1

#if defined(_WIN32)
#define DORIAX_EDITOR_EXPORT __declspec(dllexport)
#else
#define DORIAX_EDITOR_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DoriaxEditorVec3 {
    float x, y, z;
} DoriaxEditorVec3;

typedef struct DoriaxEditorColor {
    float r, g, b, a;
} DoriaxEditorColor;

/* The scene view a gizmo draws in */
typedef struct DoriaxEditorGizmoView {
    uint32_t sceneId;
    const char* path; /* of the scene's file; empty if never saved */
    const char* type; /* "3d", "2d" or "ui" */
    const uint32_t* selected; /* entities */
    int selectedCount;
} DoriaxEditorGizmoView;

/* What a context menu item or an inspector acts on */
typedef struct DoriaxEditorContext {
    uint32_t sceneId;
    const uint32_t* entities;
    int entityCount;
    const char* const* files; /* relative to the project folder, with "/" */
    int fileCount;
} DoriaxEditorContext;

typedef void (*DoriaxEditorCallback)(void* user);
typedef void (*DoriaxEditorContextCallback)(void* user, const DoriaxEditorContext* context);
/* Returns NULL. For beforeExport and beforePlay, a text returned stops it with that text */
typedef const char* (*DoriaxEditorEventCallback)(void* user, const char* const* args, int count);
typedef void (*DoriaxEditorGizmoCallback)(void* user, const DoriaxEditorGizmoView* view);
typedef void (*DoriaxEditorRunCallback)(void* user, const char* output, int code);
typedef void (*DoriaxEditorLineCallback)(void* user, const char* line);

/* Where a file was dropped into a scene view */
typedef struct DoriaxEditorDrop {
    uint32_t sceneId;
    const char* sceneType; /* "3d", "2d" or "ui" */
    DoriaxEditorVec3 position;
    uint32_t entity; /* under the mouse, 0 for none */
    const char* asset; /* the file as scenes name it, in the assets */
} DoriaxEditorDrop;

/* path is relative to the project folder, output the same file in the
 * import mirror, to add extensions to, and asset the file as scenes name
 * it. Returns NULL, or why the import failed */
typedef const char* (*DoriaxEditorImportCallback)(void* user, const char* path, const char* output, const char* asset);
typedef void (*DoriaxEditorDropCallback)(void* user, const char* path, const DoriaxEditorDrop* drop);

/* A kind of file the editor does not know. Every field but name and
 * extensions can be NULL; the functions get the same user */
typedef struct DoriaxEditorAssetType {
    const char* name;
    const char* const* extensions; /* as ".txt" */
    int extensionCount;
    const char* icon; /* an image, relative to the plugin folder */
    const char* version; /* imports are made again when it changes */
    DoriaxEditorLineCallback open; /* a double click: (user, path) */
    DoriaxEditorImportCallback importFile;
    DoriaxEditorDropCallback drop;
    void* user;
    int shipSource; /* exports take the file too, not only what its import made */
} DoriaxEditorAssetType;

/* How the code editor colors files it does not know. Every field but
 * name and extensions can be NULL or 0 */
typedef struct DoriaxEditorLanguage {
    const char* name;
    const char* const* extensions; /* as ".ts" */
    int extensionCount;
    const char* const* keywords;
    int keywordCount;
    const char* const* types;
    int typeCount;
    const char* lineComment; /* as "//" */
    const char* blockCommentStart; /* with its end, or neither */
    const char* blockCommentEnd;
    const char* quotes; /* marks of one-line strings; NULL for both quotes */
    const char* const* longStrings; /* marks of strings across lines, as "`" */
    int longStringCount;
} DoriaxEditorLanguage;

/* Files attached to entities as scripts, whose Lua or C++ the plugin writes
 * to scriptOutputPath(). templateText, of a new one, can be NULL; $NAME in
 * it is the script's name */
typedef struct DoriaxEditorScriptType {
    const char* name;
    const char* const* extensions; /* as ".ts" */
    int extensionCount;
    const char* templateText;
    const char* target; /* "lua", as when NULL, or "cpp" */
} DoriaxEditorScriptType;

enum {
    DORIAX_EDITOR_LOG_INFO = 0,
    DORIAX_EDITOR_LOG_WARNING = 1,
    DORIAX_EDITOR_LOG_ERROR = 2
};

/* What call() returns */
enum {
    DORIAX_EDITOR_CALL_OK = 0,         /* result holds the action's data */
    DORIAX_EDITOR_CALL_FAILED = 1,     /* message tells why */
    DORIAX_EDITOR_CALL_BUSY = 2,       /* saving, building or starting Play: call again later */
    DORIAX_EDITOR_CALL_NO_PROJECT = 3,
    DORIAX_EDITOR_CALL_BAD_ARGUMENTS = 4 /* not the JSON of an object */
};

/* Where a gizmo point moves as it is dragged */
enum {
    DORIAX_EDITOR_PLANE_VIEW = 0,
    DORIAX_EDITOR_PLANE_XY = 1,
    DORIAX_EDITOR_PLANE_XZ = 2,
    DORIAX_EDITOR_PLANE_YZ = 3
};

/* Bits of what gizmoPoint() returns */
enum {
    DORIAX_EDITOR_POINT_CHANGED = 1,  /* moved in this frame */
    DORIAX_EDITOR_POINT_RELEASED = 2  /* its drag ended in this frame */
};

typedef struct DoriaxEditorApi {
    uint32_t size;    /* of this struct in the editor: later functions may be missing */
    uint32_t version; /* DORIAX_EDITOR_API_VERSION of the editor */
    void* host;

    void (*log)(void* host, int level, const char* text);
    /* A function of the plugin failed; a window stops drawing */
    void (*fail)(void* host, const char* error);
    const char* (*pluginName)(void* host);
    const char* (*pluginPath)(void* host);
    const char* (*projectPath)(void* host);

    /* These three return NULL, or why it can't be done */
    const char* (*addMenuItem)(void* host, const char* path, DoriaxEditorCallback run, void* user);
    const char* (*addWindow)(void* host, const char* title, DoriaxEditorCallback draw, void* user, int open);
    const char* (*on)(void* host, const char* event, DoriaxEditorEventCallback run, void* user);
    /* 0 with no window of this title */
    int (*setWindowOpen)(void* host, const char* title, int open);
    void (*addGizmo)(void* host, DoriaxEditorGizmoCallback draw, void* user);

    /* An editor action. arguments is the JSON of an object, or NULL;
     * result gets the JSON of its data, message what the editor says */
    int (*call)(void* host, const char* action, const char* arguments, const char** result, const char** message);
    /* The actions call() takes, as the JSON of a list */
    const char* (*tools)(void* host);

    /* Runs a program without stopping the editor. With program, that list
     * is the program and its arguments, and no shell reads them; else
     * command goes to the system's shell. folder is NULL for the project's.
     * Returns its id, or 0 when the folder does not exist. line can be NULL */
    int (*run)(void* host, const char* command, const char* const* program, int programCount, const char* folder,
               DoriaxEditorRunCallback done, DoriaxEditorLineCallback line, void* user);
    /* 0 when it had ended; its done is not called */
    int (*cancel)(void* host, int id);

    /* Widgets, only while a window draws. The ones with a value
     * return 1 when it changed in this frame */
    void (*uiText)(void* host, const char* text);
    void (*uiTextWrapped)(void* host, const char* text);
    void (*uiTextDisabled)(void* host, const char* text);
    void (*uiSeparator)(void* host);
    void (*uiSameLine)(void* host);
    void (*uiSpacing)(void* host);
    int (*uiButton)(void* host, const char* label);
    int (*uiCollapsingHeader)(void* host, const char* label, int open);
    int (*uiCheckbox)(void* host, const char* label, int* value);
    int (*uiInputText)(void* host, const char* label, char* text, int size);
    int (*uiInputFloat)(void* host, const char* label, float* value);
    int (*uiInputInt)(void* host, const char* label, int* value);
    int (*uiSliderFloat)(void* host, const char* label, float* value, float minValue, float maxValue);
    int (*uiCombo)(void* host, const char* label, int* index, const char* const* items, int count);

    /* Gizmos, only while a gizmo draws. A color of NULL is the default one */
    void (*gizmoLine)(void* host, DoriaxEditorVec3 from, DoriaxEditorVec3 to, const DoriaxEditorColor* color, float width);
    void (*gizmoText)(void* host, DoriaxEditorVec3 position, const char* text, const DoriaxEditorColor* color);
    int (*gizmoPoint)(void* host, const char* id, DoriaxEditorVec3* position, const DoriaxEditorColor* color, float size, int plane);

    /* An item of a context menu, "entity" or "file". Returns NULL, or why not */
    const char* (*addContextItem)(void* host, const char* menu, const char* path, DoriaxEditorContextCallback run, void* user);
    /* A section of the Properties window, drawn with the ui functions when
     * every selected entity has these components. Returns NULL, or why not */
    const char* (*addInspector)(void* host, const char* title, const char* const* components, int componentCount,
                                DoriaxEditorContextCallback draw, void* user);
    /* A button of the scene views' toolbar. tooltip can be NULL. Returns NULL, or why not */
    const char* (*addToolbarButton)(void* host, const char* label, const char* tooltip, DoriaxEditorContextCallback run, void* user);
    /* Returns NULL, or why not */
    const char* (*addAssetType)(void* host, const DoriaxEditorAssetType* type);
    /* The image the Resources window shows for a file of the plugin's asset
     * types, relative to the project folder or absolute; NULL removes it.
     * Returns NULL, or why not */
    const char* (*setThumbnail)(void* host, const char* path, const char* image);

    /* A value the plugin keeps, as JSON: in the project for everyone, or
     * with user != 0 only for this user. getSetting returns NULL when it has
     * none. setSetting removes it with a NULL value, and returns NULL or why not */
    const char* (*getSetting)(void* host, const char* name, int user);
    const char* (*setSetting)(void* host, const char* name, const char* value, int user);

    /* 1 in a command line export, which has no windows */
    int (*isHeadless)(void* host);

    /* A text field with a button that picks a file, or a folder with
     * folder != 0. Only while a window draws; 1 when it changed */
    int (*uiInputPath)(void* host, const char* label, char* path, int size, int folder);
    /* Returns NULL, or why not */
    const char* (*addLanguage)(void* host, const DoriaxEditorLanguage* language);
    /* What exports leave out: names, as "*.ts", or paths in the project,
     * as "tools/data". All or none: returns NULL, or why not */
    const char* (*excludeFromExport)(void* host, const char* const* patterns, int count);
    /* A Lua or C++ script the plugin makes from another file, as
     * "scripts/Box.lua" from "ts/Box.ts"; '*' stands for the same part of
     * both. A NULL source removes it. Returns NULL, or why not */
    const char* (*setScriptSource)(void* host, const char* script, const char* source);
    /* addMenuItem with a shortcut that runs it too, as "Ctrl+Shift+B" */
    const char* (*addMenuItemShortcut)(void* host, const char* path, const char* shortcut, DoriaxEditorCallback run, void* user);
    /* Stops the scene that plays, or keeps Play from starting while it
     * waits for the programs beforePlay started. 0 when none plays */
    int (*stopPlay)(void* host, const char* reason);
    /* Returns NULL, or why not */
    const char* (*addScriptType)(void* host, const DoriaxEditorScriptType* type);
    /* The plugin's folder for what it makes of its script types: Lua at the
     * script's path in the Lua folder, a .h and a .cpp at its path in the
     * project */
    const char* (*scriptOutputPath)(void* host);
    /* A line after the items the menu of path has so far, as "My Tools";
     * "" is the Plugins menu. Returns NULL, or why not */
    const char* (*addMenuSeparator)(void* host, const char* path);
    /* run() that waits for the program, and stops the editor meanwhile.
     * Returns what it wrote, or NULL when the folder does not exist */
    const char* (*runSync)(void* host, const char* command, const char* const* program, int programCount, const char* folder, int* code);
} DoriaxEditorApi;

/* What the plugin's library has. Start registers menus, windows, events and
 * gizmos, and returns 0; the editor forgets them all before it calls Stop */
DORIAX_EDITOR_EXPORT int doriaxEditorStart(const DoriaxEditorApi* api);
DORIAX_EDITOR_EXPORT void doriaxEditorStop(void);

#ifdef __cplusplus
}
#endif

#endif

# Doriax Debugger for VS Code

Debugs the scripts of a [Doriax](https://doriax.org) project from VS Code: Lua, and
languages made into Lua with source maps, such as TypeScript with TypeScriptToLua.
Breakpoints, stepping, the call stack and variables work in the original files.

The Doriax editor does the debugging, with the Debug Adapter Protocol. This extension
only tells VS Code where to find it:

- the open Doriax editor, when **External Debugger** is on in its **Editor Settings** and it
  has the project open;
- otherwise `doriax-editor debug`, which builds and runs the project without an editor.

## Install

Copy this folder to the extensions folder of VS Code, as
`~/.vscode/extensions/doriax.doriax-debug-0.1.0`, and restart VS Code. Or package it with
`npx @vscode/vsce package` and install the `.vsix` with **Extensions: Install from VSIX...**.

## Use

Open the project folder and press F5, or add a configuration to `.vscode/launch.json`:

```json
{
    "type": "doriax",
    "request": "launch",
    "name": "Debug Scene (Doriax)",
    "scene": "main.scene"
}
```

| Attribute | What it does |
| --- | --- |
| `scene` | The scene to run, by name or path. The scene selected in the editor when left out |
| `port` | The port of the editor's External Debugger, 3675 by default |
| `editorPath` | The `doriax-editor` program, for when no editor answers: `doriax-editor-cmd.exe` on Windows. `doriax-editor` on the PATH by default |
| `project` | The project folder for `doriax-editor debug`, the workspace folder by default |
| `trust` | Runs the project's plugins in `doriax-editor debug`, so their `beforePlay` builds run |
| `noDebug` | Plays the scene in the editor, with no debugger |

An `attach` configuration follows the next scene the editor runs with **Debug**.

The Doriax manual explains it all: [IDE Integration](https://docs.doriax.org/editor/ide-integration/#debugging-scripts-from-an-ide).

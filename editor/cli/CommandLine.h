// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

namespace doriax::editor {

    class CommandLine {
    public:
        // Runs the project export subcommand.
        //
        // `argc` and `argv` should already be shifted past the `export`
        // subcommand token (i.e. argv[0] is the subcommand itself).
        // `executableName` is used only for help and error output.
        static int runExportCommand(int argc, char** argv, const char* executableName);

        // Runs the standalone shader generation subcommand.
        static int runShadersCommand(int argc, char** argv, const char* executableName);

        static int runBenchmarkHelp(int argc, char** argv, const char* executableName);
        // false, with the reason printed, when play can't start with these arguments
        static bool checkPlayArgs(int argc, char** argv);
        // The Debug Adapter Protocol on the standard streams, for an IDE
        static int runDebugCommand(int argc, char** argv, const char* executableName);

        // Prints the shader graph node types as JSON, for docs and tests.
        static int runShaderNodesCommand(int argc, char** argv, const char* executableName);
        static int runLogicNodesCommand(int argc, char** argv, const char* executableName);
        static int runLogicCommand(int argc, char** argv, const char* executableName);

        // Writes the CMake and IDE files of a project, without a window
        static int runIdeCommand(int argc, char** argv, const char* executableName);

        // Prints the top level usage, or reports an unrecognized argument.
        static int runHelpCommand(int argc, char** argv, const char* executableName);
    };

}

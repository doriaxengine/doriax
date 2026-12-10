// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <string>
#include <filesystem>
#include <functional>
#include <atomic>
#include <mutex>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/types.h>  // pid_t
#endif

namespace doriax::editor {

    namespace fs = std::filesystem;

    // Runs shell commands with streamed output and cancellation support.
    // Shared by the play-mode Generator and the export pipeline.
    class CommandRunner {
    public:
        // Runs the command through the platform shell in workingDir, streaming
        // each output line to onLine (Out::build when omitted). Blocks until the
        // process exits. Returns true when the exit code is 0.
        bool run(const std::string& command, const fs::path& workingDir,
                 const std::function<void(const std::string&)>& onLine = {});

        // A program and its arguments, as they are: no shell reads them
        bool runProgram(const std::vector<std::string>& program, const fs::path& workingDir,
                        const std::function<void(const std::string&)>& onLine = {});

        // The next run() gets a pipe as its input, which write() feeds
        void setInputPipe(bool enabled);
        bool write(const std::string& text);
        // Written to the input pipe as soon as the next run() has its process
        void setFirstInput(const std::string& text);
        // The next run() passes the output on as it comes, not line by line
        void setRawOutput(bool enabled);
        // run() doesn't log how the process ended
        void setQuiet(bool enabled);
        // Of the last run(); -1 when it did not exit by itself
        int getExitCode() const;

        // Request cancellation and terminate the running process (if any).
        void cancel();
        bool isCancelRequested() const;
        void resetCancel();

        // Windows: command prefix that loads the MSVC toolchain environment
        // (vcvars) so non-Visual-Studio generators such as Ninja can find the
        // Windows SDK and CRT libraries. Returns "" when not needed / not found.
        static std::string msvcEnvPrefix(const std::string& generator);

        // Adds line to errors if it is an error of a build tool (up to 20, no repeats)
        static void collectBuildError(const std::string& line, std::vector<std::string>& errors);

#ifdef _WIN32
        static std::string runCaptureNoWindow(const std::string& command);
        static std::string findVswherePath();
        static std::string vsInstallationPath();
        static bool hasVSWithCppTools();
        static std::string findVcvarsall();
        static std::string findNinja();
#endif

    private:
        void terminateCurrentProcess();

        std::atomic<bool> cancelRequested{false};
        bool inputPipe = false;
        bool rawOutput = false;
        bool quiet = false;
        bool shell = true;
        std::atomic<int> exitCode{-1};
        std::string firstInput;

#ifdef _WIN32
        HANDLE currentProcessHandle = NULL;
        // Job object the child is assigned to, so termination kills the whole
        // process tree (cmake and the compilers it spawns), not just cmd.exe.
        HANDLE currentJobHandle = NULL;
        HANDLE currentInputHandle = NULL;
        std::mutex processHandleMutex;
#else
        pid_t currentProcessPid = 0;
        int currentInputFd = -1;
        std::mutex processPidMutex;
#endif
    };

}


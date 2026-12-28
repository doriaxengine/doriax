//
// Inspired by work of Jari Komppa in SoLoud audio engine
// https://sol.gfxile.net/soloud/file.html
// Modified by Eduardo Doria.
//

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "File.h"

#include "System.h"
#include "Log.h"

#include <climits>
#include <filesystem>
#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace doriax;

File::File(){
    fileHandle = NULL;
    modified = false;
    writing = false;
    seekable = false;
}

File::File(FILE *fp): File() {
    this->fileHandle = fp;
    seekable = fp && ftell(fp) >= 0;
}

File::File(const char *aFilename, bool write): File(){
    if (open(aFilename, write) != FileErrors::FILEDATA_OK)
        Log::error("Can't open file: %s", aFilename ? aFilename : "(nil)");
}

File::~File() {
    close();
}

int File::eof() {
    if (!fileHandle)
        return 1;
    setWriting(false);
    // peeking a pipe could block, it only knows after a failed read
    if (!seekable)
        return feof(fileHandle);
    // peeks a byte, a failed peek can't leave its flags on the stream
    int c = fgetc(fileHandle);
    if (c == EOF) {
        clearerr(fileHandle);
        return 1;
    }
    ungetc(c, fileHandle);
    return 0;
}

unsigned int File::read(unsigned char *aDst, unsigned int aBytes) {
    if (!fileHandle)
        return 0;
    setWriting(false);
    return (unsigned int)fread(aDst, 1, aBytes, fileHandle);
}

unsigned int File::write(unsigned char *aSrc, unsigned int aBytes){
    if (!fileHandle)
        return 0;
    setWriting(true);
    unsigned int r = (unsigned int)fwrite(aSrc, 1, aBytes, fileHandle);
    modified = true;
    System::instance().syncFileSystem();
    return r;
}

unsigned int File::length() {
    if (!fileHandle)
        return 0;
    #ifndef _WIN32
    // seeking a directory reports a made-up size, Windows can't open one
    struct stat info;
    if (fstat(fileno(fileHandle), &info) == 0 && S_ISDIR(info.st_mode))
        return 0;
    #endif
    long pos = ftell(fileHandle);
    if (pos < 0)
        return 0;
    fseek(fileHandle, 0, SEEK_END);
    long len = ftell(fileHandle);
    fseek(fileHandle, pos, SEEK_SET);
    if (len < 0 || (unsigned long)len > UINT_MAX)
        return 0;
    return (unsigned int)len;
}

void File::seek(int aOffset) {
    if (!fileHandle)
        return;
    // a negative offset counts back from the end and stops at the start
    if (aOffset >= 0 || fseek(fileHandle, aOffset, SEEK_END) != 0)
        fseek(fileHandle, aOffset >= 0 ? aOffset : 0, SEEK_SET);
}

unsigned int File::pos() {
    if (!fileHandle)
        return 0;
    long pos = ftell(fileHandle);
    return pos < 0 ? 0 : (unsigned int)pos;
}

FILE *File::getFilePtr() {
    return fileHandle;
}

unsigned int File::open(const char *aFilename, bool write){
    if (!aFilename)
        return FileErrors::INVALID_PARAMETER;
    close();
    std::string systemPath = FileData::getSystemPath(aFilename);
    if (!write){
        fileHandle = System::instance().platformFopen(systemPath.c_str(), "rb");
        // or a file the editor made, in the import directory
        if (!fileHandle){
            const std::string importedPath = FileData::getImportedPath(systemPath);
            if (!importedPath.empty())
                fileHandle = System::instance().platformFopen(importedPath.c_str(), "rb");
        }
#if !defined(DORIAX_EDITOR) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
        // or one a desktop build before v0.9 kept in the working directory
        if (!fileHandle && beginWith(aFilename, "data://"))
            fileHandle = System::instance().platformFopen(simplifyPath(aFilename + 7).c_str(), "rb");
#endif
    }else{
        // the folders of a save, as in data://saves/slot1.dat
        if (beginWith(aFilename, "data://")){
            std::error_code error;
            std::filesystem::create_directories(std::filesystem::path(systemPath).parent_path(), error);
        }
        fileHandle = System::instance().platformFopen(systemPath.c_str(), "w+b");
    }
    if (!fileHandle)
        return FileErrors::FILE_NOT_FOUND;
    seekable = ftell(fileHandle) >= 0;
    // "w+b" already truncated it
    modified = write;
    return FileErrors::FILEDATA_OK;
}

void File::flush(){
    if (fileHandle) {
        fflush(fileHandle);
        syncWritten();
    }
}

void File::close(){
    if (fileHandle) {
        fclose(fileHandle);
        fileHandle = NULL;
        writing = false;
        syncWritten();
    }
}

void File::setWriting(bool value){
    // C needs a seek between reading and writing
    if (writing != value) {
        fseek(fileHandle, 0, SEEK_CUR);
        writing = value;
    }
}

void File::syncWritten(){
    // a write can leave bytes buffered until flush or close
    if (modified) {
        modified = false;
        System::instance().syncFileSystem();
    }
}

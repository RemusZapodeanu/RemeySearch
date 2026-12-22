#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

enum class Kind : uint8_t { App, Folder, Image, File, Setting, Calc };

struct Result {
    Kind kind = Kind::File;
    std::wstring name;    // first line
    std::wstring detail;  // second line
    std::wstring target;  // what gets opened: a path, shell:AppsFolder\..., ms-settings:..., or a number
    int score = 0;
};

// ---- search.cpp

std::wstring DataFolder();                          // %LOCALAPPDATA%\RemeySearch\ (created on demand)
void StartIndex(HWND notify, UINT indexedMessage);  // loads the saved list, then scans and watches
void RequestRescan();
void RefreshApps();  // re-reads the Start menu list in the background
bool Indexing();     // true until a first list of files exists
void ScanNow();      // for --query: load or build everything on this thread
std::wstring IndexStats();
// `current` may change while this runs; the search then stops and returns nothing.
std::vector<Result> Search(const std::wstring &query, const std::atomic<unsigned> *current, unsigned mine);
void RememberLaunch(const std::wstring &target);
bool IsImagePath(const std::wstring &path);

// ---- media.cpp

struct Picture {
    int width = 0, height = 0;
    std::vector<uint32_t> pixels;           // premultiplied BGRA, top-down
    int sourceWidth = 0, sourceHeight = 0;  // image files only
    uint64_t bytes = 0;                     // image files only
};

void StartPictures(HWND notify, UINT message);
// Returns what is already loaded. Otherwise queues it, returns null and posts the message once it is there.
std::shared_ptr<const Picture> GetPicture(const std::wstring &target, int size, bool thumbnail);
void ForgetPictures();  // thumbnails and failures: files change

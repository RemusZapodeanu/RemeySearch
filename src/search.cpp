// The file list, the app list, ranking and the calculator.
#include "common.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cwctype>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace {

const int kMaxResults = 7;
const int kCandidates = 200;  // best names per thread that get the more expensive path checks

// ---------------------------------------------------------------- text

// Lower case without diacritics, one character for one, so positions stay comparable.
wchar_t Fold(wchar_t c) {
    if (c < 128) return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
    switch (c) {
    case L'ă': case L'â': case L'à': case L'á': case L'ä': case L'ã': case L'å': case L'ā':
    case L'Ă': case L'Â': case L'À': case L'Á': case L'Ä': case L'Ã': case L'Å': case L'Ā': return L'a';
    case L'î': case L'í': case L'ì': case L'ï': case L'ī': case L'Î': case L'Í': case L'Ì': case L'Ï': case L'Ī': return L'i';
    case L'ș': case L'ş': case L'ś': case L'š': case L'Ș': case L'Ş': case L'Ś': case L'Š': return L's';
    case L'ț': case L'ţ': case L'ť': case L'Ț': case L'Ţ': case L'Ť': return L't';
    case L'é': case L'è': case L'ê': case L'ë': case L'ē': case L'ě':
    case L'É': case L'È': case L'Ê': case L'Ë': case L'Ē': case L'Ě': return L'e';
    case L'ó': case L'ò': case L'ô': case L'ö': case L'õ': case L'ő':
    case L'Ó': case L'Ò': case L'Ô': case L'Ö': case L'Õ': case L'Ő': return L'o';
    case L'ú': case L'ù': case L'û': case L'ü': case L'ű': case L'Ú': case L'Ù': case L'Û': case L'Ü': case L'Ű': return L'u';
    case L'ç': case L'č': case L'Ç': case L'Č': return L'c';
    }
    return static_cast<wchar_t>(reinterpret_cast<uintptr_t>(CharLowerW(reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(c)))));
}

std::wstring Folded(const std::wstring &text) {
    std::wstring out(text);
    for (wchar_t &c : out) c = Fold(c);
    return out;
}

// After a space, dot, dash and the like, or at a camelCase hump.
bool StartsWord(const wchar_t *s, int i) {
    if (i == 0) return true;
    const wchar_t before = s[i - 1], here = s[i];
    return !iswalnum(before) || (iswlower(before) && iswupper(here)) || (iswalpha(before) && iswdigit(here));
}

// How well one typed word matches a name: exact, start, word start, anywhere, not at all.
int NameScore(const wchar_t *original, const wchar_t *folded, int length, const std::wstring &token) {
    const wchar_t *found = wcsstr(folded, token.c_str());
    if (!found) return 0;
    const int n = static_cast<int>(token.size());
    if (found == folded) {
        if (n == length) return 1000;
        if (folded[n] == L'.' && !wcschr(folded + n + 1, L'.')) return 950;  // the name without its extension
        return 800;
    }
    for (; found; found = wcsstr(found + 1, token.c_str()))
        if (StartsWord(original, static_cast<int>(found - folded))) return 600;
    return 400;
}

std::vector<std::wstring> Words(const std::wstring &folded) {
    std::vector<std::wstring> out;
    size_t at = 0;
    while (at < folded.size()) {
        const size_t space = folded.find(L' ', at);
        const size_t end = space == std::wstring::npos ? folded.size() : space;
        if (end > at) out.push_back(folded.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

bool HasExtension(const wchar_t *folded, const wchar_t *const *list, size_t count) {
    const wchar_t *dot = wcsrchr(folded, L'.');
    if (!dot) return false;
    for (size_t i = 0; i < count; i++)
        if (wcscmp(dot + 1, list[i]) == 0) return true;
    return false;
}

const wchar_t *const kImages[] = {L"png", L"jpg", L"jpeg", L"gif", L"bmp", L"webp", L"heic", L"tif", L"tiff", L"ico"};
const wchar_t *const kDocuments[] = {L"pdf", L"docx", L"doc", L"xlsx", L"xls", L"pptx", L"ppt", L"txt", L"md"};
const wchar_t *const kMedia[] = {L"mp4", L"mkv", L"mov", L"avi", L"webm", L"mp3", L"wav", L"flac"};
const wchar_t *const kPrograms[] = {L"exe", L"lnk", L"msi", L"url"};
const wchar_t *const kNoise[] = {L"dll", L"sys", L"mui", L"pyc", L"pyd", L"obj", L"tmp", L"log", L"map", L"cat",
                                 L"manifest", L"pdb", L"cache", L"dat", L"bin", L"etl", L"lock", L"meta", L"pak"};

template <size_t N>
bool Ext(const wchar_t *folded, const wchar_t *const (&list)[N]) {
    return HasExtension(folded, list, N);
}

int TypeBonus(const wchar_t *folded, bool directory) {
    if (directory) return 40;
    if (Ext(folded, kNoise)) return -300;
    if (Ext(folded, kDocuments)) return 30;
    if (Ext(folded, kImages) || Ext(folded, kMedia) || Ext(folded, kPrograms)) return 20;
    return 0;
}

// ---------------------------------------------------------------- the file list

struct Entry {
    uint32_t parent;  // index of the folder, or kTop for a drive
    uint32_t name;    // offset into names (UTF-8)
    uint16_t length;  // bytes
    uint8_t flags;
    uint8_t depth;
    uint16_t day;  // last change, in days since 2000
};

uint16_t DayOf(const FILETIME &time) {
    const uint64_t ticks = (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    const int64_t day = static_cast<int64_t>(ticks / 864000000000ULL) - 145731;  // days from 1601 to 2000
    return static_cast<uint16_t>(day < 0 ? 0 : day > 65535 ? 65535 : day);
}

int RecencyBonus(int age) { return age <= 2 ? 140 : age <= 7 ? 100 : age <= 30 ? 60 : age <= 180 ? 20 : 0; }

const uint32_t kTop = 0xFFFFFFFF;
const uint8_t kDir = 1, kHidden = 2;

struct Index {
    std::vector<Entry> entries;
    std::vector<char> names;
};

// Writes the name, zero terminated, and returns its length. `out` holds 512 characters.
int Decode(const Index &index, const Entry &e, wchar_t *out) {
    const char *in = index.names.data() + e.name;
    int n = 0;
    while (n < e.length && n < 500 && static_cast<unsigned char>(in[n]) < 128) {
        out[n] = static_cast<wchar_t>(in[n]);
        n++;
    }
    if (n < e.length) n = MultiByteToWideChar(CP_UTF8, 0, in, e.length, out, 511);
    out[n] = 0;
    return n;
}

std::wstring PathOf(const Index &index, uint32_t at) {
    uint32_t chain[64];
    int count = 0;
    for (; at != kTop && count < 64; at = index.entries[at].parent) chain[count++] = at;
    std::wstring path;
    wchar_t name[512];
    while (count) {
        Decode(index, index.entries[chain[--count]], name);
        if (!path.empty()) path += L'\\';
        path += name;
    }
    return path;
}

uint32_t Append(Index &index, uint32_t parent, const wchar_t *name, uint8_t flags, uint8_t depth, uint16_t day) {
    char utf8[1024];
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof utf8, nullptr, nullptr) - 1;
    if (bytes <= 0) return kTop;
    index.entries.push_back({parent, static_cast<uint32_t>(index.names.size()), static_cast<uint16_t>(bytes), flags, depth, day});
    index.names.insert(index.names.end(), utf8, utf8 + bytes);
    return static_cast<uint32_t>(index.entries.size() - 1);
}

// Folders that are listed themselves but whose contents are only noise. `parent` ends with a backslash.
bool SkipContents(const std::wstring &parent, const wchar_t *name) {
    static const wchar_t *const always[] = {L"$Recycle.Bin", L"System Volume Information", L"$WinREAgent", L"Recovery",
                                            L"node_modules", L".git", L"__pycache__", L"WinSxS", L"$Windows.~BT",
                                            L"$Windows.~WS", L"Windows.old"};
    for (const wchar_t *skip : always)
        if (_wcsicmp(name, skip) == 0) return true;
    if (parent.size() == 3 && _wcsicmp(name, L"Windows") == 0) return true;
    if (StrStrIW(parent.c_str(), L"\\AppData\\")) {
        static const wchar_t *const caches[] = {L"Temp", L"Cache", L"Code Cache", L"GPUCache", L"CachedData", L"cache2",
                                                L"CacheStorage", L"Service Worker", L"INetCache", L"Crashpad"};
        for (const wchar_t *skip : caches)
            if (_wcsicmp(name, skip) == 0) return true;
    }
    return false;
}

std::vector<std::wstring> FixedDrives() {
    std::vector<std::wstring> drives;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        const wchar_t root[] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', 0};
        if ((mask & (1u << i)) && GetDriveTypeW(root) == DRIVE_FIXED) drives.push_back(root);
    }
    return drives;
}

struct Found {
    std::wstring name;
    DWORD attributes;
    bool descend;
    uint16_t day;
};

void List(const std::wstring &folder, std::vector<Found> &out) {
    out.clear();
    WIN32_FIND_DATAW data;
    const std::wstring pattern = L"\\\\?\\" + folder + L"*";
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                   FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const wchar_t *name = data.cFileName;
        if (name[0] == L'.' && (!name[1] || (name[1] == L'.' && !name[2]))) continue;
        const bool directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        // Junctions and links would list things twice (or forever). Cloud folders are not links.
        const bool link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(data.dwReserved0);
        out.push_back({name, data.dwFileAttributes, directory && !link && !SkipContents(folder, name), DayOf(data.ftLastWriteTime)});
    } while (FindNextFileW(find, &data));
    FindClose(find);
}

void Walk(Index &index, int threadCount, bool background) {
    struct Job {
        std::wstring path;
        uint32_t entry;
        uint8_t depth;
    };
    std::mutex lock;
    std::condition_variable wake;
    std::vector<Job> jobs;
    int busy = 0;

    for (const std::wstring &drive : FixedDrives()) {
        const uint32_t at = Append(index, kTop, drive.substr(0, 2).c_str(), kDir, 0, 0);
        jobs.push_back({drive, at, 0});
    }

    auto work = [&] {
        if (background) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        std::vector<Found> found;
        std::unique_lock<std::mutex> held(lock);
        for (;;) {
            wake.wait(held, [&] { return !jobs.empty() || busy == 0; });
            if (jobs.empty()) break;
            const Job job = std::move(jobs.back());
            jobs.pop_back();
            busy++;
            held.unlock();
            List(job.path, found);
            held.lock();
            const uint8_t depth = static_cast<uint8_t>(job.depth + 1);
            for (const Found &f : found) {
                uint8_t flags = (f.attributes & FILE_ATTRIBUTE_DIRECTORY) ? kDir : 0;
                if (f.attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) flags |= kHidden;
                const uint32_t at = Append(index, job.entry, f.name.c_str(), flags, depth, f.day);
                if (f.descend && at != kTop && depth < 60) jobs.push_back({job.path + f.name + L"\\", at, depth});
            }
            busy--;
            wake.notify_all();
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < threadCount; i++) threads.emplace_back(work);
    for (std::thread &t : threads) t.join();
    index.entries.shrink_to_fit();
    index.names.shrink_to_fit();
}

struct Header {
    char magic[4];
    uint32_t entries, names;
};

bool Save(const Index &index) {
    const std::wstring path = DataFolder() + L"index.bin", temporary = path + L".new";
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const Header header = {{'R', 'S', 'I', '2'}, static_cast<uint32_t>(index.entries.size()),
                           static_cast<uint32_t>(index.names.size())};
    DWORD written;
    const bool ok = WriteFile(file, &header, sizeof header, &written, nullptr) &&
                    WriteFile(file, index.entries.data(), static_cast<DWORD>(index.entries.size() * sizeof(Entry)), &written, nullptr) &&
                    WriteFile(file, index.names.data(), static_cast<DWORD>(index.names.size()), &written, nullptr);
    CloseHandle(file);
    return ok && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::shared_ptr<Index> Load() {
    const std::wstring path = DataFolder() + L"index.bin";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    auto index = std::make_shared<Index>();
    Header header = {};
    LARGE_INTEGER size = {};
    DWORD got = 0;
    bool ok = GetFileSizeEx(file, &size) && ReadFile(file, &header, sizeof header, &got, nullptr) && got == sizeof header &&
              memcmp(header.magic, "RSI2", 4) == 0 &&
              static_cast<uint64_t>(size.QuadPart) == sizeof header + static_cast<uint64_t>(header.entries) * sizeof(Entry) + header.names;
    if (ok) {
        index->entries.resize(header.entries);
        index->names.resize(header.names);
        const DWORD entryBytes = header.entries * sizeof(Entry);
        ok = ReadFile(file, index->entries.data(), entryBytes, &got, nullptr) && got == entryBytes &&
             ReadFile(file, index->names.data(), header.names, &got, nullptr) && got == header.names;
    }
    CloseHandle(file);
    // A damaged file must not send anything out of bounds.
    for (uint32_t i = 0; ok && i < index->entries.size(); i++) {
        const Entry &e = index->entries[i];
        ok = (e.parent == kTop || e.parent < i) && static_cast<uint64_t>(e.name) + e.length <= index->names.size();
    }
    return ok ? index : nullptr;
}

std::mutex g_indexLock;
std::shared_ptr<const Index> g_index;

std::shared_ptr<const Index> CurrentIndex() {
    std::lock_guard<std::mutex> held(g_indexLock);
    return g_index;
}

void Publish(std::shared_ptr<const Index> index) {
    std::lock_guard<std::mutex> held(g_indexLock);
    g_index = std::move(index);
}

// ---------------------------------------------------------------- changes since the last scan

struct Added {
    std::wstring path;
    bool directory;
};
std::mutex g_changesLock;
std::vector<Added> g_added;
std::unordered_set<std::wstring> g_addedSet;
const size_t kMaxAdded = 10000;  // beyond this a new scan is cheaper than searching the list
HANDLE g_overflow, g_manual;  // events that ask for a new scan

bool Excluded(const std::wstring &path) {
    size_t start = 3;  // past "X:\"
    for (size_t slash; (slash = path.find(L'\\', start)) != std::wstring::npos; start = slash + 1) {
        if (SkipContents(path.substr(0, start), path.substr(start, slash - start).c_str())) return true;
    }
    return false;
}

void AddOne(const std::wstring &path, bool directory) {
    if (g_added.size() >= kMaxAdded) {
        SetEvent(g_overflow);
        return;
    }
    if (g_addedSet.insert(path).second) g_added.push_back({path, directory});
}

void AddChange(const std::wstring &path) {
    if (Excluded(path)) return;
    const DWORD attributes = GetFileAttributesW((L"\\\\?\\" + path).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return;
    const bool directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

    // A folder that was moved in or renamed brings contents that send no events of their own.
    std::vector<Added> inside;
    if (directory && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::vector<std::wstring> folders = {path + L"\\"};
        std::vector<Found> found;
        while (!folders.empty() && inside.size() < 3000) {
            const std::wstring folder = folders.back();
            folders.pop_back();
            List(folder, found);
            for (const Found &f : found) {
                inside.push_back({folder + f.name, (f.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
                if (f.descend) folders.push_back(folder + f.name + L"\\");
                if (inside.size() >= 3000) break;
            }
        }
    }
    if (inside.size() >= 3000) SetEvent(g_overflow);  // the rest is only found by a new scan
    std::lock_guard<std::mutex> held(g_changesLock);
    AddOne(path, directory);
    for (const Added &a : inside) AddOne(a.path, a.directory);
}

void Watch(std::wstring root) {
    HANDLE folder = CreateFileW(root.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (folder == INVALID_HANDLE_VALUE) return;
    std::vector<DWORD> buffer(16384);
    DWORD bytes = 0;
    while (ReadDirectoryChangesW(folder, buffer.data(), static_cast<DWORD>(buffer.size() * sizeof(DWORD)), TRUE,
                                 FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, &bytes, nullptr, nullptr)) {
        if (!bytes) {  // more changes than the buffer holds
            SetEvent(g_overflow);
            continue;
        }
        const char *at = reinterpret_cast<const char *>(buffer.data());
        for (;;) {
            const auto *info = reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(at);
            if (info->Action == FILE_ACTION_ADDED || info->Action == FILE_ACTION_RENAMED_NEW_NAME)
                AddChange(root + std::wstring(info->FileName, info->FileNameLength / sizeof(wchar_t)));
            if (!info->NextEntryOffset) break;
            at += info->NextEntryOffset;
        }
    }
    CloseHandle(folder);
}

void Scanner(HWND notify, UINT message) {
    std::shared_ptr<const Index> saved = Load();
    if (saved) {
        Publish(saved);
        saved.reset();
        PostMessageW(notify, message, 0, 0);
        WaitForSingleObject(g_manual, 4000);  // let the logon rush pass first
    }
    for (;;) {
        const bool have = CurrentIndex() != nullptr;
        size_t mark;
        {
            std::lock_guard<std::mutex> held(g_changesLock);
            mark = g_added.size();
        }
        auto fresh = std::make_shared<Index>();
        // The first list is wanted now; later ones stay out of everybody's way.
        Walk(*fresh, have ? 2 : 8, have);
        Publish(fresh);
        Save(*fresh);
        fresh.reset();
        {
            std::lock_guard<std::mutex> held(g_changesLock);
            for (size_t i = 0; i < mark && i < g_added.size(); i++) g_addedSet.erase(g_added[i].path);
            g_added.erase(g_added.begin(), g_added.begin() + std::min(mark, g_added.size()));
        }
        PostMessageW(notify, message, 0, 0);

        // Again on request, every few hours, or when changes were missed (but then not more often than every 10 minutes).
        if (WaitForSingleObject(g_manual, 10 * 60 * 1000) == WAIT_OBJECT_0) continue;
        const HANDLE either[] = {g_manual, g_overflow};
        WaitForMultipleObjects(2, either, FALSE, 6 * 60 * 60 * 1000);
    }
}

// ---------------------------------------------------------------- apps and settings

struct App {
    std::wstring name, folded, id;
};
std::mutex g_appsLock;
std::shared_ptr<const std::vector<App>> g_apps;
std::atomic<bool> g_loadingApps;
std::atomic<uint64_t> g_appsAt;
HWND g_notify;  // told when there is more to search than before
UINT g_indexedMessage;

void LoadApps() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto apps = std::make_shared<std::vector<App>>();
    IShellItem *folder = nullptr;
    if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder)))) {
        IEnumShellItems *items = nullptr;
        if (SUCCEEDED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items)))) {
            IShellItem *item = nullptr;
            while (items->Next(1, &item, nullptr) == S_OK) {
                PWSTR name = nullptr, id = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) &&
                    SUCCEEDED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &id)))
                    apps->push_back({name, Folded(name), id});
                CoTaskMemFree(name);
                CoTaskMemFree(id);
                item->Release();
            }
            items->Release();
        }
        folder->Release();
    }
    if (!apps->empty()) {
        bool changed;
        {
            std::lock_guard<std::mutex> held(g_appsLock);
            changed = !g_apps || g_apps->size() != apps->size();
            g_apps = apps;
        }
        if (changed && g_notify) PostMessageW(g_notify, g_indexedMessage, 0, 0);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    g_appsAt = GetTickCount64();
    g_loadingApps = false;
}

std::shared_ptr<const std::vector<App>> CurrentApps() {
    std::lock_guard<std::mutex> held(g_appsLock);
    return g_apps;
}

struct Setting {
    const wchar_t *name, *words, *uri;
};
const Setting kSettings[] = {
    {L"Ecran", L"display monitor rezolutie luminozitate refresh", L"ms-settings:display"},
    {L"Sunet", L"sound volum audio boxe casti microfon", L"ms-settings:sound"},
    {L"Bluetooth și dispozitive", L"devices", L"ms-settings:bluetooth"},
    {L"Rețea și internet", L"network wifi ethernet", L"ms-settings:network"},
    {L"Aplicații instalate", L"apps dezinstalare uninstall programe", L"ms-settings:appsfeatures"},
    {L"Aplicații de pornire", L"startup autostart", L"ms-settings:startupapps"},
    {L"Aplicații implicite", L"default apps", L"ms-settings:defaultapps"},
    {L"Windows Update", L"actualizari updates", L"ms-settings:windowsupdate"},
    {L"Personalizare", L"personalization tema theme culori", L"ms-settings:personalization"},
    {L"Fundal", L"wallpaper background desktop", L"ms-settings:personalization-background"},
    {L"Bara de activități", L"taskbar", L"ms-settings:taskbar"},
    {L"Notificări", L"notifications nu deranja", L"ms-settings:notifications"},
    {L"Stocare", L"storage spatiu disc", L"ms-settings:storagesense"},
    {L"Alimentare și repaus", L"power sleep energie", L"ms-settings:powersleep"},
    {L"Mouse", L"cursor pointer", L"ms-settings:mousetouchpad"},
    {L"Tastatură", L"keyboard typing", L"ms-settings:typing"},
    {L"Dată și oră", L"date time ceas", L"ms-settings:dateandtime"},
    {L"Limbă și regiune", L"language region", L"ms-settings:regionlanguage"},
    {L"Conturi", L"accounts parola login", L"ms-settings:yourinfo"},
    {L"Confidențialitate", L"privacy permisiuni camera", L"ms-settings:privacy"},
    {L"Mod de joc", L"game mode gaming", L"ms-settings:gaming-gamemode"},
    {L"Imprimante", L"printers scanere", L"ms-settings:printers"},
    {L"Despre acest PC", L"about system specificatii ram procesor", L"ms-settings:about"},
    {L"Panou de control", L"control panel", L"control.exe"},
    {L"Manager dispozitive", L"device manager drivere", L"devmgmt.msc"},
};

// ---------------------------------------------------------------- what gets opened often

std::mutex g_historyLock;
std::unordered_map<std::wstring, int> g_history;
bool g_historyLoaded;

void LoadHistory() {
    if (g_historyLoaded) return;
    g_historyLoaded = true;
    FILE *file = nullptr;
    if (_wfopen_s(&file, (DataFolder() + L"history.txt").c_str(), L"r, ccs=UTF-8") || !file) return;
    wchar_t line[2048];
    while (fgetws(line, 2048, file)) {
        wchar_t *tab = wcschr(line, L'\t');
        if (!tab) continue;
        *tab++ = 0;
        tab[wcscspn(tab, L"\r\n")] = 0;
        g_history[tab] = _wtoi(line);
    }
    fclose(file);
}

int HistoryBonus(const std::wstring &target) {
    std::lock_guard<std::mutex> held(g_historyLock);
    LoadHistory();
    const auto found = g_history.find(target);
    return found == g_history.end() ? 0 : 60 + 40 * std::min(found->second, 8);
}

// ---------------------------------------------------------------- calculator

struct Calculator {
    const wchar_t *at;
    int operations = 0;
    bool ok = true;
    bool percent = false;

    void Space() {
        while (*at == L' ') at++;
    }
    double Sum() {
        double value = Product();
        for (Space(); *at == L'+' || *at == L'-'; Space()) {
            const wchar_t op = *at++;
            const int before = operations;
            percent = false;
            double other = Product();
            // "200 + 10%" means ten percent of what is there so far.
            if (percent && operations == before + 1) other *= value;
            value = op == L'+' ? value + other : value - other;
            operations++;
        }
        return value;
    }
    double Product() {
        double value = Power();
        for (Space(); *at == L'*' || *at == L'/' || *at == L'x'; Space()) {
            const wchar_t op = *at++;
            const double other = Power();
            value = op == L'/' ? value / other : value * other;
            operations++;
        }
        return value;
    }
    double Power() {
        const double value = Unary();
        Space();
        if (*at != L'^' || depth > 60) return value;
        at++;
        operations++;
        depth++;
        const double exponent = Power();
        depth--;
        return std::pow(value, exponent);
    }
    double Unary() {
        Space();
        if (*at == L'-' && depth < 60) {
            at++;
            depth++;
            const double value = -Unary();
            depth--;
            return value;
        }
        double value = Primary();
        Space();
        if (*at == L'%') {
            at++;
            operations++;
            percent = true;
            value /= 100;
        }
        return value;
    }
    double Primary() {
        Space();
        if (*at == L'(' && depth < 60) {
            at++;
            depth++;
            const double value = Sum();
            depth--;
            Space();
            if (*at == L')') at++;
            else ok = false;
            return value;
        }
        double value = 0, scale = 0;
        bool digits = false;
        for (; iswdigit(*at) || ((*at == L'.' || *at == L',') && !scale); at++) {
            if (!iswdigit(*at)) {
                scale = 1;
                continue;
            }
            digits = true;
            value = value * 10 + (*at - L'0');
            if (scale) scale *= 10;
        }
        if (!digits) ok = false;
        return scale ? value / scale : value;
    }
    int depth = 0;
};

bool Calculate(const std::wstring &text, std::wstring &out) {
    Calculator calculator{text.c_str()};
    const double value = calculator.Sum();
    calculator.Space();
    if (!calculator.ok || *calculator.at || !calculator.operations || !std::isfinite(value)) return false;
    wchar_t buffer[64];
    if (std::fabs(value) < 1e15 && std::fabs(value - std::round(value)) < 1e-9)
        swprintf_s(buffer, L"%.0f", std::round(value) + 0.0);
    else
        swprintf_s(buffer, L"%.10g", value);
    out = buffer;
    return true;
}

// "2024-03-15" or "1920x1080" also reads as a sum, but is usually part of a file name.
bool LooksLikeName(const std::wstring &folded) {
    std::vector<size_t> groups;  // lengths of the runs of digits
    wchar_t separator = 0;
    size_t run = 0;
    for (const wchar_t c : folded) {
        if (iswdigit(c)) {
            run++;
            continue;
        }
        if (!run || (c != L'-' && c != L'x') || (separator && c != separator)) return false;
        separator = c;
        groups.push_back(run);
        run = 0;
    }
    if (!run) return false;
    groups.push_back(run);
    if (separator == L'-') return groups.size() == 3 && (groups[0] == 4 || groups[2] == 4);
    return separator == L'x' && groups.size() == 2 && groups[0] >= 3 && groups[0] <= 5 && groups[1] >= 3 && groups[1] <= 5;
}

// ---------------------------------------------------------------- ranking

// One typing mistake: a wrong, extra, missing or swapped letter.
bool NearPrefix(const wchar_t *word, const std::wstring &typed) {
    const size_t n = typed.size(), have = wcslen(word);
    size_t i = 0;
    while (i < n && i < have && word[i] == typed[i]) i++;
    if (i == n) return true;
    if (i >= have) return i + 1 == n;
    auto rest = [&](size_t w, size_t t) { return w <= have && n - t <= have - w && wmemcmp(word + w, typed.c_str() + t, n - t) == 0; };
    return rest(i + 1, i + 1) || rest(i, i + 1) || rest(i + 1, i) ||
           (i + 1 < n && i + 1 < have && word[i] == typed[i + 1] && word[i + 1] == typed[i] && rest(i + 2, i + 2));
}

// Apps also answer to initials ("vsc"), letters in order and one typo.
int AppWordScore(const App &app, const std::wstring &token) {
    const int length = static_cast<int>(app.name.size());
    if (const int score = NameScore(app.name.c_str(), app.folded.c_str(), length, token)) return score;
    if (token.size() < 2) return 0;
    std::wstring initials;
    bool typo = false;
    for (int i = 0; i < length; i++) {
        if (!iswalnum(app.folded[i]) || !StartsWord(app.name.c_str(), i)) continue;
        initials += app.folded[i];
        if (token.size() >= 4 && app.folded[i] == token[0] && NearPrefix(app.folded.c_str() + i, token)) typo = true;
    }
    if (initials.compare(0, token.size(), token) == 0) return 650;
    if (typo) return 300;
    if (token.size() >= 3 && !app.folded.empty() && app.folded[0] == token[0]) {
        size_t used = 0;
        for (const wchar_t c : app.folded)
            if (used < token.size() && c == token[used]) used++;
        if (used == token.size()) return 220;
    }
    return 0;
}

struct Candidate {
    int score;
    uint32_t entry;
    bool operator<(const Candidate &other) const { return score > other.score; }  // smallest on top of the heap
};

struct Query {
    std::vector<std::wstring> words;
    std::wstring folded;
};

// The score of a file or folder by its name; `parent` is asked for only when a word is not in the name.
template <class Parent>
int FileScore(const Query &query, const wchar_t *name, const wchar_t *folded, int length, Parent parent) {
    int total = 0, inName = 0;
    if (query.words.size() > 1 && std::none_of(query.words.begin(), query.words.end(),
                                               [&](const std::wstring &word) { return wcsstr(folded, word.c_str()) != nullptr; }))
        return 0;
    for (const std::wstring &word : query.words) {
        int score = NameScore(name, folded, length, word);
        if (score) {
            inName++;
        } else {
            if (query.words.size() < 2) return 0;
            if (parent().find(word) == std::wstring::npos) return 0;  // `parent` gives it already folded
            score = 100;
        }
        total += score;
    }
    if (!inName) return 0;
    int result = total / static_cast<int>(query.words.size());
    if (query.words.size() > 1 && wcsstr(folded, query.folded.c_str())) result = std::max(result, 850);
    return result;
}

uint16_t Today() {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return DayOf(now);
}

// What is higher up is more likely meant than what is buried.
int DepthPenalty(int depth) { return 14 * depth; }
int ShallowFolderBonus(bool directory, int depth) { return !directory ? 0 : depth == 1 ? 140 : depth == 2 ? 60 : 0; }

void SearchRange(const Index &index, const Query &query, uint32_t begin, uint32_t end,
                 const std::atomic<unsigned> *current, unsigned mine, std::vector<Candidate> &best) {
    wchar_t name[512], folded[512];
    const int today = Today();
    // Siblings are next to each other, so one folder path serves a whole run of them.
    uint32_t pathFor = kTop;
    std::wstring parentPath;
    for (uint32_t i = begin; i < end; i++) {
        if (!(i & 4095) && current && current->load(std::memory_order_relaxed) != mine) return;
        const Entry &e = index.entries[i];
        if (e.parent == kTop) continue;
        const int length = Decode(index, e, name);
        for (int c = 0; c <= length; c++) folded[c] = Fold(name[c]);
        int score = FileScore(query, name, folded, length, [&]() -> const std::wstring & {
            if (pathFor != e.parent) {
                pathFor = e.parent;
                parentPath = Folded(PathOf(index, e.parent));
            }
            return parentPath;
        });
        if (!score) continue;
        const bool directory = (e.flags & kDir) != 0;
        score += TypeBonus(folded, directory) - std::min(length, 60) - DepthPenalty(e.depth) - ((e.flags & kHidden) ? 200 : 0) +
                 ShallowFolderBonus(directory, e.depth) + RecencyBonus(today - e.day);
        if (best.size() < kCandidates) {
            best.push_back({score, i});
            std::push_heap(best.begin(), best.end());
        } else if (score > best.front().score) {
            std::pop_heap(best.begin(), best.end());
            best.back() = {score, i};
            std::push_heap(best.begin(), best.end());
        }
    }
}

std::wstring Profile() {
    wchar_t buffer[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"USERPROFILE", buffer, MAX_PATH);
    return Folded(buffer) + L"\\";
}

int PlaceBonus(const std::wstring &folded, const std::wstring &profile) {
    int bonus = 0;
    const auto has = [&](const wchar_t *part) { return folded.find(part) != std::wstring::npos; };
    if (has(L"\\appdata\\")) bonus -= 250;
    else if (folded.compare(0, profile.size(), profile) == 0) {
        bonus += 80;
        if (has(L"\\desktop\\") || has(L"\\documents\\") || has(L"\\downloads\\") || has(L"\\pictures\\") || has(L"\\videos\\"))
            bonus += 40;
    }
    if (has(L"\\.")) bonus -= 220;  // inside .cache, .vscode and the like
    if (has(L"\\cache\\") || has(L"\\scratch\\") || has(L"\\virtualbox vms\\")) bonus -= 100;
    if (has(L"\\msys64\\") || has(L"\\windows kits\\")) bonus -= 150;  // thousands of toolchain files
    if (has(L"\\program files")) bonus -= 120;
    if (has(L"\\programdata\\") || has(L"\\site-packages\\")) bonus -= 200;
    if (has(L"\\steamapps\\common\\")) bonus -= 80;
    return bonus;
}

Result FileResult(const std::wstring &path, bool directory, int score) {
    Result r;
    const size_t slash = path.find_last_of(L'\\');
    r.name = path.substr(slash + 1);
    r.detail = path.substr(0, slash == 2 ? 3 : slash);
    r.target = path;
    r.score = score;
    r.kind = directory ? Kind::Folder : IsImagePath(path) ? Kind::Image : Kind::File;
    const size_t n = r.name.size();
    if (!directory && n > 4 && _wcsicmp(r.name.c_str() + n - 4, L".lnk") == 0) r.name.resize(n - 4);
    return r;
}

}  // namespace

bool IsImagePath(const std::wstring &path) { return Ext(Folded(path).c_str(), kImages); }

std::wstring DataFolder() {
    PWSTR local = nullptr;
    std::wstring folder;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) folder = local;
    CoTaskMemFree(local);
    folder += L"\\RemeySearch";
    CreateDirectoryW(folder.c_str(), nullptr);
    return folder + L"\\";
}

void StartIndex(HWND notify, UINT indexedMessage) {
    g_overflow = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_manual = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_notify = notify;
    g_indexedMessage = indexedMessage;
    std::thread(Scanner, notify, indexedMessage).detach();
    for (const std::wstring &drive : FixedDrives()) std::thread(Watch, drive).detach();
    RefreshApps();
}

void RequestRescan() {
    if (g_manual) SetEvent(g_manual);
}

void RefreshApps() {
    if (g_appsAt && GetTickCount64() - g_appsAt < 20000) return;
    if (g_loadingApps.exchange(true)) return;
    std::thread(LoadApps).detach();
}

bool Indexing() { return CurrentIndex() == nullptr; }

void ScanNow() {
    LoadApps();
    auto index = Load();
    if (!index) {
        index = std::make_shared<Index>();
        Walk(*index, 8, false);
        Save(*index);
    }
    Publish(index);
}

std::wstring IndexStats() {
    const auto index = CurrentIndex();
    const auto apps = CurrentApps();
    wchar_t buffer[200];
    swprintf_s(buffer, L"%zu files and folders, %.1f MB, %zu apps", index ? index->entries.size() : 0,
               index ? (index->entries.size() * sizeof(Entry) + index->names.size()) / 1048576.0 : 0.0, apps ? apps->size() : 0);
    return buffer;
}

void RememberLaunch(const std::wstring &target) {
    std::lock_guard<std::mutex> held(g_historyLock);
    LoadHistory();
    g_history[target]++;
    FILE *file = nullptr;
    if (_wfopen_s(&file, (DataFolder() + L"history.txt").c_str(), L"w, ccs=UTF-8") || !file) return;
    for (const auto &item : g_history) fwprintf(file, L"%d\t%s\n", item.second, item.first.c_str());
    fclose(file);
}

std::vector<Result> Search(const std::wstring &text, const std::atomic<unsigned> *current, unsigned mine) {
    const size_t first = text.find_first_not_of(L' ');
    if (first == std::wstring::npos) return {};
    const std::wstring trimmed = text.substr(first, text.find_last_not_of(L' ') - first + 1);

    Query query;
    query.folded = Folded(trimmed);
    query.words = Words(query.folded);
    if (query.words.empty()) return {};

    std::vector<Result> found;
    std::wstring number;
    if (Calculate(trimmed, number))
        found.push_back({Kind::Calc, number, trimmed + L"  ·  Enter copiază", number, 1000000});

    std::vector<std::wstring> appNames;
    if (const auto apps = CurrentApps()) {
        for (const App &app : *apps) {
            int total = 0;
            for (const std::wstring &word : query.words) {
                const int score = AppWordScore(app, word);
                if (!score) {
                    total = 0;
                    break;
                }
                total += score;
            }
            if (!total) continue;
            const std::wstring target = L"shell:AppsFolder\\" + app.id;
            const int score = total / static_cast<int>(query.words.size()) + 450 - std::min<int>(static_cast<int>(app.name.size()), 60) +
                              HistoryBonus(target);
            found.push_back({Kind::App, app.name, L"Meniul Start", target, score});
            appNames.push_back(app.folded);
        }
    }

    for (const Setting &setting : kSettings) {
        const std::wstring name = Folded(setting.name), words = Folded(setting.words);
        int total = 0;
        for (const std::wstring &word : query.words) {
            int score = NameScore(setting.name, name.c_str(), static_cast<int>(name.size()), word);
            if (!score && word.size() >= 3)
                if (NameScore(setting.words, words.c_str(), static_cast<int>(words.size()), word) >= 600) score = 500;
            if (!score || (word.size() < 2 && score < 800)) {
                total = 0;
                break;
            }
            total += score;
        }
        if (total)
            found.push_back({Kind::Setting, setting.name, L"Setări Windows", setting.uri,
                             total / static_cast<int>(query.words.size()) + 150 + HistoryBonus(setting.uri)});
    }

    std::vector<Candidate> candidates;
    const auto index = CurrentIndex();
    if (index) {
        const uint32_t count = static_cast<uint32_t>(index->entries.size());
        const uint32_t threads = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
        std::vector<std::vector<Candidate>> best(threads);
        std::vector<std::thread> workers;
        for (uint32_t t = 1; t < threads; t++)
            workers.emplace_back(SearchRange, std::cref(*index), std::cref(query), static_cast<uint32_t>(static_cast<uint64_t>(count) * t / threads),
                                 static_cast<uint32_t>(static_cast<uint64_t>(count) * (t + 1) / threads), current, mine, std::ref(best[t]));
        SearchRange(*index, query, 0, count / threads, current, mine, best[0]);
        for (std::thread &worker : workers) worker.join();
        for (const auto &part : best) candidates.insert(candidates.end(), part.begin(), part.end());
    }
    if (current && current->load() != mine) return {};

    const std::wstring profile = Profile();
    std::sort(candidates.begin(), candidates.end());
    if (candidates.size() > 2 * kCandidates) candidates.resize(2 * kCandidates);
    std::unordered_set<std::wstring> seen;
    auto consider = [&](const std::wstring &path, bool directory, int score) {
        const std::wstring folded = Folded(path);
        if (!seen.insert(folded).second) return;
        score += PlaceBonus(folded, profile) + HistoryBonus(path);
        Result r = FileResult(path, directory, score);
        // A shortcut to something already listed as an app is the same thing twice.
        if (folded.size() > 4 && folded.compare(folded.size() - 4, 4, L".lnk") == 0 &&
            std::find(appNames.begin(), appNames.end(), Folded(r.name)) != appNames.end())
            return;
        found.push_back(std::move(r));
    };
    for (const Candidate &c : candidates) consider(PathOf(*index, c.entry), (index->entries[c.entry].flags & kDir) != 0, c.score);

    std::vector<Added> added;
    {
        std::lock_guard<std::mutex> held(g_changesLock);
        added = g_added;
    }
    size_t looked = 0;
    for (const Added &a : added) {
        if (!(++looked & 1023) && current && current->load() != mine) return {};
        const size_t slash = a.path.find_last_of(L'\\');
        const std::wstring name = a.path.substr(slash + 1), folded = Folded(name);
        const int score = FileScore(query, name.c_str(), folded.c_str(), static_cast<int>(name.size()),
                                    [&] { return Folded(a.path.substr(0, slash)); });
        if (!score) continue;
        const int depth = static_cast<int>(std::count(a.path.begin(), a.path.end(), L'\\'));
        consider(a.path, a.directory,
                 score + TypeBonus(folded.c_str(), a.directory) - std::min<int>(static_cast<int>(name.size()), 60) -
                     DepthPenalty(depth) + ShallowFolderBonus(a.directory, depth) + RecencyBonus(0));
    }

    std::stable_sort(found.begin(), found.end(), [](const Result &a, const Result &b) { return a.score > b.score; });

    // Keep the best ones that still exist; deleted files drop out here.
    std::vector<Result> out;
    for (Result &r : found) {
        if (static_cast<int>(out.size()) >= kMaxResults) break;
        if ((r.kind == Kind::Folder || r.kind == Kind::Image || r.kind == Kind::File) &&
            GetFileAttributesW((L"\\\\?\\" + r.target).c_str()) == INVALID_FILE_ATTRIBUTES)
            continue;
        out.push_back(std::move(r));
    }
    if (out.size() > 1 && out[0].kind == Kind::Calc && LooksLikeName(query.folded) &&
        Folded(out[1].name).find(query.folded) != std::wstring::npos)
        std::swap(out[0], out[1]);
    return out;
}

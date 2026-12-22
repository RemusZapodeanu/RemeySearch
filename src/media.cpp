// Icons and image previews, loaded on side threads so the list never waits for them.
#include "common.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace {

struct Request {
    std::wstring key, target;
    int size;
    bool thumbnail;
};

std::mutex g_lock;
std::condition_variable g_wake;
std::deque<Request> g_queue[2];                                            // icons, thumbnails
std::unordered_map<std::wstring, std::shared_ptr<const Picture>> g_cache;  // null: still loading, or there is none
std::deque<std::wstring> g_previews;                                       // the big ones, oldest first
HWND g_notify;
UINT g_message;

// Looking inside a file that is only in the cloud would download it.
bool CloudOnly(const std::wstring &path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS));
}

bool ReadBitmap(HBITMAP bitmap, Picture &out) {
    BITMAP info = {};
    if (!GetObjectW(bitmap, sizeof info, &info) || info.bmWidth <= 0 || info.bmHeight <= 0) return false;
    out.width = info.bmWidth;
    out.height = info.bmHeight;
    out.pixels.resize(static_cast<size_t>(out.width) * out.height);
    BITMAPINFO format = {};
    format.bmiHeader.biSize = sizeof format.bmiHeader;
    format.bmiHeader.biWidth = out.width;
    format.bmiHeader.biHeight = -out.height;
    format.bmiHeader.biPlanes = 1;
    format.bmiHeader.biBitCount = 32;
    format.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    const int lines = GetDIBits(screen, bitmap, 0, out.height, out.pixels.data(), &format, DIB_RGB_COLORS);
    ReleaseDC(nullptr, screen);
    if (lines != out.height) return false;

    bool anyAlpha = false;
    for (const uint32_t p : out.pixels)
        if (p >> 24) {
            anyAlpha = true;
            break;
        }
    for (uint32_t &p : out.pixels) {
        if (!anyAlpha) {
            p |= 0xFF000000;
            continue;
        }
        const uint32_t a = p >> 24;  // premultiplied: no channel may exceed it
        p = (a << 24) | (std::min((p >> 16) & 255, a) << 16) | (std::min((p >> 8) & 255, a) << 8) | std::min(p & 255, a);
    }
    return true;
}

void Describe(const std::wstring &path, Picture &out) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
        out.bytes = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    IWICImagingFactory *factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return;
    IWICBitmapDecoder *decoder = nullptr;
    if (SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        IWICBitmapFrameDecode *frame = nullptr;
        UINT width = 0, height = 0;
        if (SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&width, &height))) {
            out.sourceWidth = static_cast<int>(width);
            out.sourceHeight = static_cast<int>(height);
        }
        if (frame) frame->Release();
        decoder->Release();
    }
    factory->Release();
}

std::shared_ptr<Picture> Load(const Request &request) {
    if (request.thumbnail && CloudOnly(request.target)) return nullptr;
    IShellItemImageFactory *factory = nullptr;
    if (FAILED(SHCreateItemFromParsingName(request.target.c_str(), nullptr, IID_PPV_ARGS(&factory)))) return nullptr;
    const SIZE size = {request.size, request.size};
    HBITMAP bitmap = nullptr;
    const HRESULT result = factory->GetImage(
        size, static_cast<SIIGBF>(SIIGBF_RESIZETOFIT | (request.thumbnail ? SIIGBF_THUMBNAILONLY : SIIGBF_ICONONLY)), &bitmap);
    factory->Release();
    if (FAILED(result)) return nullptr;
    auto picture = std::make_shared<Picture>();
    const bool ok = ReadBitmap(bitmap, *picture);
    DeleteObject(bitmap);
    if (!ok) return nullptr;
    if (request.thumbnail && request.size > 100) Describe(request.target, *picture);
    return picture;
}

void Worker(int which) {
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    for (;;) {
        Request request;
        {
            std::unique_lock<std::mutex> held(g_lock);
            g_wake.wait(held, [&] { return !g_queue[which].empty(); });
            request = std::move(g_queue[which].back());  // the latest request is what is on screen now
            g_queue[which].pop_back();
        }
        std::shared_ptr<Picture> picture = Load(request);
        {
            std::lock_guard<std::mutex> held(g_lock);
            g_cache[request.key] = picture;
            if (picture && request.size > 100) {
                g_previews.push_back(request.key);
                if (g_previews.size() > 12) {
                    g_cache.erase(g_previews.front());
                    g_previews.pop_front();
                }
            }
        }
        if (picture) PostMessageW(g_notify, g_message, 0, 0);
    }
}

}  // namespace

void StartPictures(HWND notify, UINT message) {
    g_notify = notify;
    g_message = message;
    std::thread(Worker, 0).detach();
    std::thread(Worker, 1).detach();
}

// What was read from a file is read again the next time, and so is what could not be loaded.
void ForgetPictures() {
    std::lock_guard<std::mutex> held(g_lock);
    g_queue[0].clear();
    g_queue[1].clear();
    g_previews.clear();
    for (auto at = g_cache.begin(); at != g_cache.end();)
        at = !at->second || at->first[0] == L't' ? g_cache.erase(at) : std::next(at);
}

std::shared_ptr<const Picture> GetPicture(const std::wstring &target, int size, bool thumbnail) {
    const std::wstring key = (thumbnail ? L"t" : L"i") + std::to_wstring(size) + L"|" + target;
    std::lock_guard<std::mutex> held(g_lock);
    const auto found = g_cache.find(key);
    if (found != g_cache.end()) return found->second;
    if (g_cache.size() > 600) {
        g_cache.clear();
        g_previews.clear();
    }
    g_cache[key] = nullptr;
    std::deque<Request> &queue = g_queue[thumbnail ? 1 : 0];
    queue.push_back({key, target, size, thumbnail});
    if (queue.size() > 24) {  // left behind by fast typing
        g_cache.erase(queue.front().key);
        queue.pop_front();
    }
    g_wake.notify_all();
    return nullptr;
}

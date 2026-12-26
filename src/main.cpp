// RemeySearch: a bar on Alt+Space or Alt+Enter that finds apps, files, folders, images, Windows settings and does sums.
#define SECURITY_WIN32
#include "common.h"

#include <windowsx.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <initguid.h>
#include <propkey.h>
#include <security.h>
#include <stdlib.h>
#include <stdio.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "resource.h"

namespace {

const wchar_t kName[] = L"RemeySearch";

// Sizes in 96-dpi units.
const float kWidth = 640, kInput = 60, kRow = 48, kListGap = 6, kPreview = 214, kEmpty = 34, kFooter = 24;
const float kTopGap = 56;  // from the top of the screen
const float kSlide = 16;   // how far it comes in from above
const double kAnimationMs = 160;
const float kMaxHeight = kInput + kListGap + 7 * kRow + kPreview + kFooter;
const int kShrink = 8;  // the backdrop is kept this many times smaller; blurred, nobody can tell
const float kMenuWidth = 236, kMenuHeight = 38;  // the right-click menu

const UINT WM_TRAY = WM_APP + 1, WM_OPEN_REQUEST = WM_APP + 2, WM_QUIT_REQUEST = WM_APP + 3;
const UINT WM_RESULTS = WM_APP + 4, WM_PICTURE = WM_APP + 5, WM_INDEXED = WM_APP + 6;
const UINT WM_NO_LOCATION = WM_APP + 7;
const int kHotkeySpace = 1, kHotkeyEnter = 2;
const UINT_PTR kCaretTimer = 1;
const ULONG_PTR kShowQuery = 0x52535131;  // WM_COPYDATA: open with this text

enum { MENU_OPEN = 1, MENU_AUTOSTART, MENU_RESCAN, MENU_EXIT };

HINSTANCE g_instance;
HWND g_window, g_previous;
UINT g_taskbarCreated;
UINT g_dpi = 96;
int g_left, g_top;  // where the bar rests
bool g_shown, g_animating, g_caretOn;
LARGE_INTEGER g_animationStart;
POINT g_pointer;  // to tell a moved mouse from a list appearing under a still one

std::wstring g_query;
size_t g_caret;
bool g_allSelected;
float g_scroll;  // long text slides left
std::vector<Result> g_results;
int g_selected;
bool g_openWhenReady, g_revealWhenReady, g_adminWhenReady;  // Enter pressed before the results arrived
bool g_nothing;                           // the last search found nothing
bool g_menu, g_menuHot;                   // the right-click menu of the selected row; the pointer is on it
float g_menuX, g_menuY;                   // where it was asked for
bool g_menuEmpty;                         // there is nothing to show for that row
unsigned g_menuSerial;                    // of the menu that is open
std::atomic<bool> g_autostart;            // as Task Scheduler last said
std::mutex g_autostartLock;               // one schtasks run at a time

std::atomic<unsigned> g_generation;  // of the text being searched for
unsigned g_resultsFor;               // generation of the results on screen
std::mutex g_searchLock;
std::condition_variable g_searchWake;
std::wstring g_searchText;
unsigned g_searchAsked, g_searchDone;
std::vector<Result> g_searchResults;

ID2D1Factory *g_d2d;
IDWriteFactory *g_dwrite;
ID2D1DCRenderTarget *g_target;
ID2D1SolidColorBrush *g_brush;
IDWriteTextFormat *g_queryFont, *g_nameFont, *g_smallFont, *g_rightFont, *g_glyphFont;
HDC g_memory;
HBITMAP g_bitmap;
int g_bitmapWidth, g_bitmapHeight;
std::vector<uint32_t> g_backdrop;  // what is behind the bar, small and blurred
int g_backdropWidth, g_backdropHeight;

int Px(float units) { return static_cast<int>(units * g_dpi / 96.0f + 0.5f); }

D2D1_COLOR_F Rgb(int r, int g, int b, float a = 1.0f) { return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a); }
D2D1_COLOR_F White(float a) { return Rgb(241, 241, 243, a); }
D2D1_COLOR_F Accent() { return Rgb(224, 77, 116); }

bool HasText() { return g_query.find_first_not_of(L' ') != std::wstring::npos; }
bool Current() { return g_resultsFor == g_generation.load(); }
bool IsFile(Kind kind) { return kind == Kind::File || kind == Kind::Folder || kind == Kind::Image; }
bool ShowsPreview() {
    return g_selected < static_cast<int>(g_results.size()) && g_results[g_selected].kind == Kind::Image;
}

float Height() {
    float height = kInput;
    if (!HasText()) return height;
    if (!g_results.empty())
        height += kListGap + g_results.size() * kRow + (ShowsPreview() ? kPreview : 0) + kFooter;
    else if (Current() || g_nothing)  // stays open while the next letter is being searched
        height += kEmpty + kFooter;
    return height;
}

// ---------------------------------------------------------------- drawing

IDWriteTextFormat *Font(const wchar_t *family, float size, DWRITE_TEXT_ALIGNMENT alignment) {
    IDWriteTextFormat *format = nullptr;
    g_dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL, size, L"", &format);
    if (!format) return nullptr;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    format->SetTextAlignment(alignment);
    IDWriteInlineObject *dots = nullptr;
    if (SUCCEEDED(g_dwrite->CreateEllipsisTrimmingSign(format, &dots))) {
        const DWRITE_TRIMMING trimming = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        format->SetTrimming(&trimming, dots);
        dots->Release();
    }
    return format;
}

bool InitDrawing() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(&g_dwrite))))
        return false;
    g_queryFont = Font(L"Segoe UI Variable Display", 22, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_nameFont = Font(L"Segoe UI Variable Text", 14.5f, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_smallFont = Font(L"Segoe UI Variable Text", 11.5f, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_rightFont = Font(L"Segoe UI Variable Text", 11.5f, DWRITE_TEXT_ALIGNMENT_TRAILING);
    g_glyphFont = Font(L"Segoe Fluent Icons", 18, DWRITE_TEXT_ALIGNMENT_CENTER);
    g_memory = CreateCompatibleDC(nullptr);
    return g_queryFont && g_nameFont && g_smallFont && g_rightFont && g_glyphFont && g_memory;
}

bool EnsureTarget() {
    if (g_target) return true;
    // Drawn by the processor: for one small bar the graphics driver would cost ~50 MB of memory for nothing.
    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(g_d2d->CreateDCRenderTarget(&properties, &g_target))) return false;
    if (SUCCEEDED(g_target->CreateSolidColorBrush(White(1), &g_brush))) return true;
    g_target->Release();
    g_target = nullptr;
    return false;
}

bool EnsureBitmap(int width, int height) {
    if (width <= g_bitmapWidth && height <= g_bitmapHeight) return true;
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof info.bmiHeader;
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -std::max(height, Px(700));
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) return false;
    SelectObject(g_memory, bitmap);
    if (g_bitmap) DeleteObject(g_bitmap);
    g_bitmap = bitmap;
    g_bitmapWidth = width;
    g_bitmapHeight = -info.bmiHeader.biHeight;
    return true;
}

void Fill(float left, float top, float right, float bottom, D2D1_COLOR_F color, float radius = 0) {
    g_brush->SetColor(color);
    const D2D1_RECT_F rect = D2D1::RectF(left, top, right, bottom);
    if (radius > 0)
        g_target->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), g_brush);
    else
        g_target->FillRectangle(rect, g_brush);
}

void Text(const std::wstring &text, IDWriteTextFormat *font, float left, float top, float right, float bottom,
          D2D1_COLOR_F color) {
    g_brush->SetColor(color);
    g_target->DrawText(text.c_str(), static_cast<UINT32>(text.size()), font, D2D1::RectF(left, top, right, bottom), g_brush,
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// Centred in the box and shrunk to fit it, never enlarged.
void DrawPicture(const Picture &picture, float left, float top, float right, float bottom) {
    ID2D1Bitmap *bitmap = nullptr;
    const D2D1_BITMAP_PROPERTIES properties =
        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(g_target->CreateBitmap(D2D1::SizeU(picture.width, picture.height), picture.pixels.data(), picture.width * 4,
                                      properties, &bitmap)))
        return;
    float width = picture.width * 96.0f / g_dpi, height = picture.height * 96.0f / g_dpi;
    const float fit = std::min((right - left) / width, (bottom - top) / height);
    if (fit < 1) {
        width *= fit;
        height *= fit;
    }
    const float x = left + (right - left - width) / 2, y = top + (bottom - top - height) / 2;
    g_target->DrawBitmap(bitmap, D2D1::RectF(x, y, x + width, y + height));
    bitmap->Release();
}

// The frosted glass is our own, so it does not depend on the Windows "transparency effects" switch:
// a picture of what is behind the bar, taken just before it opens.
void BoxBlur(std::vector<uint32_t> &pixels, int width, int height) {
    std::vector<uint32_t> out(pixels.size());
    for (int pass = 0; pass < 6; pass++) {  // across and down, three times each
        const int dx = pass & 1 ? 0 : 1, dy = pass & 1;
        for (int y = 0; y < height; y++)
            for (int x = 0; x < width; x++) {
                uint32_t r = 0, g = 0, b = 0;
                for (int k = -2; k <= 2; k++) {
                    const uint32_t p = pixels[static_cast<size_t>(std::clamp(y + k * dy, 0, height - 1)) * width +
                                              std::clamp(x + k * dx, 0, width - 1)];
                    r += (p >> 16) & 255;
                    g += (p >> 8) & 255;
                    b += p & 255;
                }
                out[static_cast<size_t>(y) * width + x] = 0xFF000000 | ((r / 5) << 16) | ((g / 5) << 8) | (b / 5);
            }
        pixels.swap(out);
    }
}

void CaptureBackdrop() {
    g_backdrop.clear();
    g_backdropWidth = Px(kWidth) / kShrink;
    g_backdropHeight = Px(kMaxHeight) / kShrink;
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof info.bmiHeader;
    info.bmiHeader.biWidth = g_backdropWidth;
    info.bmiHeader.biHeight = -g_backdropHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    uint32_t *bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, reinterpret_cast<void **>(&bits), nullptr, 0);
    if (!bitmap) return;
    HDC screen = GetDC(nullptr), memory = CreateCompatibleDC(screen);
    const HGDIOBJ old = SelectObject(memory, bitmap);
    SetStretchBltMode(memory, HALFTONE);
    if (StretchBlt(memory, 0, 0, g_backdropWidth, g_backdropHeight, screen, g_left, g_top, Px(kWidth), Px(kMaxHeight), SRCCOPY)) {
        GdiFlush();
        g_backdrop.assign(bits, bits + static_cast<size_t>(g_backdropWidth) * g_backdropHeight);
        for (uint32_t &p : g_backdrop) p |= 0xFF000000;
        BoxBlur(g_backdrop, g_backdropWidth, g_backdropHeight);
    }
    SelectObject(memory, old);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    DeleteObject(bitmap);
}

void DrawGlass() {
    ID2D1Bitmap *bitmap = nullptr;
    const D2D1_BITMAP_PROPERTIES properties =
        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (!g_backdrop.empty() &&
        SUCCEEDED(g_target->CreateBitmap(D2D1::SizeU(g_backdropWidth, g_backdropHeight), g_backdrop.data(),
                                         g_backdropWidth * 4, properties, &bitmap))) {
        g_target->DrawBitmap(bitmap, D2D1::RectF(0, 0, kWidth, kMaxHeight));
        bitmap->Release();
    }
    Fill(0, 0, kWidth, kMaxHeight, Rgb(13, 12, 15, 0.74f));
}

void DrawInput() {
    const float left = 56, right = kWidth - 20;
    Text(L"\uE721", g_glyphFont, 18, 0, 46, kInput, White(0.55f));
    if (g_query.empty()) {
        Text(L"Caută", g_queryFont, left + 3, 0, right, kInput, White(0.35f));
        Text(L"made by Remey", g_rightFont, right - 160, 0, right, kInput, White(0.2f));
        if (g_caretOn) Fill(left, 19, left + 1.5f, 41, Accent());
        return;
    }
    IDWriteTextLayout *layout = nullptr;
    if (FAILED(g_dwrite->CreateTextLayout(g_query.c_str(), static_cast<UINT32>(g_query.size()), g_queryFont, 6000, kInput, &layout)))
        return;
    float caretX = 0, caretY = 0;
    DWRITE_HIT_TEST_METRICS hit = {};
    layout->HitTestTextPosition(static_cast<UINT32>(g_caret), FALSE, &caretX, &caretY, &hit);
    DWRITE_TEXT_METRICS metrics = {};
    layout->GetMetrics(&metrics);
    const float length = metrics.widthIncludingTrailingWhitespace, visible = right - left;
    if (caretX - g_scroll > visible) g_scroll = caretX - visible;
    if (caretX < g_scroll) g_scroll = caretX;
    g_scroll = std::max(0.0f, std::min(g_scroll, length - visible));

    g_target->PushAxisAlignedClip(D2D1::RectF(left - 2, 0, right + 2, kInput), D2D1_ANTIALIAS_MODE_ALIASED);
    const float x = left - g_scroll;
    if (g_allSelected) Fill(x - 2, 16, x + length + 2, 44, Rgb(164, 34, 66, 0.5f), 4);
    g_brush->SetColor(White(1));
    g_target->DrawTextLayout(D2D1::Point2F(x, 0), layout, g_brush);
    if (g_caretOn) Fill(x + caretX, 19, x + caretX + 1.5f, 41, Accent());
    g_target->PopAxisAlignedClip();
    layout->Release();
}

const wchar_t *KindName(Kind kind) {
    switch (kind) {
    case Kind::App: return L"Aplicație";
    case Kind::Folder: return L"Folder";
    case Kind::Image: return L"Imagine";
    case Kind::Setting: return L"Setare";
    case Kind::Calc: return L"Calcul";
    default: return L"Fișier";
    }
}

void DrawIcon(const Result &result, float left, float top) {
    if (result.kind == Kind::Setting || result.kind == Kind::Calc) {
        Fill(left + 1, top + 1, left + 31, top + 31, White(0.12f), 8);
        Text(result.kind == Kind::Setting ? L"\uE713" : L"\uE8EF", g_glyphFont, left + 1, top + 1, left + 31, top + 31, White(0.95f));
        return;
    }
    std::shared_ptr<const Picture> picture;
    if (result.kind == Kind::Image) picture = GetPicture(result.target, Px(32), true);
    if (!picture) picture = GetPicture(result.target, Px(32), false);
    if (picture) DrawPicture(*picture, left, top, left + 32, top + 32);
}

void DrawRow(int i, float y) {
    const Result &result = g_results[i];
    if (i == g_selected) {
        Fill(8, y + 1, kWidth - 8, y + kRow - 1, Rgb(164, 34, 66, 0.24f), 11);
        Fill(8, y + 11, 11, y + kRow - 11, Accent(), 1.5f);
    }
    DrawIcon(result, 22, y + 8);
    Text(result.name, g_nameFont, 66, y + 5, kWidth - 112, y + 26, White(1));
    Text(result.detail, g_smallFont, 66, y + 26, kWidth - 112, y + 43, White(0.5f));
    Text(KindName(result.kind), g_rightFont, kWidth - 106, y, kWidth - 22, y + kRow, White(0.45f));
}

std::wstring SizeText(uint64_t bytes) {
    wchar_t text[32];
    if (bytes >= 1048576)
        swprintf_s(text, L"%.1f MB", bytes / 1048576.0);
    else
        swprintf_s(text, L"%.0f KB", std::ceil(bytes / 1024.0));
    std::wstring out = text;
    std::replace(out.begin(), out.end(), L'.', L',');
    return out;
}

void DrawPreview(float y) {
    const Result &result = g_results[g_selected];
    const float left = 14, right = kWidth - 14, top = y + 6, bottom = top + 176;
    Fill(left, top, right, bottom, Rgb(0, 0, 0, 0.3f), 11);
    std::wstring details;
    auto picture = GetPicture(result.target, Px(320), true);
    if (!picture) picture = GetPicture(result.target, Px(32), false);  // the icon until then, never an empty box
    if (picture) {
        DrawPicture(*picture, left + 4, top + 4, right - 4, bottom - 4);
        if (picture->sourceWidth)
            details = std::to_wstring(picture->sourceWidth) + L" × " + std::to_wstring(picture->sourceHeight) + L"  ·  ";
        if (picture->bytes) details += SizeText(picture->bytes);
    }
    Text(result.name, g_smallFont, left + 4, bottom + 4, right - 220, bottom + 28, White(0.75f));
    Text(details, g_rightFont, right - 210, bottom + 4, right - 4, bottom + 28, White(0.45f));
}

void DrawList() {
    const float height = Height();
    if (height <= kInput) return;
    Fill(0, kInput - 0.5f, kWidth, kInput + 0.5f, White(0.09f));
    float y = kInput + kListGap;
    if (g_results.empty()) Text(L"Niciun rezultat", g_smallFont, 22, kInput, 300, kInput + kEmpty, White(0.5f));
    for (int i = 0; i < static_cast<int>(g_results.size()); i++, y += kRow) DrawRow(i, y);
    if (ShowsPreview()) DrawPreview(y);
    if (Indexing()) Text(L"se indexează fișierele…", g_smallFont, 22, height - kFooter, 320, height - 4, White(0.4f));
    Text(L"made by Remey", g_rightFont, kWidth - 200, height - kFooter, kWidth - 16, height - 4, White(0.3f));
}

// Never taller than the window: it moves up instead.
D2D1_RECT_F MenuRect() {
    const float top = std::min(g_menuY, Height() - kMenuHeight - 4);
    return D2D1::RectF(g_menuX, top, g_menuX + kMenuWidth, top + kMenuHeight);
}

void DrawMenu() {
    if (!g_menu) return;
    const D2D1_RECT_F r = MenuRect();
    const bool usable = !g_menuEmpty;
    Fill(r.left, r.top, r.right, r.bottom, Rgb(31, 27, 33), 9);
    g_brush->SetColor(White(0.14f));
    g_target->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), 9, 9),
                                   g_brush);
    if (usable && g_menuHot) Fill(r.left + 4, r.top + 4, r.right - 4, r.bottom - 4, Rgb(164, 34, 66, 0.55f), 6);
    const float strength = usable ? 0.95f : 0.4f;
    Text(L"\uE838", g_glyphFont, r.left + 6, r.top, r.left + 36, r.bottom, White(strength));
    Text(usable ? L"Deschide locația" : L"Nu are locație", g_nameFont, r.left + 42, r.top, r.right - 8, r.bottom, White(strength));
    if (usable) Text(L"Ctrl+Enter", g_rightFont, r.right - 90, r.top, r.right - 12, r.bottom, White(0.4f));
}

void Present(HDC dc) {
    RECT client;
    GetClientRect(g_window, &client);
    BitBlt(dc, 0, 0, client.right, client.bottom, g_memory, 0, 0, SRCCOPY);
}

void Render() {
    if (!g_shown) return;
    RECT client;
    GetClientRect(g_window, &client);
    if (client.right <= 0 || client.bottom <= 0 || !EnsureTarget() || !EnsureBitmap(client.right, client.bottom)) return;
    if (FAILED(g_target->BindDC(g_memory, &client))) return;
    g_target->SetDpi(static_cast<float>(g_dpi), static_cast<float>(g_dpi));
    g_target->BeginDraw();
    g_target->Clear(Rgb(13, 12, 15));
    g_target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    DrawGlass();
    DrawInput();
    DrawList();
    DrawMenu();
    if (g_target->EndDraw() == D2DERR_RECREATE_TARGET) {
        g_brush->Release();
        g_target->Release();
        g_target = nullptr;
        InvalidateRect(g_window, nullptr, FALSE);
        return;
    }
    HDC dc = GetDC(g_window);
    Present(dc);
    ReleaseDC(g_window, dc);
}

// Fits the window to what there is to show and repaints.
void Layout() {
    if (!g_shown) return;
    RECT rc;
    GetWindowRect(g_window, &rc);
    const int width = Px(kWidth), height = Px(Height());
    if (rc.right - rc.left != width || rc.bottom - rc.top != height)
        SetWindowPos(g_window, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Render();
}

// ---------------------------------------------------------------- searching

void SearchThread() {
    unsigned done = 0;
    for (;;) {
        std::wstring text;
        unsigned generation;
        {
            std::unique_lock<std::mutex> held(g_searchLock);
            g_searchWake.wait(held, [&] { return g_searchAsked != done; });
            text = g_searchText;
            generation = g_searchAsked;
        }
        done = generation;
        std::vector<Result> results = Search(text, &g_generation, generation);
        if (g_generation.load() != generation) continue;  // more has been typed since
        {
            std::lock_guard<std::mutex> held(g_searchLock);
            g_searchResults = std::move(results);
            g_searchDone = generation;
        }
        PostMessageW(g_window, WM_RESULTS, 0, 0);
    }
}

void StartSearch() {
    const unsigned generation = ++g_generation;
    {
        std::lock_guard<std::mutex> held(g_searchLock);
        g_searchText = g_query;
        g_searchAsked = generation;
    }
    g_searchWake.notify_one();
}

void QueryChanged() {
    g_menu = false;
    g_selected = 0;
    g_openWhenReady = false;
    g_caretOn = true;
    if (HasText()) {
        StartSearch();
    } else {
        g_results.clear();
        g_nothing = false;
        g_resultsFor = ++g_generation;
    }
    Layout();
}

// ---------------------------------------------------------------- showing and hiding

void Hide(bool giveBackFocus) {
    if (!g_shown) return;
    g_shown = false;  // first: what follows sends messages that would otherwise re-enter
    g_menu = false;
    g_animating = false;
    KillTimer(g_window, kCaretTimer);
    // Has to happen before hiding, while we still own the foreground.
    if (giveBackFocus && GetForegroundWindow() == g_window && g_previous && IsWindowVisible(g_previous))
        SetForegroundWindow(g_previous);
    SetWindowLongPtrW(g_window, GWLP_HWNDPARENT, 0);  // before hiding: an owned window hands the focus to its owner
    ShowWindow(g_window, SW_HIDE);
    ++g_generation;  // stops a search in progress
    g_results.clear();
    g_query.clear();
    g_caret = 0;
    ForgetPictures();
}

// The taskbar of this monitor, if a window that fills the screen is hiding it.
HWND CoveredTaskbar(HMONITOR monitor) {
    for (const wchar_t *kind : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        for (HWND tray = nullptr; (tray = FindWindowExW(nullptr, tray, kind, nullptr)) != nullptr;) {
            RECT r;
            if (MonitorFromWindow(tray, MONITOR_DEFAULTTONULL) != monitor || !GetWindowRect(tray, &r)) continue;
            const POINT middle = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
            return GetAncestor(WindowFromPoint(middle), GA_ROOT) == tray ? nullptr : tray;
        }
    }
    return nullptr;
}

void Show(const std::wstring &query) {
    if (!g_shown) g_previous = GetForegroundWindow();
    GetCursorPos(&g_pointer);
    const HMONITOR monitor = MonitorFromPoint(g_pointer, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = {sizeof info};
    GetMonitorInfoW(monitor, &info);
    UINT dpiX = 96, dpiY = 96;
    GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
    g_dpi = dpiX;
    g_left = info.rcWork.left + (info.rcWork.right - info.rcWork.left - Px(kWidth)) / 2;
    g_top = info.rcWork.top + Px(kTopGap);
    RefreshApps();

    g_query = query;
    g_caret = g_query.size();
    g_allSelected = false;
    g_scroll = 0;
    g_results.clear();
    g_nothing = false;
    if (!g_shown) {
        CaptureBackdrop();  // before the bar itself is in the way
        // Start brings the taskbar up over a full-screen game or video, so the bar does too: while a taskbar owns
        // it, Explorer keeps that taskbar in front. Only then, since owning ties our input to Explorer's.
        SetWindowLongPtrW(g_window, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(CoveredTaskbar(monitor)));
    }
    g_shown = true;
    SetLayeredWindowAttributes(g_window, 0, 0, LWA_ALPHA);
    SetWindowPos(g_window, HWND_TOPMOST, g_left, g_top - Px(kSlide), Px(kWidth), Px(kInput), SWP_SHOWWINDOW);
    QueryChanged();
    SetForegroundWindow(g_window);
    SetTimer(g_window, kCaretTimer, 530, nullptr);
    QueryPerformanceCounter(&g_animationStart);
    g_animating = true;
}

// One frame of coming in: slide down and fade in, easing out.
void Animate() {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const double t = std::min(1.0, (now.QuadPart - g_animationStart.QuadPart) * 1000.0 / frequency.QuadPart / kAnimationMs);
    const double eased = 1 - std::pow(1 - t, 3);
    SetWindowPos(g_window, nullptr, g_left, g_top - Px(static_cast<float>(kSlide * (1 - eased))), 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetLayeredWindowAttributes(g_window, 0, static_cast<BYTE>(255 * eased + 0.5), LWA_ALPHA);
    if (t >= 1) g_animating = false;
}

// ---------------------------------------------------------------- opening

void CopyText(const std::wstring &text) {
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    if (!memory) return;
    memcpy(GlobalLock(memory), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(memory);
    bool taken = false;
    if (OpenClipboard(g_window)) {
        taken = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
        CloseClipboard();
    }
    if (!taken) GlobalFree(memory);
}

// The values of one key in a Valve text file: "key"  "value", with \\ and \" escaped.
std::vector<std::wstring> ValveValues(const std::wstring &file, const wchar_t *key) {
    std::vector<std::wstring> values;
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return values;
    std::string bytes(262144, '\0');
    DWORD read = 0;
    if (!ReadFile(handle, &bytes[0], static_cast<DWORD>(bytes.size()), &read, nullptr)) read = 0;
    CloseHandle(handle);
    std::wstring text(read, L'\0');
    text.resize(MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(read), &text[0], static_cast<int>(read)));
    const std::wstring quoted = L"\"" + std::wstring(key) + L"\"";
    for (size_t at = text.find(quoted); at != std::wstring::npos; at = text.find(quoted, at)) {
        at = text.find(L'"', at + quoted.size());
        if (at == std::wstring::npos) break;
        std::wstring value;
        for (at++; at < text.size() && text[at] != L'"'; at++) {
            if (text[at] == L'\\' && at + 1 < text.size()) at++;
            value += text[at];
        }
        values.push_back(value);
    }
    return values;
}

// Steam's Start menu entries are links, not files, so the game's folder comes from Steam's own lists.
std::wstring SteamGameFolder(const std::wstring &id) {
    if (id.empty() || id.find_first_not_of(L"0123456789") != std::wstring::npos) return {};
    wchar_t steam[MAX_PATH];
    DWORD size = sizeof steam;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, steam, &size)) return {};
    std::vector<std::wstring> libraries = ValveValues(std::wstring(steam) + L"\\steamapps\\libraryfolders.vdf", L"path");
    libraries.insert(libraries.begin(), steam);
    for (std::wstring library : libraries) {
        std::replace(library.begin(), library.end(), L'/', L'\\');
        for (const std::wstring &name : ValveValues(library + L"\\steamapps\\appmanifest_" + id + L".acf", L"installdir")) {
            const std::wstring folder = library + L"\\steamapps\\common\\" + name;
            if (GetFileAttributesW(folder.c_str()) != INVALID_FILE_ATTRIBUTES) return folder;
        }
    }
    return {};
}

// There is no folder to show for a setting, a sum or a Store app.
bool MayHaveLocation(const Result &result) {
    return IsFile(result.kind) || (result.kind == Kind::App && result.target.find(L'!') == std::wstring::npos);
}

// What "Deschide locația" shows for a result: empty for a setting, a sum, a Store app or a web link.
// A trailing backslash means "go inside this folder" rather than "select it in its parent".
// Asks the shell and the disk, which can be slow (a sleeping drive): never call it on the window's thread.
std::wstring Location(const Result &result) {
    if (!MayHaveLocation(result)) return {};
    if (IsFile(result.kind)) return result.target;
    std::wstring path;
    IShellItem2 *item = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(result.target.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
        PWSTR found = nullptr;
        if (SUCCEEDED(item->GetString(PKEY_Link_TargetParsingPath, &found))) path = found;
        CoTaskMemFree(found);
        item->Release();
    }
    const std::wstring steam = L"steam://rungameid/";
    if (path.compare(0, steam.size(), steam) == 0) {
        const std::wstring folder = SteamGameFolder(path.substr(steam.size()));
        return folder.empty() ? folder : folder + L"\\";
    }
    return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES ? std::wstring() : path;
}

// The verb of the item's own right-click menu, so Start menu entries work too. False when the item has no
// such verb (a document, a folder, a setting, most Store apps); true also when the user refused the prompt.
bool RunAsAdministrator(SHELLEXECUTEINFOW info, const std::wstring &target) {
    // A bare name such as control.exe means the Windows one, never a file of that name on the desktop.
    std::wstring path = target;
    if (target.find_first_of(L"\\:") == std::wstring::npos) {
        wchar_t system[MAX_PATH];
        if (!GetSystemDirectoryW(system, MAX_PATH)) return false;
        path = std::wstring(system) + L"\\" + target;
    }
    PIDLIST_ABSOLUTE item = nullptr;
    if (FAILED(SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr))) return false;
    info.fMask |= SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI;
    info.lpFile = nullptr;
    info.lpIDList = item;
    info.lpVerb = L"runas";
    const bool done = ShellExecuteExW(&info) || GetLastError() == ERROR_CANCELLED;
    CoTaskMemFree(item);
    return done;
}

// On its own thread: the shell can take its time, above all when the processor is busy.
void Launch(const Result &result, bool reveal, bool admin) {
    std::thread([result, reveal, admin] {
        (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const std::wstring show = reveal ? Location(result) : std::wstring();
        if (reveal && (show.empty() || show.back() != L'\\')) {
            PIDLIST_ABSOLUTE item = nullptr;
            if (!show.empty() && SUCCEEDED(SHParseDisplayName(show.c_str(), nullptr, &item, 0, nullptr))) {
                SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
                CoTaskMemFree(item);
            }
        } else {
            const std::wstring &target = reveal ? show : result.target;
            const std::wstring folder =
                !reveal && IsFile(result.kind) ? target.substr(0, target.find_last_of(L'\\') + 1) : std::wstring();
            SHELLEXECUTEINFOW info = {sizeof info};
            info.fMask = SEE_MASK_NOASYNC;
            info.lpFile = target.c_str();
            info.lpDirectory = folder.empty() ? nullptr : folder.c_str();
            info.nShow = SW_SHOWNORMAL;
            if (!admin || !RunAsAdministrator(info, target)) ShellExecuteExW(&info);
        }
        CoUninitialize();
    }).detach();
}

// `asShown`: a row was clicked, so it is that one, even if newer results are on their way.
void Open(bool reveal, bool asShown = false, bool admin = false) {
    // Enter before the results of what was typed: wait for them, unless the highlight was moved onto a row.
    if (!asShown && !Current() && g_selected == 0) {
        g_openWhenReady = true;
        g_revealWhenReady = reveal;
        g_adminWhenReady = admin;
        return;
    }
    if (g_selected >= static_cast<int>(g_results.size())) return;
    const Result result = g_results[g_selected];
    if (result.kind == Kind::Calc) {
        CopyText(result.target);
        Hide(true);
        return;
    }
    if (reveal && !MayHaveLocation(result)) return;
    AllowSetForegroundWindow(ASFW_ANY);
    RememberLaunch(result.target);
    Launch(result, reveal, admin);
    Hide(false);
}

void CloseMenu() {
    if (!g_menu) return;
    g_menu = false;
    Render();
}

// The right-click menu of a row, at the pointer (client pixels).
void OpenMenu(int row, int x, int y) {
    const Result result = g_results[row];
    g_selected = row;
    g_menu = true;
    g_menuHot = false;
    g_menuEmpty = !MayHaveLocation(result);
    g_menuX = std::clamp(x * 96.0f / g_dpi, 8.0f, kWidth - kMenuWidth - 8);
    g_menuY = std::max(y * 96.0f / g_dpi, kInput + 2);
    const unsigned serial = ++g_menuSerial;
    Layout();
    if (g_menuEmpty || result.kind != Kind::App) return;
    // Some apps turn out to have no folder (a web link, a game no longer installed): grey the entry then.
    std::thread([result, serial] {
        (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (Location(result).empty()) PostMessageW(g_window, WM_NO_LOCATION, serial, 0);
        CoUninitialize();
    }).detach();
}

bool OnMenu(int x, int y) {
    const D2D1_RECT_F r = MenuRect();
    const float unitsX = x * 96.0f / g_dpi, unitsY = y * 96.0f / g_dpi;
    return unitsX >= r.left && unitsX < r.right && unitsY >= r.top && unitsY < r.bottom;
}

void RevealFromMenu() {
    if (!g_menuEmpty) Open(true, true);
}

// ---------------------------------------------------------------- typing

bool Held(int key) { return GetKeyState(key) < 0; }

void Insert(const std::wstring &text) {
    if (g_allSelected) {
        g_query.clear();
        g_caret = 0;
        g_allSelected = false;
    }
    if (g_query.size() + text.size() > 200) return;
    g_query.insert(g_caret, text);
    g_caret += text.size();
    QueryChanged();
}

size_t WordEdge(size_t from, int step) {
    const auto letter = [&](size_t i) { return IsCharAlphaNumericW(g_query[i]) != FALSE; };
    if (step < 0) {
        while (from > 0 && !letter(from - 1)) from--;
        while (from > 0 && letter(from - 1)) from--;
    } else {
        while (from < g_query.size() && !letter(from)) from++;
        while (from < g_query.size() && letter(from)) from++;
    }
    return from;
}

void Erase(bool forward, bool word) {
    size_t from = g_caret, to = g_caret;
    if (g_allSelected) {
        from = 0;
        to = g_query.size();
        g_allSelected = false;
    } else if (forward) {
        if (to < g_query.size()) to = word ? WordEdge(to, 1) : to + 1;
    } else if (from > 0) {
        from = word ? WordEdge(from, -1) : from - 1;
    }
    if (from == to) return;
    g_query.erase(from, to - from);
    g_caret = from;
    QueryChanged();
}

void MoveCaret(size_t to) {
    g_caret = std::min(to, g_query.size());
    g_allSelected = false;
    g_caretOn = true;
    Render();
}

void Select(int step) {
    const int count = static_cast<int>(g_results.size());
    if (!count) return;
    g_selected = (g_selected + step + count) % count;
    Layout();  // the preview comes and goes
}

void Paste() {
    if (!OpenClipboard(g_window)) return;
    std::wstring text;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t *s = static_cast<const wchar_t *>(GlobalLock(data))) {
            for (; *s && *s != L'\r' && *s != L'\n' && text.size() < 200; s++) text += *s == L'\t' ? L' ' : *s;
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    if (g_shown && !text.empty()) Insert(text);  // reading the clipboard can let other messages in
}

void KeyDown(WPARAM key) {
    if (g_menu && key != VK_SHIFT && key != VK_CONTROL && key != VK_MENU) {
        if (key == VK_RETURN) {
            RevealFromMenu();
            return;
        }
        CloseMenu();
        if (key == VK_ESCAPE) return;  // the first Esc only closes the menu
    }
    const bool control = Held(VK_CONTROL);
    switch (key) {
    case VK_ESCAPE: Hide(true); break;
    case VK_RETURN: Open(control, false, !control && Held(VK_SHIFT)); break;
    case VK_DOWN: Select(1); break;
    case VK_UP: Select(-1); break;
    case VK_TAB: Select(Held(VK_SHIFT) ? -1 : 1); break;
    case VK_BACK: Erase(false, control); break;
    case VK_DELETE: Erase(true, control); break;
    case VK_LEFT: MoveCaret(g_allSelected || !g_caret ? 0 : g_caret - 1); break;
    case VK_RIGHT: MoveCaret(g_allSelected ? g_query.size() : g_caret + 1); break;
    case VK_HOME: MoveCaret(0); break;
    case VK_END: MoveCaret(g_query.size()); break;
    case 'A':
        if (control && !g_query.empty()) {
            g_allSelected = true;
            g_caret = g_query.size();
            Render();
        }
        break;
    case 'V':
        if (control) Paste();
        break;
    case 'C':
        if (!control) break;
        if (g_allSelected)
            CopyText(g_query);
        else if (g_selected < static_cast<int>(g_results.size()))
            CopyText(g_results[g_selected].target);
        break;
    }
}

int RowAt(int y) {
    const float units = y * 96.0f / g_dpi - kInput - kListGap;
    if (units < 0) return -1;
    const int row = static_cast<int>(units / kRow);
    return row < static_cast<int>(g_results.size()) ? row : -1;
}

// Like RowAt, but the picture under the list stands for the selected row.
int ClickedAt(int y) {
    const int row = RowAt(y);
    if (row >= 0) return row;
    return ShowsPreview() && y * 96.0f / g_dpi > kInput + kListGap + g_results.size() * kRow ? g_selected : -1;
}

// ---------------------------------------------------------------- start with Windows (Task Scheduler)

// A logon task starts earlier than a "Run" registry entry, which Explorer delays.
DWORD RunSchtasks(const wchar_t *arguments) {
    wchar_t system[MAX_PATH];
    if (!GetSystemDirectoryW(system, MAX_PATH)) return static_cast<DWORD>(-1);
    wchar_t command[2 * MAX_PATH + 128];
    if (_snwprintf_s(command, _TRUNCATE, L"\"%s\\schtasks.exe\" %s", system, arguments) < 0)
        return static_cast<DWORD>(-1);
    STARTUPINFOW startup = {sizeof startup};
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS, nullptr,
                        nullptr, &startup, &process))
        return static_cast<DWORD>(-1);
    DWORD code = static_cast<DWORD>(-1);
    if (WaitForSingleObject(process.hProcess, 15000) == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code;
}

bool IsAutostartEnabled() { return RunSchtasks(L"/query /tn RemeySearch") == 0; }
bool DisableAutostart() { return RunSchtasks(L"/delete /tn RemeySearch /f") == 0; }

std::wstring XmlEscape(const wchar_t *in) {
    std::wstring out;
    for (; *in; in++) {
        if (*in == L'&') out += L"&amp;";
        else if (*in == L'<') out += L"&lt;";
        else if (*in == L'>') out += L"&gt;";
        else out += *in;
    }
    return out;
}

bool EnableAutostart() {
    wchar_t exe[MAX_PATH], user[512];
    ULONG userLength = 512;
    const DWORD exeLength = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!exeLength || exeLength >= MAX_PATH || !GetUserNameExW(NameSamCompatible, user, &userLength)) return false;
    const std::wstring who = XmlEscape(user);
    // Priority 4 is "normal": the scheduler's default of 7 would also page our memory out first.
    const std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"<RegistrationInfo><Description>RemeySearch (Alt+Space, Alt+Enter)</Description></RegistrationInfo>\r\n"
        L"<Triggers><LogonTrigger><Enabled>true</Enabled><UserId>" + who + L"</UserId></LogonTrigger></Triggers>\r\n"
        L"<Principals><Principal id=\"Author\"><UserId>" + who + L"</UserId><LogonType>InteractiveToken</LogonType>"
        L"<RunLevel>LeastPrivilege</RunLevel></Principal></Principals>\r\n"
        L"<Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>"
        L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
        L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
        L"<ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Priority>4</Priority></Settings>\r\n"
        L"<Actions Context=\"Author\"><Exec><Command>" + XmlEscape(exe) + L"</Command><Arguments>--startup</Arguments></Exec></Actions>\r\n"
        L"</Task>\r\n";

    wchar_t temp[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"rss", 0, path)) return false;
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const WORD bom = 0xFEFF;
    DWORD written;
    const bool saved = WriteFile(file, &bom, sizeof bom, &written, nullptr) &&
                       WriteFile(file, xml.c_str(), static_cast<DWORD>(xml.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
    bool ok = false;
    if (saved) {
        wchar_t arguments[MAX_PATH + 64];
        _snwprintf_s(arguments, _TRUNCATE, L"/create /tn RemeySearch /xml \"%s\" /f", path);
        ok = RunSchtasks(arguments) == 0;
    }
    DeleteFileW(path);
    return ok;
}

// Asking Task Scheduler takes a moment, so never on the thread that answers the hotkey.
// `repair`: a moved or renamed exe leaves the logon task pointing nowhere.
void RefreshAutostart(bool repair) {
    std::thread([repair] {
        std::lock_guard<std::mutex> held(g_autostartLock);
        g_autostart = IsAutostartEnabled();
        if (repair && g_autostart) EnableAutostart();
    }).detach();
}

// ---------------------------------------------------------------- tray

NOTIFYICONDATAW TrayData() {
    NOTIFYICONDATAW data = {};
    data.cbSize = sizeof data;
    data.hWnd = g_window;
    data.uID = 1;
    return data;
}

void AddTrayIcon() {
    NOTIFYICONDATAW data = TrayData();
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    data.uCallbackMessage = WM_TRAY;
    data.hIcon = static_cast<HICON>(LoadImageW(g_instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wcscpy_s(data.szTip, L"RemeySearch (Alt+Space, Alt+Enter)");
    Shell_NotifyIconW(NIM_ADD, &data);
}

void Notify(const wchar_t *text) {
    NOTIFYICONDATAW data = TrayData();
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = NIIF_USER;
    wcscpy_s(data.szInfoTitle, kName);
    wcscpy_s(data.szInfo, text);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void SetAutostart(bool enable) {
    std::thread([enable] {
        std::lock_guard<std::mutex> held(g_autostartLock);
        if (enable ? EnableAutostart() : DisableAutostart())
            g_autostart = enable;
        else
            Notify(L"Nu am putut schimba pornirea automată.");
    }).detach();
}

void ShowTrayMenu() {
    POINT cursor;
    GetCursorPos(&cursor);
    const bool autostart = g_autostart;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, MENU_OPEN, L"Caută\tAlt+Space");
    AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : 0), MENU_AUTOSTART, L"Pornește cu Windows");
    AppendMenuW(menu, MF_STRING, MENU_RESCAN, L"Reindexează fișierele");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, MENU_EXIT, L"Ieșire");
    SetForegroundWindow(g_window);  // otherwise the menu does not close on an outside click
    const int choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, cursor.x, cursor.y, 0,
                                      g_window, nullptr);
    PostMessageW(g_window, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (choice == MENU_OPEN)
        Show(L"");
    else if (choice == MENU_AUTOSTART)
        SetAutostart(!autostart);
    else if (choice == MENU_RESCAN)
        RequestRescan();
    else if (choice == MENU_EXIT)
        DestroyWindow(g_window);
}

// ---------------------------------------------------------------- window

// Either shortcut opens the bar. Returns what to tell the user if another program holds one, else null.
const wchar_t *RegisterSearchHotkeys() {
    const bool space = RegisterHotKey(g_window, kHotkeySpace, MOD_ALT | MOD_NOREPEAT, VK_SPACE) != FALSE;
    const bool enter = RegisterHotKey(g_window, kHotkeyEnter, MOD_ALT | MOD_NOREPEAT, VK_RETURN) != FALSE;
    if (space && enter) return nullptr;
    if (space) return L"Alt+Enter e folosit de alt program. Alt+Space merge.";
    if (enter) return L"Alt+Space e folosit de alt program. Alt+Enter merge.";
    return L"Alt+Space și Alt+Enter sunt folosite de alt program.";
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == g_taskbarCreated && g_taskbarCreated) {  // Explorer (re)started
        AddTrayIcon();
        return 0;
    }
    switch (message) {
    case WM_HOTKEY:
        if (g_shown) Hide(true);
        else Show(L"");
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        if (g_shown && g_bitmap) Present(dc);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;

    case WM_CHAR:
        // A space cannot start a search: it is Space still held after Alt+Space was let go of.
        if (wParam >= 32 && wParam != 127 && g_shown && !(wParam == L' ' && g_query.empty())) Insert(std::wstring(1, static_cast<wchar_t>(wParam)));
        return 0;
    case WM_KEYDOWN:
        if (g_shown) KeyDown(wParam);
        return 0;
    case WM_SYSCHAR:
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_KEYMENU) return 0;  // releasing Alt must not open a menu
        break;

    case WM_MOUSEMOVE: {
        POINT pointer;
        GetCursorPos(&pointer);
        if (pointer.x == g_pointer.x && pointer.y == g_pointer.y) return 0;
        g_pointer = pointer;
        if (g_menu) {  // the selection stays put under an open menu
            const bool hot = OnMenu(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (hot != g_menuHot) {
                g_menuHot = hot;
                Render();
            }
            return 0;
        }
        const int row = RowAt(GET_Y_LPARAM(lParam));
        if (row >= 0 && row != g_selected) {
            g_selected = row;
            Layout();
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (g_menu) {  // a click beside the menu only closes it
            if (OnMenu(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)))
                RevealFromMenu();
            else
                CloseMenu();
            return 0;
        }
        const int row = ClickedAt(GET_Y_LPARAM(lParam));
        if (row >= 0) {
            g_selected = row;
            Open(Held(VK_CONTROL), true);
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        if (g_menu && OnMenu(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam))) {  // as in Windows menus, this picks it too
            RevealFromMenu();
            return 0;
        }
        const int row = ClickedAt(GET_Y_LPARAM(lParam));
        if (row >= 0)
            OpenMenu(row, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        else
            CloseMenu();
        return 0;
    }

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) Hide(false);  // a click elsewhere, Alt+Tab, the Windows key
        return 0;
    case WM_CLOSE:
        Hide(true);
        return 0;
    case WM_DISPLAYCHANGE:
        Hide(true);
        return 0;
    case WM_DPICHANGED:
        return 0;  // sizes are set from the monitor's dpi when shown

    case WM_TIMER:
        g_caretOn = !g_caretOn;
        Render();
        return 0;

    case WM_RESULTS: {
        // A highlight that was moved stays on the same item.
        // So does the row an open menu belongs to; if that one is gone, the menu goes too.
        const std::wstring kept = (g_selected > 0 || g_menu) && g_selected < static_cast<int>(g_results.size())
                                      ? g_results[g_selected].target
                                      : std::wstring();
        {
            std::lock_guard<std::mutex> held(g_searchLock);
            if (!g_shown || g_searchDone != g_generation.load() || g_searchDone == g_resultsFor) return 0;
            g_results = std::move(g_searchResults);
            g_resultsFor = g_searchDone;
        }
        g_nothing = g_results.empty();
        g_selected = 0;
        bool found = false;
        for (int i = 0; !kept.empty() && i < static_cast<int>(g_results.size()); i++)
            if (g_results[i].target == kept) {
                g_selected = i;
                found = true;
            }
        if (!found) g_menu = false;
        Layout();
        if (g_openWhenReady) {
            g_openWhenReady = false;
            Open(g_revealWhenReady, false, g_adminWhenReady);
        }
        return 0;
    }
    case WM_PICTURE:
        Render();
        return 0;
    case WM_NO_LOCATION:
        if (g_menu && wParam == g_menuSerial) {
            g_menuEmpty = true;
            Render();
        }
        return 0;
    case WM_INDEXED:
        if (g_shown && HasText() && !g_openWhenReady) StartSearch();
        return 0;

    case WM_TRAY:
        if (lParam == WM_LBUTTONUP)
            Show(L"");
        else if (lParam == WM_RBUTTONUP && !g_shown)
            ShowTrayMenu();
        return 0;

    case WM_COPYDATA: {
        const auto *data = reinterpret_cast<const COPYDATASTRUCT *>(lParam);
        if (data->dwData != kShowQuery) return FALSE;
        Show(std::wstring(static_cast<const wchar_t *>(data->lpData), data->cbData / sizeof(wchar_t)));
        return TRUE;
    }
    case WM_OPEN_REQUEST:  // the exe was started again: retry what may have failed at logon, and open
        AddTrayIcon();
        UnregisterHotKey(window, kHotkeySpace);
        UnregisterHotKey(window, kHotkeyEnter);
        if (const wchar_t *taken = RegisterSearchHotkeys()) Notify(taken);
        Show(L"");
        return 0;
    case WM_QUIT_REQUEST:
        DestroyWindow(window);
        return 0;

    case WM_DESTROY: {
        Hide(false);
        NOTIFYICONDATAW data = TrayData();
        Shell_NotifyIconW(NIM_DELETE, &data);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool CreateBar() {
    WNDCLASSEXW cls = {sizeof cls};
    cls.lpfnWndProc = WindowProc;
    cls.hInstance = g_instance;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hIcon = LoadIconW(g_instance, MAKEINTRESOURCEW(IDI_APP));
    cls.lpszClassName = kName;
    if (!RegisterClassExW(&cls)) return false;
    // Created once and kept hidden, so showing it later is immediate.
    g_window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED, kName, kName, WS_POPUP, 0, 0, 0, 0,
                               nullptr, nullptr, g_instance, nullptr);
    if (!g_window) return false;
    SetLayeredWindowAttributes(g_window, 0, 255, LWA_ALPHA);
    const BOOL yes = TRUE;
    const DWORD rounded = 2;
    const COLORREF border = RGB(74, 70, 74);
    DwmSetWindowAttribute(g_window, 20 /* dark mode */, &yes, sizeof yes);
    DwmSetWindowAttribute(g_window, 33 /* corner preference */, &rounded, sizeof rounded);
    DwmSetWindowAttribute(g_window, 34 /* border colour */, &border, sizeof border);
    DwmSetWindowAttribute(g_window, DWMWA_TRANSITIONS_FORCEDISABLED, &yes, sizeof yes);
    return true;
}

// The first opening would otherwise pay for fonts and surfaces, so go through it once, cloaked.
void WarmUp() {
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(g_window, DWMWA_CLOAK, &cloak, sizeof cloak);
    g_shown = true;
    g_query = L"a";
    g_caret = 1;
    g_results = {{Kind::Setting, L"a", L"a", L"a", 0}};
    SetWindowPos(g_window, nullptr, 0, 0, Px(kWidth), Px(Height()), SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOZORDER);
    Render();
    g_shown = false;
    ShowWindow(g_window, SW_HIDE);
    g_query.clear();
    g_results.clear();
    cloak = FALSE;
    DwmSetWindowAttribute(g_window, DWMWA_CLOAK, &cloak, sizeof cloak);
}

// Keep Windows from parking a background process on slow cores or behind a busy processor.
void PreferResponsiveness() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE throttling = {};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling);
}

// --query <text> <file>: search without a window and write what comes out. For checking the ranking.
int QueryToFile(const wchar_t *text, const wchar_t *path) {
    const ULONGLONG started = GetTickCount64();
    ScanNow();
    const ULONGLONG ready = GetTickCount64();
    LARGE_INTEGER before, after, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&before);
    const std::vector<Result> results = Search(text, nullptr, 0);
    QueryPerformanceCounter(&after);
    FILE *file = nullptr;
    if (_wfopen_s(&file, path, L"w, ccs=UTF-8") || !file) return 1;
    fwprintf(file, L"%s; ready in %llu ms; searched in %.1f ms\n", IndexStats().c_str(), ready - started,
             (after.QuadPart - before.QuadPart) * 1000.0 / frequency.QuadPart);
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    for (const Result &r : results) {
        // Whether the shell can resolve what Enter would open.
        const wchar_t *resolves = L"";
        if (r.kind != Kind::Calc && r.kind != Kind::Setting) {
            PIDLIST_ABSOLUTE item = nullptr;
            if (FAILED(SHParseDisplayName(r.target.c_str(), nullptr, &item, 0, nullptr))) resolves = L"  [NU SE DESCHIDE]";
            CoTaskMemFree(item);
        }
        fwprintf(file, L"%5d  %-9s %s  |  %s%s\n", r.score, KindName(r.kind), r.name.c_str(), r.target.c_str(), resolves);
    }
    fclose(file);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;
    const wchar_t *argument = __argc > 1 ? __wargv[1] : L"";

    if (wcscmp(argument, L"--install") == 0) return EnableAutostart() ? 0 : 1;
    if (wcscmp(argument, L"--uninstall") == 0) return DisableAutostart() ? 0 : 1;
    if (wcscmp(argument, L"--query") == 0) return __argc > 3 ? QueryToFile(__wargv[2], __wargv[3]) : 1;

    const bool quit = wcscmp(argument, L"--quit") == 0;
    const bool show = wcscmp(argument, L"--show") == 0 && __argc > 2;
    HANDLE single = CreateMutexW(nullptr, FALSE, L"Local\\RemeySearch.single");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        const HWND running = FindWindowW(kName, nullptr);
        if (!running) return 0;
        if (quit) {
            PostMessageW(running, WM_QUIT_REQUEST, 0, 0);
            return 0;
        }
        AllowSetForegroundWindow(ASFW_ANY);
        if (show) {
            COPYDATASTRUCT data = {kShowQuery, static_cast<DWORD>(wcslen(__wargv[2]) * sizeof(wchar_t)), __wargv[2]};
            SendMessageW(running, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data));
        } else {
            PostMessageW(running, WM_OPEN_REQUEST, 0, 0);
        }
        return 0;
    }
    if (quit) return 0;

    PreferResponsiveness();
    if (!InitDrawing() || !CreateBar()) return 1;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    StartPictures(g_window, WM_PICTURE);
    std::thread(SearchThread).detach();

    // The hotkey first: the tray call can stall while Explorer is still busy after logon.
    const wchar_t *taken = RegisterSearchHotkeys();
    const bool manual = wcscmp(argument, L"--startup") != 0;
    AddTrayIcon();
    if (taken)
        Notify(taken);
    else if (manual && !show)
        Notify(L"Pornit. Apasă Alt+Space sau Alt+Enter ca să cauți.");
    StartIndex(g_window, WM_INDEXED);
    RefreshAutostart(manual);
    WarmUp();
    if (show) Show(__wargv[2]);

    MSG message;
    for (;;) {
        if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) break;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        } else if (g_animating) {
            Animate();
            DwmFlush();  // one step per screen refresh
        } else {
            WaitMessage();
        }
    }
    if (single) CloseHandle(single);
    // The worker threads are still running; end here rather than tear down what they use.
    ExitProcess(0);
}

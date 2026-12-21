/* SPDX-License-Identifier: MIT */
/* DirectWrite performs Unicode bidi, script shaping, fallback and line breaking;
 * Direct2D rasterizes into a private WIC bitmap, independent of any GUI window. */
#include "android_text.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dwrite.h>
#include <dwrite_3.h>
#include <d2d1.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
struct Apartment {
    HRESULT hr;
    Apartment() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
    bool usable() const { return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE; }
};

bool utf16(const char *s, std::wstring &out)
{
    if (!s) return false;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n <= 0) return false;
    std::vector<wchar_t> b(static_cast<size_t>(n));
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, b.data(), n)) return false;
    out.assign(b.data(), static_cast<size_t>(n - 1));
    return true;
}

struct Layout {
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteFontCollection1> font_collection;
    ComPtr<IDWriteTextFormat> format;
    ComPtr<IDWriteTextLayout> layout;
};

/* A private font collection avoids installing or modifying system fonts. The
 * optional Windows 10 interface is queried at runtime, with system fallback. */
void private_font(const android_text_options *o, Layout &out)
{
    std::wstring path;
    if (o->font_file) {
        if (!utf16(o->font_file, path)) return;
    } else {
        std::vector<wchar_t> module(32768);
        DWORD n = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
        if (!n || n >= module.size()) return;
        path.assign(module.data(), n);
        size_t slash = path.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return;
        path.resize(slash + 1);
        path += L"fonts\\Roboto-Regular.ttf";
    }
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    ComPtr<IDWriteFactory5> factory5;
    ComPtr<IDWriteFontFile> fontfile;
    ComPtr<IDWriteFontSetBuilder1> builder;
    ComPtr<IDWriteFontSet> set;
    if (FAILED(out.factory.As(&factory5)) ||
        FAILED(factory5->CreateFontFileReference(path.c_str(), nullptr, &fontfile)) ||
        FAILED(factory5->CreateFontSetBuilder(&builder)) ||
        FAILED(builder->AddFontFile(fontfile.Get())) ||
        FAILED(builder->CreateFontSet(&set))) return;
    (void)factory5->CreateFontCollectionFromFontSet(set.Get(), &out.font_collection);
}

bool make_layout(const android_text_options *o, Layout &out)
{
    if (!o || !o->utf8 || !std::isfinite(o->font_px) || o->font_px <= 0 || o->font_px > 4096 ||
        !std::isfinite(o->max_width) || o->max_width <= 0 || o->max_width > 65536 ||
        !std::isfinite(o->max_height) || o->max_height <= 0 || o->max_height > 65536 || o->alignment > 2) return false;
    std::wstring text, family, locale;
    if (!utf16(o->utf8, text) || !utf16(o->font_family ? o->font_family : "Roboto", family) ||
        !utf16(o->locale ? o->locale : "en-US", locale) || text.size() > UINT32_MAX) return false;
    /* A single-line Android view does not create line breaks for explicit LF. */
    if (o->single_line) for (auto &ch : text) if (ch == L'\r' || ch == L'\n') ch = L' ';
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  reinterpret_cast<IUnknown **>(out.factory.GetAddressOf())))) return false;
    private_font(o, out);
    if (FAILED(out.factory->CreateTextFormat(family.c_str(), out.font_collection.Get(),
                o->bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                o->font_px, locale.c_str(), &out.format))) return false;
    if (FAILED(out.format->SetReadingDirection(o->rtl ? DWRITE_READING_DIRECTION_RIGHT_TO_LEFT : DWRITE_READING_DIRECTION_LEFT_TO_RIGHT)) ||
        FAILED(out.format->SetFlowDirection(DWRITE_FLOW_DIRECTION_TOP_TO_BOTTOM)) ||
        FAILED(out.format->SetWordWrapping(o->single_line ? DWRITE_WORD_WRAPPING_NO_WRAP : DWRITE_WORD_WRAPPING_WRAP)) ||
        FAILED(out.format->SetTextAlignment(o->alignment == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER :
                                            o->alignment == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING))) return false;
    return SUCCEEDED(out.factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                                  out.format.Get(), o->max_width, o->max_height, &out.layout));
}
}

extern "C" int android_text_measure(const android_text_options *o, android_text_metrics *m)
{
    if (!m) return 0;
    *m = {};
    try {
    Layout l;
    if (!make_layout(o, l)) return 0;
    DWRITE_TEXT_METRICS tm = {};
    if (FAILED(l.layout->GetMetrics(&tm))) return 0;
    UINT32 count = 0;
    HRESULT hr = l.layout->GetLineMetrics(nullptr, 0, &count);
    if (FAILED(hr) && hr != E_NOT_SUFFICIENT_BUFFER) return 0;
    std::vector<DWRITE_LINE_METRICS> lines(count);
    if (count && FAILED(l.layout->GetLineMetrics(lines.data(), count, &count))) return 0;
    m->width = tm.widthIncludingTrailingWhitespace; m->height = tm.height; m->line_count = count;
    if (count) { m->ascent = lines[0].baseline; m->descent = lines[0].height - lines[0].baseline; }
    return 1;
    } catch (...) { *m = {}; return 0; }
}

extern "C" int android_text_draw(const android_text_options *o, uint32_t *pixels,
                                   unsigned fw, unsigned fh, unsigned stride, int x, int y,
                                   unsigned width, unsigned height, uint32_t argb)
{
    if (!pixels || !fw || !fh || stride < fw || !width || !height || width > 16384 || height > 16384 ||
        static_cast<uint64_t>(width) * height > 16777216u) return 0;
    try {
    Apartment apartment;
    if (!apartment.usable()) return 0;
    Layout l;
    if (!make_layout(o, l)) return 0;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap)) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()))) return 0;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (FAILED(d2d->CreateWicBitmapRenderTarget(bitmap.Get(), props, &target)) ||
        FAILED(target->CreateSolidColorBrush(D2D1::ColorF(((argb>>16)&255u)/255.0f, ((argb>>8)&255u)/255.0f,
                                                          (argb&255u)/255.0f, (argb>>24)/255.0f), &brush))) return 0;
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0,0,0,0));
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    target->DrawTextLayout(D2D1::Point2F(0,0), l.layout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    if (FAILED(target->EndDraw())) return 0;
    std::vector<uint32_t> src(static_cast<size_t>(width) * height);
    if (FAILED(bitmap->CopyPixels(nullptr, width * 4u, width * height * 4u, reinterpret_cast<BYTE *>(src.data())))) return 0;
    for (unsigned sy=0; sy<height; ++sy) {
        int64_t dy=static_cast<int64_t>(y)+sy;
        if (dy<0 || dy>=fh) continue;
        for (unsigned sx=0; sx<width; ++sx) {
            int64_t dx=static_cast<int64_t>(x)+sx;
            if (dx<0 || dx>=fw) continue;
            uint32_t s=src[static_cast<size_t>(sy)*width+sx], a=s>>24;
            if (!a) continue;
            uint32_t &d=pixels[static_cast<size_t>(dy)*stride+static_cast<size_t>(dx)];
            unsigned inv=255u-a;
            unsigned da=(d>>24), dr=(d>>16)&255u, dg=(d>>8)&255u, db=d&255u;
            /* Render targets use premultiplied components; the emulator's opaque
             * framebuffer remains straight ARGB after this composition. */
            unsigned rr=((s>>16)&255u)+(dr*inv+127u)/255u;
            unsigned rg=((s>>8)&255u)+(dg*inv+127u)/255u;
            unsigned rb=(s&255u)+(db*inv+127u)/255u;
            d=(std::min(255u,a+(da*inv+127u)/255u)<<24) |
              (std::min(255u,rr)<<16) | (std::min(255u,rg)<<8) | std::min(255u,rb);
        }
    }
    return 1;
    } catch (...) { return 0; }
}

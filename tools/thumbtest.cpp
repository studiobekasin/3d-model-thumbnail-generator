// TotalThumbs test tool: renders thumbnails to PNG with exactly the same code the DLL uses.
//   thumbtest <file> <out.png> [size]
//   thumbtest --batch <list.txt> <outdir> [size]        (CSV timing report on stdout)
//   thumbtest --sheet <list.txt> <out.png> [cell] [cols] (contact sheet for eyeballing)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <thumbcache.h>
#include <cstdio>
#include <chrono>
#include <fstream>
#include <iostream>
#include "../src/thumbnailer.h"

#pragma comment(lib, "windowscodecs.lib")

struct FileSource : tt::Source {
    FILE* f = nullptr;
    uint64_t sz = 0;
    explicit FileSource(const std::wstring& path) {
        f = _wfopen(path.c_str(), L"rb");
        if (f) {
            _fseeki64(f, 0, SEEK_END);
            sz = (uint64_t)_ftelli64(f);
            _fseeki64(f, 0, SEEK_SET);
        }
    }
    ~FileSource() override {
        if (f) fclose(f);
    }
    size_t read(void* dst, size_t n) override { return f ? fread(dst, 1, n, f) : 0; }
    bool rewind() override { return f && _fseeki64(f, 0, SEEK_SET) == 0; }
    uint64_t size() override { return sz; }
};

static bool savePng(const std::wstring& path, const std::vector<uint32_t>& px, int w, int h) {
    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)))) return false;
    IWICStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    bool ok = false;
    if (SUCCEEDED(fac->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h))) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
            SUCCEEDED(fr->WritePixels(h, w * 4, (UINT)(px.size() * 4), (BYTE*)px.data())) && SUCCEEDED(fr->Commit()) &&
            SUCCEEDED(enc->Commit()))
            ok = true;
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    fac->Release();
    return ok;
}

static std::vector<std::wstring> readList(const std::wstring& listFile) {
    std::vector<std::wstring> out;
    FILE* f = _wfopen(listFile.c_str(), L"rb");
    if (!f) return out;
    std::string all;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) all.append(buf, n);
    fclose(f);
    size_t start = 0;
    if (all.size() >= 3 && (unsigned char)all[0] == 0xEF) start = 3;
    while (start < all.size()) {
        size_t e = all.find('\n', start);
        if (e == std::string::npos) e = all.size();
        std::string line = all.substr(start, e - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) {
            int wn = MultiByteToWideChar(CP_UTF8, 0, line.c_str(), (int)line.size(), nullptr, 0);
            std::wstring w(wn, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, line.c_str(), (int)line.size(), &w[0], wn);
            out.push_back(w);
        }
        start = e + 1;
    }
    return out;
}

static std::string narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static tt::ThumbResult renderFile(const std::wstring& path, int size, std::vector<uint32_t>& px, double& ms) {
    auto t0 = std::chrono::steady_clock::now();
    FileSource src(path);
    tt::ThumbResult r;
    if (!src.f) {
        r.error = "cannot open";
        px.assign((size_t)size * size, 0);
    } else {
        r = tt::MakeThumbnail(src, path, size, true, px);
    }
    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return r;
}

// Exercises the real DLL through COM exactly like Explorer does (no registration needed).
static int comTest(const std::wstring& dllPath, const std::wstring& file, const std::wstring& outPng, int size) {
    HMODULE h = LoadLibraryW(dllPath.c_str());
    if (!h) { printf("LoadLibrary failed: %lu\n", GetLastError()); return 3; }
    using GetCO = HRESULT(__stdcall*)(REFCLSID, REFIID, void**);
    auto getCO = (GetCO)GetProcAddress(h, "DllGetClassObject");
    if (!getCO) { printf("DllGetClassObject missing\n"); return 3; }
    const CLSID clsid = {0x7b3e1c52, 0x4d2a, 0x4f8b, {0x9c, 0x61, 0x2e, 0x5a, 0x7d, 0x0f, 0x3b, 0x19}};
    IClassFactory* cf = nullptr;
    HRESULT hr = getCO(clsid, IID_IClassFactory, (void**)&cf);
    if (FAILED(hr)) { printf("DllGetClassObject hr=0x%08lx\n", hr); return 3; }
    IInitializeWithStream* iws = nullptr;
    hr = cf->CreateInstance(nullptr, IID_PPV_ARGS(&iws));
    cf->Release();
    if (FAILED(hr)) { printf("CreateInstance hr=0x%08lx\n", hr); return 3; }
    IStream* st = nullptr;
    hr = SHCreateStreamOnFileEx(file.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, nullptr, &st);
    if (FAILED(hr)) { printf("open hr=0x%08lx\n", hr); return 3; }
    hr = iws->Initialize(st, STGM_READ);
    IThumbnailProvider* tp = nullptr;
    if (SUCCEEDED(hr)) hr = iws->QueryInterface(IID_PPV_ARGS(&tp));
    HBITMAP bmp = nullptr;
    WTS_ALPHATYPE at = WTSAT_UNKNOWN;
    auto t0 = std::chrono::steady_clock::now();
    if (SUCCEEDED(hr)) hr = tp->GetThumbnail((UINT)size, &bmp, &at);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    printf("GetThumbnail hr=0x%08lx alpha=%d bitmap=%s %.0f ms\n", hr, (int)at, bmp ? "yes" : "no", ms);
    int rc = 1;
    if (bmp) {
        BITMAP bm{};
        GetObject(bmp, sizeof(bm), &bm);
        std::vector<uint32_t> px((size_t)bm.bmWidth * bm.bmHeight);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = bm.bmWidth;
        bi.bmiHeader.biHeight = -bm.bmHeight;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HDC dc = GetDC(nullptr);
        GetDIBits(dc, bmp, 0, bm.bmHeight, px.data(), &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, dc);
        savePng(outPng, px, bm.bmWidth, bm.bmHeight);
        DeleteObject(bmp);
        rc = 0;
    }
    if (tp) tp->Release();
    iws->Release();
    st->Release();
    return rc;
}

// Asks the Windows shell for a thumbnail (registered handler + thumbnail cache), like Explorer.
static int shellTest(const std::wstring& file, const std::wstring& outPng, int size) {
    IShellItemImageFactory* f = nullptr;
    HRESULT hr = SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(&f));
    if (FAILED(hr)) { printf("item hr=0x%08lx\n", hr); return 3; }
    HBITMAP bmp = nullptr;
    auto t0 = std::chrono::steady_clock::now();
    hr = f->GetImage(SIZE{size, size}, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &bmp);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    f->Release();
    printf("shell thumbnail hr=0x%08lx %s %.0f ms\n", hr, bmp ? "OK" : "NONE", ms);
    if (!bmp) return 1;
    BITMAP bm{};
    GetObject(bmp, sizeof(bm), &bm);
    std::vector<uint32_t> px((size_t)bm.bmWidth * bm.bmHeight);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = bm.bmWidth;
    bi.bmiHeader.biHeight = -bm.bmHeight;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(nullptr);
    GetDIBits(dc, bmp, 0, bm.bmHeight, px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    savePng(outPng, px, bm.bmWidth, bm.bmHeight);
    DeleteObject(bmp);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    SetConsoleOutputCP(CP_UTF8);
    if (argc >= 4 && std::wstring(argv[1]) == L"--shell")
        return shellTest(argv[2], argv[3], argc >= 5 ? _wtoi(argv[4]) : 256);
    if (argc >= 5 && std::wstring(argv[1]) == L"--com")
        return comTest(argv[2], argv[3], argv[4], argc >= 6 ? _wtoi(argv[5]) : 256);
    if (argc >= 4 && std::wstring(argv[1]) == L"--batch") {
        int size = argc >= 5 ? _wtoi(argv[4]) : 256;
        auto files = readList(argv[2]);
        std::wstring outdir = argv[3];
        CreateDirectoryW(outdir.c_str(), nullptr);
        printf("ms,rendered,format,error,file\n");
        int i = 0;
        for (auto& f : files) {
            std::vector<uint32_t> px;
            double ms;
            auto r = renderFile(f, size, px, ms);
            wchar_t name[64];
            swprintf(name, 64, L"\\%04d.png", i++);
            savePng(outdir + name, px, size, size);
            printf("%.0f,%d,%s,%s,%s\n", ms, r.rendered ? 1 : 0, r.format.c_str(), r.error.c_str(), narrow(f).c_str());
            fflush(stdout);
        }
        return 0;
    }
    if (argc >= 4 && std::wstring(argv[1]) == L"--sheet") {
        int cell = argc >= 5 ? _wtoi(argv[4]) : 160;
        int cols = argc >= 6 ? _wtoi(argv[5]) : 8;
        auto files = readList(argv[2]);
        int rows = (int)((files.size() + cols - 1) / cols);
        int W = cols * cell, H = std::max(1, rows) * cell;
        std::vector<uint32_t> sheet((size_t)W * H, 0xFFFFFFFF);
        for (size_t i = 0; i < files.size(); i++) {
            std::vector<uint32_t> px;
            double ms;
            auto r = renderFile(files[i], cell, px, ms);
            printf("%.0f,%d,%s,%s,%s\n", ms, r.rendered ? 1 : 0, r.format.c_str(), r.error.c_str(), narrow(files[i]).c_str());
            fflush(stdout);
            int ox = (int)(i % cols) * cell, oy = (int)(i / cols) * cell;
            bool odd = ((i % cols) + (i / cols)) & 1;
            uint32_t bg = odd ? 0xFFF4F4F4 : 0xFFFFFFFF;
            for (int y = 0; y < cell; y++)
                for (int x = 0; x < cell; x++) {
                    uint32_t s = px[(size_t)y * cell + x];
                    double a = ((s >> 24) & 255) / 255.0;
                    auto ch = [&](int sh) { return (uint32_t)(((s >> sh) & 255) * a + ((bg >> sh) & 255) * (1 - a)); };
                    sheet[(size_t)(oy + y) * W + ox + x] = 0xFF000000 | (ch(16) << 16) | (ch(8) << 8) | ch(0);
                }
        }
        savePng(argv[3], sheet, W, H);
        return 0;
    }
    if (argc >= 3) {
        int size = argc >= 4 ? _wtoi(argv[3]) : 256;
        std::vector<uint32_t> px;
        double ms;
        auto r = renderFile(argv[1], size, px, ms);
        savePng(argv[2], px, size, size);
        printf("%.0f ms, rendered=%d, format=%s, error=%s\n", ms, r.rendered ? 1 : 0, r.format.c_str(), r.error.c_str());
        return r.rendered ? 0 : 2;
    }
    fprintf(stderr, "usage:\n  thumbtest <file> <out.png> [size]\n  thumbtest --batch <list.txt> <outdir> [size]\n  thumbtest --sheet <list.txt> <out.png> [cell] [cols]\n");
    return 1;
}

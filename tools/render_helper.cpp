// TotalThumbsRender.exe - out-of-process renderer for the item-initialized (.gltf) thumbnail provider.
// That provider has to run inside Explorer (Windows only isolates stream-initialized handlers), so it does
// no parsing itself: it starts this helper with the file path and reads the pixels back over a pipe.
// A malformed file can therefore only take down this short-lived process, never Explorer.
//
//   TotalThumbsRender.exe <size> <badge 0|1> <file>
//   stdout: "TTR1", int32 handled, int32 rendered, int32 size, then size*size uint32 pixels (0xAARRGGBB)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <fcntl.h>
#include <io.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include "thumbnailer.h"

namespace {

struct HandleSource : tt::Source {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit HandleSource(const std::wstring& path) {
        h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    }
    ~HandleSource() override {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
    size_t read(void* dst, size_t n) override {
        size_t total = 0;
        while (total < n) {
            DWORD chunk = (DWORD)std::min<size_t>(n - total, 1u << 30), got = 0;
            if (!ReadFile(h, (char*)dst + total, chunk, &got, nullptr) || got == 0) break;
            total += got;
        }
        return total;
    }
    bool rewind() override {
        LARGE_INTEGER z{};
        return SetFilePointerEx(h, z, nullptr, FILE_BEGIN) != FALSE;
    }
    uint64_t size() override {
        LARGE_INTEGER s{};
        return GetFileSizeEx(h, &s) ? (uint64_t)s.QuadPart : 0;
    }
};

bool writeAll(const void* p, size_t n) {
    return fwrite(p, 1, n, stdout) == n;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // never show crash / critical-error dialogs: the caller just times out or sees a broken pipe
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (argc != 4) return 2;
    int size = _wtoi(argv[1]);
    bool badge = _wtoi(argv[2]) != 0;
    std::wstring file = argv[3];
    if (size < 16 || size > 2560) return 2;
    _setmode(_fileno(stdout), _O_BINARY);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    HandleSource src(file);
    if (!src.ok()) return 3;
    std::vector<uint32_t> px;
    tt::ThumbResult r = tt::MakeThumbnail(src, file, size, badge, px, 20.0);
    if (px.size() != (size_t)size * size) return 4;
    int32_t hdr[3] = {r.handled ? 1 : 0, r.rendered ? 1 : 0, size};
    if (!writeAll("TTR1", 4) || !writeAll(hdr, sizeof hdr) || !writeAll(px.data(), px.size() * 4)) return 5;
    fflush(stdout);
    return 0;
}

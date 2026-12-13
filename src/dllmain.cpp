// TotalThumbs - Windows Explorer thumbnail provider (IThumbnailProvider + IInitializeWithStream).
// Runs out-of-process in Explorer's isolated thumbnail surrogate, so a bad file can never crash Explorer.
// The .gltf provider needs the file's folder (external .bin / textures), which only item initialization
// gives, and Windows does not isolate item-initialized handlers. That provider therefore runs inside
// Explorer but never parses anything itself: it hands the path to TotalThumbsRender.exe (a separate,
// killable, memory-capped process) and only copies the returned pixels.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <thumbcache.h>
#include <new>
#include <atomic>
#include <string>
#include <vector>
#include "thumbnailer.h"

// {7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B19}  stream-initialized provider (all formats)
static const CLSID CLSID_TotalThumbs = {0x7b3e1c52, 0x4d2a, 0x4f8b, {0x9c, 0x61, 0x2e, 0x5a, 0x7d, 0x0f, 0x3b, 0x19}};
static const wchar_t* kClsidStr = L"{7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B19}";
// {7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B1A}  item-initialized provider (.gltf: needs the folder for sibling .bin/.png files)
static const CLSID CLSID_TotalThumbsItem = {0x7b3e1c52, 0x4d2a, 0x4f8b, {0x9c, 0x61, 0x2e, 0x5a, 0x7d, 0x0f, 0x3b, 0x1a}};
static const wchar_t* kClsidItemStr = L"{7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B1A}";
static const wchar_t* kThumbHandlerKey = L"{e357fccd-a995-4576-b01f-234630154e96}";
static const wchar_t* kExts[] = {L".stl", L".obj", L".step", L".stp", L".fbx", L".fpx", L".3mf", L".glb", L".usdz"};
static const wchar_t* kItemExts[] = {L".gltf"};

static HINSTANCE g_hInst = nullptr;
static std::atomic<long> g_refs{0};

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

struct IStreamSource : tt::Source {
    IStream* s;
    explicit IStreamSource(IStream* st) : s(st) {}
    size_t read(void* dst, size_t n) override {
        size_t total = 0;
        while (total < n) {
            ULONG chunk = (ULONG)std::min<size_t>(n - total, 1u << 30);
            ULONG got = 0;
            HRESULT hr = s->Read((char*)dst + total, chunk, &got);
            if (FAILED(hr) || got == 0) break;
            total += got;
            if (got < chunk) break;
        }
        return total;
    }
    bool rewind() override {
        LARGE_INTEGER z{};
        return SUCCEEDED(s->Seek(z, STREAM_SEEK_SET, nullptr));
    }
    uint64_t size() override {
        STATSTG st{};
        if (SUCCEEDED(s->Stat(&st, STATFLAG_NONAME))) return st.cbSize.QuadPart;
        return 0;
    }
};

// If our handler had to be registered on a ProgID shared with other file types (e.g. a slicer's
// ProgID that also owns .3mf), files that are not ours are handed to the handler we replaced.
HRESULT delegateThumbnail(IStream* stream, const std::wstring& name, UINT cx, HBITMAP* phbmp, WTS_ALPHATYPE* pa) {
    size_t dot = name.find_last_of(L'.');
    size_t slash = name.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return E_FAIL;
    std::wstring ext = name.substr(dot);
    wchar_t progid[260];
    DWORD n = (DWORD)std::size(progid);
    if (FAILED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_PROGID, ext.c_str(), nullptr, progid, &n))) return E_FAIL;
    wchar_t clsidStr[64];
    DWORD sz = sizeof(clsidStr);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\TotalThumbs\\Chain", progid, RRF_RT_REG_SZ, nullptr, clsidStr, &sz) != ERROR_SUCCESS) {
        sz = sizeof(clsidStr);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\TotalThumbs\\Chain", progid, RRF_RT_REG_SZ, nullptr, clsidStr, &sz) != ERROR_SUCCESS)
            return E_FAIL;
    }
    CLSID other;
    if (FAILED(CLSIDFromString(clsidStr, &other)) || IsEqualCLSID(other, CLSID_TotalThumbs) || IsEqualCLSID(other, CLSID_TotalThumbsItem)) return E_FAIL;
    LARGE_INTEGER z{};
    stream->Seek(z, STREAM_SEEK_SET, nullptr);
    IInitializeWithStream* iws = nullptr;
    if (FAILED(CoCreateInstance(other, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&iws)))) return E_FAIL;
    HRESULT hr = iws->Initialize(stream, STGM_READ);
    if (SUCCEEDED(hr)) {
        IThumbnailProvider* tp = nullptr;
        hr = iws->QueryInterface(IID_PPV_ARGS(&tp));
        if (SUCCEEDED(hr)) {
            hr = tp->GetThumbnail(cx, phbmp, pa);
            tp->Release();
        }
    }
    iws->Release();
    return hr;
}

// Renders `file` in TotalThumbsRender.exe (next to this DLL). Returns false if the helper is missing,
// crashed, timed out or returned garbage.
bool renderViaHelper(const std::wstring& file, int size, bool badge, tt::ThumbResult& r, std::vector<uint32_t>& px) {
    wchar_t mod[MAX_PATH * 2];
    DWORD ml = GetModuleFileNameW(g_hInst, mod, (DWORD)std::size(mod));
    if (!ml || ml >= std::size(mod)) return false;
    std::wstring exe(mod, ml);
    size_t sl = exe.find_last_of(L"\\/");
    if (sl == std::wstring::npos) return false;
    exe = exe.substr(0, sl + 1) + L"TotalThumbsRender.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    if (file.find(L'"') != std::wstring::npos) return false;
    std::wstring cmd = L"\"" + exe + L"\" " + std::to_wstring(size) + L" " + (badge ? L"1" : L"0") + L" \"" + file + L"\"";

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    // inherit exactly one handle (the pipe's write end), nothing else from Explorer
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
    bool attrOk = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(HANDLE), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.lpAttributeList = attrOk ? attrs : nullptr;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS | (attrOk ? EXTENDED_STARTUPINFO_PRESENT : 0);
    BOOL started = CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);
    if (attrOk) DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    if (!started) {
        CloseHandle(rd);
        return false;
    }
    // the job kills the helper when we close it (timeout, or Explorer going away) and caps its memory
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        li.ProcessMemoryLimit = (SIZE_T)3 << 30;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        AssignProcessToJobObject(job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    const size_t expected = 16 + (size_t)size * size * 4;
    std::vector<uint8_t> buf;
    buf.reserve(expected);
    const ULONGLONG deadline = GetTickCount64() + 30000;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;  // helper exited, pipe drained
        if (avail) {
            size_t old = buf.size();
            DWORD want = (DWORD)std::min<size_t>(avail, expected + 1 - old), got = 0;
            buf.resize(old + want);
            if (!ReadFile(rd, buf.data() + old, want, &got, nullptr)) break;
            buf.resize(old + got);
            if (buf.size() > expected) break;
            continue;
        }
        if (GetTickCount64() > deadline) break;
        WaitForSingleObject(pi.hProcess, 15);
    }
    if (job) CloseHandle(job);  // kills the helper if it is still running
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);

    if (buf.size() != expected || memcmp(buf.data(), "TTR1", 4) != 0) return false;
    int32_t hdr[3];
    memcpy(hdr, buf.data() + 4, sizeof hdr);
    if (hdr[2] != size) return false;
    r.handled = hdr[0] != 0;
    r.rendered = hdr[1] != 0;
    px.resize((size_t)size * size);
    memcpy(px.data(), buf.data() + 16, px.size() * 4);
    return true;
}

bool showBadgeSetting() {
    DWORD v = 1, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\TotalThumbs", L"ShowBadge", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS)
        return v != 0;
    return true;
}

class ThumbProvider : public IThumbnailProvider, public IInitializeWithStream, public IInitializeWithItem {
public:
    explicit ThumbProvider(bool itemMode) : itemMode_(itemMode) { g_refs++; }

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        // Each CLSID exposes exactly one initialization interface so the shell picks the intended one.
        static const QITAB qitStream[] = {
            QITABENT(ThumbProvider, IInitializeWithStream),
            QITABENT(ThumbProvider, IThumbnailProvider),
            {nullptr, 0},
        };
        static const QITAB qitItem[] = {
            QITABENT(ThumbProvider, IInitializeWithItem),
            QITABENT(ThumbProvider, IThumbnailProvider),
            {nullptr, 0},
        };
        return QISearch(this, itemMode_ ? qitItem : qitStream, riid, ppv);
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return (ULONG)++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        long r = --ref_;
        if (r == 0) delete this;
        return (ULONG)r;
    }

    // IInitializeWithStream
    IFACEMETHODIMP Initialize(IStream* stream, DWORD) override {
        if (stream_ || item_) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        if (!stream) return E_INVALIDARG;
        stream_ = stream;
        stream_->AddRef();
        return S_OK;
    }

    // IInitializeWithItem
    IFACEMETHODIMP Initialize(IShellItem* item, DWORD) override {
        if (stream_ || item_) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        if (!item) return E_INVALIDARG;
        item_ = item;
        item_->AddRef();
        return S_OK;
    }

    // IThumbnailProvider
    IFACEMETHODIMP GetThumbnail(UINT cx, HBITMAP* phbmp, WTS_ALPHATYPE* pdwAlpha) override {
        if (!phbmp || !pdwAlpha) return E_POINTER;
        *phbmp = nullptr;
        *pdwAlpha = WTSAT_ARGB;
        int size = (int)std::clamp<UINT>(cx, 16, 2560);
        std::vector<uint32_t> px;
        tt::ThumbResult r;
        std::wstring name;
        if (item_ && !stream_) {
            // Item mode runs inside Explorer (not isolated): never parse here, render in the helper process.
            PWSTR path = nullptr;
            if (FAILED(item_->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) return E_FAIL;  // not a plain file
            name = path;
            CoTaskMemFree(path);
            if (!renderViaHelper(name, size, showBadgeSetting(), r, px)) return E_FAIL;
            if (!r.handled) return E_FAIL;
            return finish(r, px, size, name, cx, phbmp, pdwAlpha);
        }
        if (!stream_) return E_UNEXPECTED;
        STATSTG st{};
        if (name.empty() && SUCCEEDED(stream_->Stat(&st, STATFLAG_DEFAULT))) {
            if (st.pwcsName) {
                name = st.pwcsName;
                CoTaskMemFree(st.pwcsName);
            }
        }
        IStreamSource src(stream_);
        r = tt::MakeThumbnail(src, name, size, showBadgeSetting(), px);
        return finish(r, px, size, name, cx, phbmp, pdwAlpha);
    }

private:
    HRESULT finish(const tt::ThumbResult& r, const std::vector<uint32_t>& px, int size, const std::wstring& name, UINT cx, HBITMAP* phbmp,
                   WTS_ALPHATYPE* pdwAlpha) {
        if (!r.handled) {  // e.g. a C++ compiler .obj, or another format on a shared ProgID
            HRESULT hr = E_FAIL;
            if (!stream_) return E_FAIL;
            try {
                hr = delegateThumbnail(stream_, name, cx, phbmp, pdwAlpha);
            } catch (...) {
                hr = E_FAIL;
            }
            return hr;  // failure => Explorer keeps the normal icon
        }
        if (px.size() != (size_t)size * size) return E_FAIL;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = size;
        bmi.bmiHeader.biHeight = -size;  // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP hbmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!hbmp || !bits) return E_OUTOFMEMORY;
        std::memcpy(bits, px.data(), px.size() * 4);
        *phbmp = hbmp;
        *pdwAlpha = WTSAT_ARGB;
        return S_OK;
    }

    ~ThumbProvider() {
        if (stream_) stream_->Release();
        if (item_) item_->Release();
        g_refs--;
    }
    std::atomic<long> ref_{1};
    IStream* stream_ = nullptr;
    IShellItem* item_ = nullptr;
    bool itemMode_ = false;
};

class ClassFactory : public IClassFactory {
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        static const QITAB qit[] = {QITABENT(ClassFactory, IClassFactory), {nullptr, 0}};
        return QISearch(this, qit, riid, ppv);
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return (ULONG)++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        long r = --ref_;
        if (r == 0) delete this;
        return (ULONG)r;
    }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        ThumbProvider* p = new (std::nothrow) ThumbProvider(itemMode_);
        if (!p) return E_OUTOFMEMORY;
        HRESULT hr = p->QueryInterface(riid, ppv);
        p->Release();
        return hr;
    }
    IFACEMETHODIMP LockServer(BOOL lock) override {
        if (lock) g_refs++;
        else g_refs--;
        return S_OK;
    }
    explicit ClassFactory(bool itemMode) : itemMode_(itemMode) { g_refs++; }

private:
    ~ClassFactory() { g_refs--; }
    std::atomic<long> ref_{1};
    bool itemMode_ = false;
};

// ---------------------------------------------------------------- registration helpers
LONG setString(HKEY root, const std::wstring& path, const wchar_t* name, const std::wstring& value) {
    HKEY k;
    LONG r = RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r;
}

LONG setDwordNoRedirect(HKEY root, const std::wstring& path, const wchar_t* name, DWORD value) {
    HKEY k;
    LONG r = RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&value, sizeof(value));
    RegCloseKey(k);
    return r;
}

LONG setStringNoRedirect(HKEY root, const std::wstring& path, const wchar_t* name, const std::wstring& value) {
    HKEY k;
    LONG r = RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r;
}

std::wstring readString(HKEY root, const std::wstring& path, const wchar_t* name) {
    wchar_t buf[512];
    DWORD sz = sizeof(buf);
    if (RegGetValueW(root, path.c_str(), name, RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) return buf;
    return {};
}

HRESULT registerAll(HKEY root, bool install) {
    const std::wstring classes = L"Software\\Classes\\";
    wchar_t path[MAX_PATH * 2];
    if (!GetModuleFileNameW(g_hInst, path, (DWORD)std::size(path))) return HRESULT_FROM_WIN32(GetLastError());
    struct Reg {
        const wchar_t* clsid;
        const wchar_t* title;
        const wchar_t* const* exts;
        size_t n;
        bool inExplorer;  // item-initialized handlers can't be isolated (rendering goes to TotalThumbsRender.exe)
    };
    const Reg regs[] = {
        {kClsidStr, L"TotalThumbs 3D Thumbnail Provider", kExts, std::size(kExts), false},
        {kClsidItemStr, L"TotalThumbs 3D Thumbnail Provider (glTF)", kItemExts, std::size(kItemExts), true},
    };
    const std::wstring approved = L"Software\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved";
    for (const Reg& rg : regs) {
        const std::wstring clsidKey = classes + L"CLSID\\" + rg.clsid;
        if (install) {
            // CLSID (this DLL's bitness view: 32-bit regsvr32 lands in WOW6432Node automatically)
            LONG r = setStringNoRedirect(root, clsidKey, nullptr, rg.title);
            if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
            setStringNoRedirect(root, clsidKey + L"\\InprocServer32", nullptr, path);
            setStringNoRedirect(root, clsidKey + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
            if (rg.inExplorer) setDwordNoRedirect(root, clsidKey, L"DisableProcessIsolation", 1);
            for (size_t i = 0; i < rg.n; i++) {
                std::wstring e = rg.exts[i];
                setString(root, classes + e + L"\\ShellEx\\" + kThumbHandlerKey, nullptr, rg.clsid);
                setString(root, classes + L"SystemFileAssociations\\" + e + L"\\ShellEx\\" + kThumbHandlerKey, nullptr, rg.clsid);
            }
            if (root == HKEY_LOCAL_MACHINE) setString(root, approved, rg.clsid, rg.title);
        } else {
            RegDeleteTreeW(root, clsidKey.c_str());
            for (size_t i = 0; i < rg.n; i++) {
                std::wstring e = rg.exts[i];
                std::wstring k1 = classes + e + L"\\ShellEx\\" + kThumbHandlerKey;
                std::wstring k2 = classes + L"SystemFileAssociations\\" + e + L"\\ShellEx\\" + kThumbHandlerKey;
                for (const std::wstring& k : {k1, k2})
                    if (_wcsicmp(readString(root, k, nullptr).c_str(), rg.clsid) == 0) RegDeleteTreeW(root, k.c_str());
            }
            if (root == HKEY_LOCAL_MACHINE) {
                HKEY k;
                if (RegOpenKeyExW(root, approved.c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
                    RegDeleteValueW(k, rg.clsid);
                    RegCloseKey(k);
                }
            }
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}

}  // namespace

// ---------------------------------------------------------------- exports
BOOL APIENTRY DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    bool item = IsEqualCLSID(clsid, CLSID_TotalThumbsItem) != FALSE;
    if (!item && !IsEqualCLSID(clsid, CLSID_TotalThumbs)) return CLASS_E_CLASSNOTAVAILABLE;
    ClassFactory* f = new (std::nothrow) ClassFactory(item);
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

STDAPI DllCanUnloadNow() { return g_refs.load() == 0 ? S_OK : S_FALSE; }

// regsvr32 (elevated) -> machine-wide; non-elevated -> current user
STDAPI DllRegisterServer() {
    HRESULT hr = registerAll(HKEY_LOCAL_MACHINE, true);
    if (FAILED(hr)) hr = registerAll(HKEY_CURRENT_USER, true);
    return hr;
}

STDAPI DllUnregisterServer() {
    registerAll(HKEY_LOCAL_MACHINE, false);
    registerAll(HKEY_CURRENT_USER, false);
    return S_OK;
}

// regsvr32 /n /i:user TotalThumbs.dll  -> per-user registration without admin rights
STDAPI DllInstall(BOOL install, LPCWSTR cmdLine) {
    bool user = cmdLine && _wcsicmp(cmdLine, L"user") == 0;
    HKEY root = user ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
    return registerAll(root, install != FALSE);
}

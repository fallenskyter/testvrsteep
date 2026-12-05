// SteepVR Probe v0.5 - research tool, NOT a VR mod yet.
// dinput8.dll proxy. Stages (steepvr_probe.ini next to the DLL, [probe] stage=N):
//   0 = pure proxy   1 = + log line   2 = + helper thread   3 = + Present hook (frametimes)
//   4 = + constant-buffer capture: press hotkey (default F9) in-game; for 2 frames the probe
//       scans data written to D3D11 constant buffers for projection / view-like matrices
//       and dumps candidates to the log. Read-only: never modifies game data.
// Remove by deleting dinput8.dll from the game folder.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <vector>
#include <algorithm>

static HMODULE g_self = nullptr;
static FILE*   g_log  = nullptr;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list a; va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

static bool g_enabled = false;
static int  g_stage = -1;
static int  g_hotkey = 0x78;   // VK_F9
static DWORD WINAPI InitThread(LPVOID);

static void EnsureInit() {
    if (g_stage >= 0 || !g_enabled) return;
    char dir[MAX_PATH];
    GetModuleFileNameA(g_self, dir, MAX_PATH);
    char* slash = strrchr(dir, '\\');
    if (slash) *(slash + 1) = 0;
    char ini[MAX_PATH], logp[MAX_PATH];
    strcpy_s(ini, dir);  strcat_s(ini, "steepvr_probe.ini");
    strcpy_s(logp, dir); strcat_s(logp, "steepvr_probe.log");
    g_stage  = (int)GetPrivateProfileIntA("probe", "stage", 1, ini);
    g_hotkey = (int)GetPrivateProfileIntA("probe", "hotkey", 0x78, ini);
    if (g_stage >= 1) {
        fopen_s(&g_log, logp, "w");
        Log("SteepVR Probe v0.5, stage %d, capture hotkey VK=0x%x: proxy loaded", g_stage, g_hotkey);
    }
    if (g_stage >= 2) CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
}

// ---- dinput8 proxy ----
typedef HRESULT (WINAPI *DI8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(
    HINSTANCE inst, DWORD ver, REFIID riid, LPVOID* out, LPUNKNOWN outer) {
    static DI8Create_t real = nullptr;
    EnsureInit();
    if (!real) {
        char sys[MAX_PATH];
        GetSystemDirectoryA(sys, MAX_PATH);
        strcat_s(sys, "\\dinput8.dll");
        HMODULE m = LoadLibraryA(sys);
        if (m) real = (DI8Create_t)GetProcAddress(m, "DirectInput8Create");
    }
    return real ? real(inst, ver, riid, out, outer) : E_FAIL;
}

// ================= capture machinery (stage 4) =================
static SRWLOCK g_lock = SRWLOCK_INIT;
static volatile LONG g_cap = 0;
static int  g_capFrames = 0;
static LONG g_nMap = 0, g_nUnmap = 0, g_nUpd = 0;
static volatile LONG g_tMap = 0, g_tUnmap = 0, g_tUpd = 0;   // always-on totals
static void** g_dummyCv = nullptr;

struct CbRec   { void* res; UINT bytes; int writes; int nf; float f[48]; };
struct MatHit  { void* res; UINT off; int type; int count; float m[16]; };
struct Pending { ID3D11DeviceContext* ctx; ID3D11Resource* res; void* data; };
static std::vector<CbRec>   g_cb;
static std::vector<MatHit>  g_hits;
static std::vector<Pending> g_pending;

static bool Near(float a, float b, float t) { return fabsf(a - b) <= t; }

// 1 = projection (w in m[11]), 2 = projection (w in m[14]),
// 3 = rotation+translation in last row (m12..14), 4 = rotation+translation in last column (m3,m7,m11)
static int Classify(const float* m) {
    for (int i = 0; i < 16; i++) if (!std::isfinite(m[i])) return 0;
    float a = m[0], b = m[5];
    if (a > 0.1f && a < 20.f && b > 0.1f && b < 20.f) {
        float r = b / a;
        if (r > 1.2f && r < 2.4f && fabsf(m[15]) < 1e-3f &&
            fabsf(m[1]) < 1e-4f && fabsf(m[4]) < 1e-4f && fabsf(m[3]) < 1e-4f &&
            fabsf(m[7]) < 1e-4f && fabsf(m[12]) < 1e-4f && fabsf(m[13]) < 1e-4f) {
            if (Near(fabsf(m[11]), 1.f, 0.01f)) return 1;
            if (Near(fabsf(m[14]), 1.f, 0.01f)) return 2;
        }
    }
    auto dot = [&](int i, int j) { return m[i] * m[j] + m[i + 1] * m[j + 1] + m[i + 2] * m[j + 2]; };
    if (Near(dot(0, 0), 1.f, 0.02f) && Near(dot(4, 4), 1.f, 0.02f) && Near(dot(8, 8), 1.f, 0.02f) &&
        fabsf(dot(0, 4)) < 0.02f && fabsf(dot(0, 8)) < 0.02f && fabsf(dot(4, 8)) < 0.02f &&
        Near(m[15], 1.f, 0.001f)) {
        if (fabsf(m[3]) < 1e-4f && fabsf(m[7]) < 1e-4f && fabsf(m[11]) < 1e-4f) {
            if (fabsf(m[12]) + fabsf(m[13]) + fabsf(m[14]) < 1e-6f) return 0;   // identity-like
            return 3;
        }
        if (fabsf(m[12]) < 1e-4f && fabsf(m[13]) < 1e-4f && fabsf(m[14]) < 1e-4f) {
            if (fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]) < 1e-6f) return 0;
            return 4;
        }
    }
    return 0;
}

static void OnCBWrite(void* res, const char* data, UINT bytes) {
    AcquireSRWLockExclusive(&g_lock);
    CbRec* rec = nullptr;
    for (auto& r : g_cb) if (r.res == res && r.bytes == bytes) { rec = &r; break; }
    if (!rec && g_cb.size() < 600) {
        CbRec n = {}; n.res = res; n.bytes = bytes;
        n.nf = (int)std::min<UINT>(bytes / 4, 48);
        memcpy(n.f, data, (size_t)n.nf * 4);       // first write only
        g_cb.push_back(n);
        rec = &g_cb.back();
    }
    if (rec) rec->writes++;
    for (UINT off = 0; off + 64 <= bytes; off += 16) {
        const float* m = (const float*)(data + off);
        int t = Classify(m);
        if (!t) continue;
        MatHit* h = nullptr;
        for (auto& x : g_hits) if (x.res == res && x.off == off && x.type == t) { h = &x; break; }
        if (!h && g_hits.size() < 3000) {
            MatHit n = {}; n.res = res; n.off = off; n.type = t;
            memcpy(n.m, m, 64);
            g_hits.push_back(n);
            h = &g_hits.back();
        }
        if (h) h->count++;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

static bool SafeCopy(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool IsCB(ID3D11Resource* r, UINT* bytes) {
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC d;
    ((ID3D11Buffer*)r)->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return false;
    *bytes = d.ByteWidth;
    return true;
}

static void ScanResource(ID3D11Resource* r, const void* data, UINT bytes) {
    if (bytes > 65536) bytes = 65536;
    std::vector<char> tmp(bytes);
    if (SafeCopy(tmp.data(), data, bytes)) OnCBWrite(r, tmp.data(), bytes);
}

typedef HRESULT (STDMETHODCALLTYPE *Map_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
typedef void (STDMETHODCALLTYPE *Unmap_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
typedef void (STDMETHODCALLTYPE *UpdSub_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
static Map_t oMap = nullptr;
static Unmap_t oUnmap = nullptr;
static UpdSub_t oUpd = nullptr;

static HRESULT STDMETHODCALLTYPE HkMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT s, D3D11_MAP t, UINT f, D3D11_MAPPED_SUBRESOURCE* o) {
    InterlockedIncrement(&g_tMap);
    HRESULT hr = oMap(c, r, s, t, f, o);
    if (g_cap) {
        InterlockedIncrement(&g_nMap);
        if (SUCCEEDED(hr) && o && o->pData && t != D3D11_MAP_READ) {
            AcquireSRWLockExclusive(&g_lock);
            if (g_pending.size() < 4096) g_pending.push_back({ c, r, o->pData });
            ReleaseSRWLockExclusive(&g_lock);
        }
    }
    return hr;
}

static void STDMETHODCALLTYPE HkUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT s) {
    InterlockedIncrement(&g_tUnmap);
    if (g_cap) {
        InterlockedIncrement(&g_nUnmap);
        void* data = nullptr;
        AcquireSRWLockExclusive(&g_lock);
        for (size_t i = g_pending.size(); i-- > 0;) {
            if (g_pending[i].ctx == c && g_pending[i].res == r) {
                data = g_pending[i].data;
                g_pending.erase(g_pending.begin() + (ptrdiff_t)i);
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
        UINT bytes = 0;
        if (data && IsCB(r, &bytes)) ScanResource(r, data, bytes);
    }
    oUnmap(c, r, s);
}

static void STDMETHODCALLTYPE HkUpd(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src, UINT rp, UINT dp) {
    InterlockedIncrement(&g_tUpd);
    if (g_cap) {
        InterlockedIncrement(&g_nUpd);
        UINT bytes = 0;
        if (src && IsCB(r, &bytes)) {
            if (box && box->right > box->left) bytes = std::min<UINT>(bytes, box->right - box->left);
            ScanResource(r, src, bytes);
        }
    }
    oUpd(c, r, sub, box, src, rp, dp);
}

static void FmtFloats(char* out, size_t n, const float* f, int cnt) {
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < cnt && used + 16 < n; i++)
        used += (size_t)snprintf(out + used, n - used, "%.4g ", f[i]);
}

static void Dump() {
    AcquireSRWLockExclusive(&g_lock);
    Log("=== CAPTURE DUMP === calls seen: Map=%ld Unmap=%ld UpdateSubresource=%ld | constant buffers written: %zu | matrix-like hits: %zu",
        g_nMap, g_nUnmap, g_nUpd, g_cb.size(), g_hits.size());
    char buf[1024];
    int manyRot = 0;
    for (auto& h : g_hits) {
        FmtFloats(buf, sizeof(buf), h.m, 16);
        if (h.type == 1 || h.type == 2) {
            float b = h.m[5];
            Log("PROJ type%d buf=%p off=%u count=%d aspect=%.4f vfov=%.2f deg | %s",
                h.type, h.res, h.off, h.count, h.m[5] / h.m[0], 2.0 * atan(1.0 / b) * 57.29578, buf);
        }
    }
    for (auto& h : g_hits) {
        if (h.type != 3 && h.type != 4) continue;
        if (h.count > 8) { manyRot++; continue; }
        FmtFloats(buf, sizeof(buf), h.m, 16);
        Log("ROT  type%d buf=%p off=%u count=%d | %s", h.type, h.res, h.off, h.count, buf);
    }
    Log("(rotation-like matrices written more than 8 times, probably per-object, not listed: %d)", manyRot);
    int listed = 0;
    for (auto& r : g_cb) {
        if (r.writes > 8 || listed >= 80) continue;
        FmtFloats(buf, sizeof(buf), r.f, r.nf);
        Log("CB buf=%p bytes=%u writes=%d first=[%s]", r.res, r.bytes, r.writes, buf);
        listed++;
    }
    Log("=== END DUMP ===");
    ReleaseSRWLockExclusive(&g_lock);
}

template <class T>
static void PatchVtbl(void** vtbl, int idx, T hook, T* orig) {
    DWORD old;
    VirtualProtect(&vtbl[idx], sizeof(void*), PAGE_READWRITE, &old);
    *orig = (T)vtbl[idx];
    vtbl[idx] = (void*)hook;
    VirtualProtect(&vtbl[idx], sizeof(void*), old, &old);
}

static void HookRealContext(IDXGISwapChain* sc) {
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev))) { Log("HookRealContext: GetDevice failed"); return; }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (ctx) {
        void** cv = *(void***)ctx;   // ID3D11DeviceContext: Map = 14, Unmap = 15, UpdateSubresource = 48
        Log("real context vtable %p | dummy WARP context vtable %p | %s",
            (void*)cv, (void*)g_dummyCv, cv == g_dummyCv ? "SAME" : "DIFFERENT");
        PatchVtbl(cv, 14, HkMap,   &oMap);
        PatchVtbl(cv, 15, HkUnmap, &oUnmap);
        PatchVtbl(cv, 48, HkUpd,   &oUpd);
        Log("Map/Unmap/UpdateSubresource hooked on the REAL immediate context (capture armed, press hotkey in-game)");
        ctx->Release();
    }
    dev->Release();
}

// ================= Present hook =================
typedef HRESULT (STDMETHODCALLTYPE *Present_t)(IDXGISwapChain*, UINT, UINT);
static Present_t oPresent = nullptr;
static std::vector<double> g_ft;

static void Report() {
    std::vector<double> s = g_ft;
    std::sort(s.begin(), s.end());
    double sum = 0; for (double v : s) sum += v;
    double avg = sum / (double)s.size();
    double p99 = s[(size_t)((double)s.size() * 0.99)];
    Log("[%zu frames] avg %.2f ms (%.1f FPS) | 1%% low %.2f ms (%.1f FPS) | max %.2f ms",
        s.size(), avg, 1000.0 / avg, p99, 1000.0 / p99, s.back());
    g_ft.clear();
    if (g_stage >= 4) {
        Log("  ctx calls per frame: Map %.1f | Unmap %.1f | UpdateSubresource %.1f",
            (double)InterlockedExchange(&g_tMap, 0) / (double)s.size(),
            (double)InterlockedExchange(&g_tUnmap, 0) / (double)s.size(),
            (double)InterlockedExchange(&g_tUpd, 0) / (double)s.size());
    }
}

static void DescribeOnce(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d;
    if (SUCCEEDED(sc->GetDesc(&d)))
        Log("SwapChain: %ux%u fmt=%d buffers=%u windowed=%d effect=%d msaa=%u",
            d.BufferDesc.Width, d.BufferDesc.Height, (int)d.BufferDesc.Format,
            d.BufferCount, d.Windowed, (int)d.SwapEffect, d.SampleDesc.Count);
    ID3D11Device* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev))) {
        Log("Device feature level: 0x%x", (unsigned)dev->GetFeatureLevel());
        IDXGIDevice* dd = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd))) {
            IDXGIAdapter* ad = nullptr;
            if (SUCCEEDED(dd->GetAdapter(&ad))) {
                DXGI_ADAPTER_DESC desc;
                if (SUCCEEDED(ad->GetDesc(&desc)))
                    Log("Game adapter: %ls | VRAM %zu MB", desc.Description, (size_t)(desc.DedicatedVideoMemory >> 20));
                ad->Release();
            }
            dd->Release();
        }
        dev->Release();
    }
}

static HRESULT STDMETHODCALLTYPE HkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    static IDXGISwapChain* mainSc = nullptr;
    static LARGE_INTEGER freq = {}, last = {};
    static bool keyPrev = false;
    if (!mainSc) {
        mainSc = sc;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&last);
        Log("First Present, swapchain %p", (void*)sc);
        DescribeOnce(sc);
        if (g_stage >= 4) HookRealContext(sc);
    } else if (sc == mainSc) {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        g_ft.push_back((double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart);
        last = now;
        if (g_ft.size() >= 600) Report();
        if (g_stage >= 4) {
            bool down = (GetAsyncKeyState(g_hotkey) & 0x8000) != 0;
            if (down && !keyPrev && !g_cap) {
                AcquireSRWLockExclusive(&g_lock);
                g_cb.clear(); g_hits.clear(); g_pending.clear();
                g_nMap = g_nUnmap = g_nUpd = 0;
                ReleaseSRWLockExclusive(&g_lock);
                g_capFrames = 2;
                g_cap = 1;
                Log("capture started");
            } else if (g_cap && --g_capFrames <= 0) {
                g_cap = 0;
                Dump();
            }
            keyPrev = down;
        }
    }
    return oPresent(sc, sync, flags);
}

static DWORD WINAPI InitThread(LPVOID) {
    Log("thread: started");
    if (g_stage < 3) {
        Sleep(10000);
        Log("thread: alive after 10 s (stage %d, no D3D touched)", g_stage);
        return 0;
    }
    while (!GetModuleHandleA("d3d11.dll") || !GetModuleHandleA("dxgi.dll")) Sleep(200);
    Log("step 1: d3d11 + dxgi loaded, waiting 10 s");
    Sleep(10000);

    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = g_self;
    wc.lpszClassName = "SteepVRProbeWnd";
    RegisterClassA(&wc);
    HWND hw = CreateWindowA(wc.lpszClassName, "", WS_OVERLAPPED, 0, 0, 100, 100, nullptr, nullptr, g_self, nullptr);
    Log("step 2: dummy window %p", (void*)hw);

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 100;
    sd.BufferDesc.Height = 100;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hw;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
    Log("step 3: WARP dummy device hr=0x%08x", (unsigned)hr);
    if (FAILED(hr)) return 0;

    void** scv = *(void***)sc;     // IDXGISwapChain: Present = 8
    PatchVtbl(scv, 8, HkPresent, &oPresent);
    Log("step 4: Present hooked (orig %p)", (void*)oPresent);

    g_dummyCv = *(void***)ctx;

    ctx->Release(); dev->Release(); sc->Release();
    DestroyWindow(hw);
    Log("step 5: dummy objects released, waiting for game Present");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        char exe[MAX_PATH];
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        const char* name = strrchr(exe, '\\');
        name = name ? name + 1 : exe;
        g_self = h;
        g_enabled = (_stricmp(name, "Steep.exe") == 0);
    }
    return TRUE;
}

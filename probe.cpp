// SteepVR Probe v0.1 - research tool, NOT a VR mod yet.
// Loads as a dinput8.dll proxy, hooks D3D11 Present + draw calls via shared vtables,
// and writes steepvr_probe.log next to the DLL: adapter, swapchain, frametimes, draw counts.
// Remove by deleting dinput8.dll from the game folder. Nothing else is modified.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <vector>
#include <algorithm>

static HMODULE g_self = nullptr;
static FILE*   g_log  = nullptr;
static volatile LONG g_draws = 0;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list a; va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

// ---- dinput8 proxy: forward to the real system DLL ----
typedef HRESULT (WINAPI *DI8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(
    HINSTANCE inst, DWORD ver, REFIID riid, LPVOID* out, LPUNKNOWN outer) {
    static DI8Create_t real = nullptr;
    if (!real) {
        char sys[MAX_PATH];
        GetSystemDirectoryA(sys, MAX_PATH);
        strcat_s(sys, "\\dinput8.dll");
        HMODULE m = LoadLibraryA(sys);
        if (m) real = (DI8Create_t)GetProcAddress(m, "DirectInput8Create");
    }
    return real ? real(inst, ver, riid, out, outer) : E_FAIL;
}

// ---- hook types ----
typedef HRESULT (STDMETHODCALLTYPE *Present_t)(IDXGISwapChain*, UINT, UINT);
typedef void (STDMETHODCALLTYPE *DrawIdx_t)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void (STDMETHODCALLTYPE *Draw_t)(ID3D11DeviceContext*, UINT, UINT);
typedef void (STDMETHODCALLTYPE *DrawIdxInst_t)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
typedef void (STDMETHODCALLTYPE *DrawInst_t)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);

static Present_t    oPresent = nullptr;
static DrawIdx_t    oDrawIdx = nullptr;
static Draw_t       oDraw = nullptr;
static DrawIdxInst_t oDrawIdxInst = nullptr;
static DrawInst_t   oDrawInst = nullptr;

static void STDMETHODCALLTYPE HkDrawIdx(ID3D11DeviceContext* c, UINT a, UINT b, INT d) {
    InterlockedIncrement(&g_draws); oDrawIdx(c, a, b, d);
}
static void STDMETHODCALLTYPE HkDraw(ID3D11DeviceContext* c, UINT a, UINT b) {
    InterlockedIncrement(&g_draws); oDraw(c, a, b);
}
static void STDMETHODCALLTYPE HkDrawIdxInst(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) {
    InterlockedIncrement(&g_draws); oDrawIdxInst(c, a, b, d, e, f);
}
static void STDMETHODCALLTYPE HkDrawInst(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    InterlockedIncrement(&g_draws); oDrawInst(c, a, b, d, e);
}

static std::vector<double> g_ft;
static double g_drawSum = 0;

static void Report() {
    std::vector<double> s = g_ft;
    std::sort(s.begin(), s.end());
    double sum = 0; for (double v : s) sum += v;
    double avg = sum / s.size();
    double p99 = s[(size_t)(s.size() * 0.99)];
    Log("[%zu frames] avg %.2f ms (%.1f FPS) | 1%% low %.2f ms (%.1f FPS) | max %.2f ms | draws/frame %.0f",
        s.size(), avg, 1000.0 / avg, p99, 1000.0 / p99, s.back(), g_drawSum / s.size());
    g_ft.clear(); g_drawSum = 0;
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
    if (!mainSc) {
        mainSc = sc;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&last);
        Log("First Present, swapchain %p", (void*)sc);
        DescribeOnce(sc);
    } else if (sc == mainSc) {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        g_ft.push_back((double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart);
        last = now;
        g_drawSum += (double)InterlockedExchange(&g_draws, 0);
        if (g_ft.size() >= 600) Report();
    }
    return oPresent(sc, sync, flags);
}

template <class T>
static void PatchVtbl(void** vtbl, int idx, T hook, T* orig) {
    DWORD old;
    VirtualProtect(&vtbl[idx], sizeof(void*), PAGE_READWRITE, &old);
    *orig = (T)vtbl[idx];
    vtbl[idx] = (void*)hook;
    VirtualProtect(&vtbl[idx], sizeof(void*), old, &old);
}

static DWORD WINAPI InitThread(LPVOID) {
    char path[MAX_PATH];
    GetModuleFileNameA(g_self, path, MAX_PATH);
    char* slash = strrchr(path, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(path, "steepvr_probe.log");
    fopen_s(&g_log, path, "w");
    Log("SteepVR Probe v0.1 started");

    while (!GetModuleHandleA("d3d11.dll") || !GetModuleHandleA("dxgi.dll")) Sleep(100);

    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = g_self;
    wc.lpszClassName = "SteepVRProbeWnd";
    RegisterClassA(&wc);
    HWND hw = CreateWindowA(wc.lpszClassName, "", WS_OVERLAPPED, 0, 0, 100, 100, nullptr, nullptr, g_self, nullptr);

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
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
    if (FAILED(hr)) { Log("Dummy device creation FAILED hr=0x%08x", (unsigned)hr); return 0; }

    void** scv = *(void***)sc;     // IDXGISwapChain: Present = 8
    void** cv  = *(void***)ctx;    // ID3D11DeviceContext: DrawIndexed=12, Draw=13, DrawIndexedInstanced=20, DrawInstanced=21
    PatchVtbl(scv, 8,  HkPresent,     &oPresent);
    PatchVtbl(cv,  12, HkDrawIdx,     &oDrawIdx);
    PatchVtbl(cv,  13, HkDraw,        &oDraw);
    PatchVtbl(cv,  20, HkDrawIdxInst, &oDrawIdxInst);
    PatchVtbl(cv,  21, HkDrawInst,    &oDrawInst);
    Log("Hooks installed (Present + 4 draw calls)");

    ctx->Release(); dev->Release(); sc->Release();
    DestroyWindow(hw);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
    }
    return TRUE;
}

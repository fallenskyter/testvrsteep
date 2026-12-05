// SteepVR Probe v0.3 - research tool, NOT a VR mod yet.
// dinput8.dll proxy. Hooks only IDXGISwapChain::Present (via shared vtable) and logs
// frametimes + adapter/swapchain info to steepvr_probe.log next to the DLL.
// Stages (set in steepvr_probe.ini next to the DLL, [probe] stage=N):
//   0 = pure proxy, does nothing   1 = + writes log line   2 = + helper thread (no D3D)   3 = + Present hook
// Remove by deleting dinput8.dll from the game folder.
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
    g_stage = (int)GetPrivateProfileIntA("probe", "stage", 1, ini);
    if (g_stage >= 1) {
        fopen_s(&g_log, logp, "w");
        Log("SteepVR Probe v0.3, stage %d: proxy loaded, DirectInput8Create called", g_stage);
    }
    if (g_stage >= 2) CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
}

// ---- dinput8 proxy: forward to the real system DLL ----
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
        if (g_ft.size() >= 600) Report();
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

    void** scv = *(void***)sc;   // IDXGISwapChain: Present = index 8
    DWORD old;
    VirtualProtect(&scv[8], sizeof(void*), PAGE_READWRITE, &old);
    oPresent = (Present_t)scv[8];
    scv[8] = (void*)HkPresent;
    VirtualProtect(&scv[8], sizeof(void*), old, &old);
    Log("step 4: Present hooked (orig %p)", (void*)oPresent);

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

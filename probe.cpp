// SteepVR Probe v0.9 - research tool, NOT a VR mod yet.
// dinput8.dll proxy. Stages (steepvr_probe.ini next to the DLL, [probe] stage=N):
//   0 = pure proxy   1 = + log line   2 = + helper thread   3 = + Present hook (frametimes)
//   4 = + hooks Map/Unmap/UpdateSubresource on the game's real immediate context;
//       hotkey (default F9) captures 2 frames and dumps matrix candidates + buffer kinds
//   5 = + also hooks DEFERRED contexts (class vtable via a probe instance) and counts ExecuteCommandList
//   6 = + memory scan on hotkey F10 (scankey): finds perspective-projection matrices (aspect ~16:9) in the
//       game's private heap, collects matrices near them, then WATCHES them for ~300 frames and logs which
//       ones change every frame (live camera candidates). Read-only.
//   7 = + NUDGE EXPERIMENT (hotkey F11, key 'nudgekey'): after F10 scan+watch, finds the live camera matrices
//       (view matrices and their world twins), then cycles: off -> yaw 35 deg -> lift 25 m -> off by rewriting
//       them in memory. Tells whether writing the camera in memory changes the picture. Writes only camera floats.
// Stages 0-6 are read-only. Remove by deleting dinput8.dll from the game folder.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdint>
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
static int  g_scanKey = 0x79;  // VK_F10
static int  g_nudgeKey = 0x7A; // VK_F11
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
    g_scanKey = (int)GetPrivateProfileIntA("probe", "scankey", 0x79, ini);
    g_nudgeKey = (int)GetPrivateProfileIntA("probe", "nudgekey", 0x7A, ini);
    if (g_stage >= 1) {
        fopen_s(&g_log, logp, "w");
        Log("SteepVR Probe v0.9, stage %d, capture hotkey VK=0x%x: proxy loaded", g_stage, g_hotkey);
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

// ================= capture machinery =================
static SRWLOCK g_lock = SRWLOCK_INIT;
static volatile LONG g_cap = 0;
static int  g_capFrames = 0;
static volatile LONG g_nMap = 0, g_nUnmap = 0, g_nUpd = 0;                 // per capture
static volatile LONG g_tMap[2] = {0,0}, g_tUnmap[2] = {0,0}, g_tUpd[2] = {0,0}, g_tExec = 0;  // always-on, [0]=immediate [1]=deferred

struct CbRec   { void* res; UINT bytes; UINT bind; int writes; int nf; float f[48]; };
struct MatHit  { void* res; UINT bytes; UINT bind; UINT off; int type; int count; float m[16]; };
struct Pending { ID3D11DeviceContext* ctx; ID3D11Resource* res; void* data; };
struct KindRec { int ctxK, dim, mapType; UINT bytes, bind, usage; int count; };
static std::vector<CbRec>   g_cb;
static std::vector<MatHit>  g_hits;
static std::vector<Pending> g_pending;
static std::vector<KindRec> g_kinds;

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

static void OnCBWrite(void* res, const char* data, UINT bytes, UINT bind) {
    AcquireSRWLockExclusive(&g_lock);
    CbRec* rec = nullptr;
    for (auto& r : g_cb) if (r.res == res && r.bytes == bytes) { rec = &r; break; }
    if (!rec && g_cb.size() < 600) {
        CbRec n = {}; n.res = res; n.bytes = bytes; n.bind = bind;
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
            MatHit n = {}; n.res = res; n.bytes = bytes; n.bind = bind; n.off = off; n.type = t;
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

static bool BufInfo(ID3D11Resource* r, UINT* bytes, UINT* bind) {
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC d;
    ((ID3D11Buffer*)r)->GetDesc(&d);
    *bytes = d.ByteWidth;
    *bind = d.BindFlags;
    return true;
}

static void ScanResource(ID3D11Resource* r, const void* data, UINT bytes, UINT bind) {
    if (bytes > 65536) bytes = 65536;
    std::vector<char> tmp(bytes);
    if (SafeCopy(tmp.data(), data, bytes)) OnCBWrite(r, tmp.data(), bytes, bind);
}

static void RecordKind(ID3D11Resource* r, int mapType, int K) {
    KindRec k = {};
    k.ctxK = K; k.mapType = mapType; k.count = 1;
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    k.dim = (int)dim;
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d;
        ((ID3D11Buffer*)r)->GetDesc(&d);
        k.bytes = d.ByteWidth; k.bind = d.BindFlags; k.usage = (UINT)d.Usage;
    }
    AcquireSRWLockExclusive(&g_lock);
    bool found = false;
    for (auto& x : g_kinds)
        if (x.ctxK == k.ctxK && x.dim == k.dim && x.mapType == k.mapType && x.bytes == k.bytes && x.bind == k.bind && x.usage == k.usage) { x.count++; found = true; break; }
    if (!found && g_kinds.size() < 300) g_kinds.push_back(k);
    ReleaseSRWLockExclusive(&g_lock);
}

typedef HRESULT (STDMETHODCALLTYPE *Map_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
typedef void (STDMETHODCALLTYPE *Unmap_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
typedef void (STDMETHODCALLTYPE *UpdSub_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
typedef void (STDMETHODCALLTYPE *ExecCL_t)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
static Map_t    oMapA[2]   = {};
static Unmap_t  oUnmapA[2] = {};
static UpdSub_t oUpdA[2]   = {};
static ExecCL_t oExec = nullptr;

template <int K>
static HRESULT STDMETHODCALLTYPE HkMapT(ID3D11DeviceContext* c, ID3D11Resource* r, UINT s, D3D11_MAP t, UINT f, D3D11_MAPPED_SUBRESOURCE* o) {
    InterlockedIncrement(&g_tMap[K]);
    HRESULT hr = oMapA[K](c, r, s, t, f, o);
    if (g_cap) {
        InterlockedIncrement(&g_nMap);
        if (SUCCEEDED(hr) && o && o->pData) {
            RecordKind(r, (int)t, K);
            if (t != D3D11_MAP_READ) {
                AcquireSRWLockExclusive(&g_lock);
                if (g_pending.size() < 4096) g_pending.push_back({ c, r, o->pData });
                ReleaseSRWLockExclusive(&g_lock);
            }
        }
    }
    return hr;
}

template <int K>
static void STDMETHODCALLTYPE HkUnmapT(ID3D11DeviceContext* c, ID3D11Resource* r, UINT s) {
    InterlockedIncrement(&g_tUnmap[K]);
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
        UINT bytes = 0, bind = 0;
        if (data && BufInfo(r, &bytes, &bind)) ScanResource(r, data, bytes, bind);
    }
    oUnmapA[K](c, r, s);
}

template <int K>
static void STDMETHODCALLTYPE HkUpdT(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src, UINT rp, UINT dp) {
    InterlockedIncrement(&g_tUpd[K]);
    if (g_cap) {
        InterlockedIncrement(&g_nUpd);
        UINT bytes = 0, bind = 0;
        if (src && BufInfo(r, &bytes, &bind)) {
            if (box && box->right > box->left) bytes = std::min<UINT>(bytes, box->right - box->left);
            ScanResource(r, src, bytes, bind);
        }
    }
    oUpdA[K](c, r, sub, box, src, rp, dp);
}

static void STDMETHODCALLTYPE HkExec(ID3D11DeviceContext* c, ID3D11CommandList* l, BOOL rs) {
    InterlockedIncrement(&g_tExec);
    oExec(c, l, rs);
}

static void FmtFloats(char* out, size_t n, const float* f, int cnt) {
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < cnt && used + 16 < n; i++)
        used += (size_t)snprintf(out + used, n - used, "%.4g ", f[i]);
}

static void Dump() {
    AcquireSRWLockExclusive(&g_lock);
    Log("=== CAPTURE DUMP === calls seen: Map=%ld Unmap=%ld UpdateSubresource=%ld | buffers written: %zu | matrix-like hits: %zu",
        (long)g_nMap, (long)g_nUnmap, (long)g_nUpd, g_cb.size(), g_hits.size());
    char buf[1024];
    int n = 0;
    for (auto& k : g_kinds) {
        if (n++ >= 100) break;
        Log("KIND ctx=%s dim=%d(1=buf,3=tex2d) bytes=%u bind=0x%x usage=%u maptype=%d count=%d",
            k.ctxK ? "deferred" : "immediate", k.dim, k.bytes, k.bind, k.usage, k.mapType, k.count);
    }
    n = 0;
    for (auto& h : g_hits) {
        if ((h.type != 1 && h.type != 2) || n++ >= 100) continue;
        FmtFloats(buf, sizeof(buf), h.m, 16);
        Log("PROJ type%d buf=%p bytes=%u bind=0x%x off=%u count=%d aspect=%.4f vfov=%.2f deg | %s",
            h.type, h.res, h.bytes, h.bind, h.off, h.count, h.m[5] / h.m[0], 2.0 * atan(1.0 / h.m[5]) * 57.29578, buf);
    }
    int manyRot = 0; n = 0;
    for (auto& h : g_hits) {
        if (h.type != 3 && h.type != 4) continue;
        if (h.count > 8 || n >= 150) { manyRot++; continue; }
        FmtFloats(buf, sizeof(buf), h.m, 16);
        Log("ROT  type%d buf=%p bytes=%u bind=0x%x off=%u count=%d | %s", h.type, h.res, h.bytes, h.bind, h.off, h.count, buf);
        n++;
    }
    Log("(rotation-like matrices not listed: %d)", manyRot);
    int listed = 0;
    for (auto& r : g_cb) {
        if (r.writes > 8 || listed >= 80) continue;
        FmtFloats(buf, sizeof(buf), r.f, r.nf);
        Log("BUF buf=%p bytes=%u bind=0x%x writes=%d first=[%s]", r.res, r.bytes, r.bind, r.writes, buf);
        listed++;
    }
    Log("=== END DUMP ===");
    ReleaseSRWLockExclusive(&g_lock);
}

// ================= memory scan + live watch (stage 6) =================
struct Cand { uintptr_t addr; int type; int rel; };
static std::vector<Cand>  g_cands;
static std::vector<float> g_prev, g_first;
static std::vector<int>   g_chg;
static std::vector<double> g_sum;
static volatile LONG g_watchLeft = 0;
static int g_watchTotal = 0;
static volatile LONG g_scanBusy = 0;

static void WatchReport() {
    size_t n = g_cands.size();
    int frames = g_watchTotal - 1;
    std::vector<size_t> idx(n);
    for (size_t i = 0; i < n; i++) idx[i] = i;
    std::sort(idx.begin(), idx.end(), [](size_t a, size_t b) {
        if (g_chg[a] != g_chg[b]) return g_chg[a] > g_chg[b];
        return g_sum[a] > g_sum[b];
    });
    size_t live = 0;
    for (size_t i = 0; i < n; i++) if (g_chg[i] >= (int)(frames * 0.9)) live++;
    Log("=== WATCH RESULT: %zu candidate matrices, %zu changed in >=90%% of %d frames ===", n, live, frames);
    std::vector<size_t> shown;
    std::vector<int> copies;
    for (size_t k = 0; k < n; k++) {
        size_t i = idx[k];
        if (g_chg[i] == 0) break;
        bool dup = false;
        for (size_t j = 0; j < shown.size(); j++)
            if (memcmp(&g_prev[i * 16], &g_prev[shown[j] * 16], 64) == 0) { copies[j]++; dup = true; break; }
        if (!dup && shown.size() < 40) { shown.push_back(i); copies.push_back(1); }
    }
    char buf[1024];
    for (size_t j = 0; j < shown.size(); j++) {
        size_t i = shown[j];
        Log("LIVE #%zu addr=%p type%d changed=%d/%d sumDelta=%.4g identical-copies=%d relToProj=%+d",
            j + 1, (const void*)g_cands[i].addr, g_cands[i].type, g_chg[i], frames, g_sum[i], copies[j], g_cands[i].rel);
        FmtFloats(buf, sizeof(buf), &g_first[i * 16], 16);
        Log("    first=[%s]", buf);
        FmtFloats(buf, sizeof(buf), &g_prev[i * 16], 16);
        Log("    last =[%s]", buf);
    }
    Log("=== END WATCH ===");
}

static void WatchStep() {
    size_t n = g_cands.size();
    bool first = (g_watchLeft == g_watchTotal);
    float cur[16];
    for (size_t i = 0; i < n; i++) {
        if (!SafeCopy(cur, (const void*)g_cands[i].addr, 64)) continue;
        float* p = &g_prev[i * 16];
        if (first) {
            memcpy(p, cur, 64);
            memcpy(&g_first[i * 16], cur, 64);
        } else {
            float d = 0;
            for (int k = 0; k < 16; k++) { float x = fabsf(cur[k] - p[k]); if (x > d) d = x; }
            if (d > 1e-6f) { g_chg[i]++; g_sum[i] += d; }
            memcpy(p, cur, 64);
        }
    }
    if (InterlockedDecrement(&g_watchLeft) == 0) WatchReport();
}

struct Distinct { float m[16]; int count; int type; uintptr_t ex[3]; };

static DWORD WINAPI ScanThread(LPVOID) {
    DWORD t0 = GetTickCount();
    Log("=== MEMORY SCAN started: perspective matrices, aspect 1.70-1.85, private RW heap ===");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const char* addr = (const char*)si.lpMinimumApplicationAddress;
    const char* maxA = (const char*)si.lpMaximumApplicationAddress;
    const size_t CH = 1 << 20;
    std::vector<char> chunk(CH);
    std::vector<uintptr_t> hits;
    std::vector<Distinct> dist;
    size_t total = 0;
    MEMORY_BASIC_INFORMATION mbi;
    while (addr < maxA && VirtualQuery(addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const char* base = (const char*)mbi.BaseAddress;
        size_t size = mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE) {
            for (size_t off = 0; off + 64 <= size; off += CH - 64) {
                size_t n = std::min<size_t>(CH, size - off);
                if (!SafeCopy(chunk.data(), base + off, n)) break;
                total += n;
                for (size_t i = 0; i + 64 <= n; i += 4) {
                    const float* m = (const float*)(chunk.data() + i);
                    float a = m[0], b = m[5];
                    if (!(a > 0.1f && a < 20.f && b > 0.1f && b < 20.f)) continue;
                    float r = b / a;
                    if (r < 1.70f || r > 1.85f) continue;
                    int t = Classify(m);
                    if (t != 1 && t != 2) continue;
                    double vfov = 2.0 * atan(1.0 / b) * 57.29578;
                    if (vfov < 15.0 || vfov > 150.0) continue;
                    uintptr_t hit = (uintptr_t)(base + off + i);
                    if (std::find(hits.begin(), hits.end(), hit) != hits.end()) continue;
                    if (hits.size() < 20000) hits.push_back(hit);
                    bool found = false;
                    for (auto& d : dist)
                        if (memcmp(d.m, m, 64) == 0) { if (d.count < 3) d.ex[d.count] = hit; d.count++; found = true; break; }
                    if (!found && dist.size() < 300) {
                        Distinct d = {}; memcpy(d.m, m, 64); d.count = 1; d.type = t; d.ex[0] = hit;
                        dist.push_back(d);
                    }
                }
            }
        }
        addr = base + size;
    }
    Log("=== MEMORY SCAN done: %zu MB scanned, %zu projection-like matrices, %zu distinct, %lu ms ===",
        total >> 20, hits.size(), dist.size(), (unsigned long)(GetTickCount() - t0));
    char buf[1024];
    for (auto& d : dist) {
        FmtFloats(buf, sizeof(buf), d.m, 16);
        Log("DISTINCT type%d x%d vfov=%.2f ex=%p,%p,%p | %s", d.type, d.count,
            2.0 * atan(1.0 / d.m[5]) * 57.29578,
            (void*)d.ex[0], (void*)(d.count > 1 ? d.ex[1] : 0), (void*)(d.count > 2 ? d.ex[2] : 0), buf);
    }

    // collect matrices (projection / rotation+translation) in +-512 bytes around every hit
    std::vector<Cand> cands;
    const size_t WIN = 512;
    std::vector<char> w(2 * WIN + 64);
    for (size_t h = 0; h < hits.size() && cands.size() < 8000; h++) {
        uintptr_t start = hits[h] - WIN;
        if (!SafeCopy(w.data(), (const void*)start, w.size())) continue;
        for (size_t i = 0; i + 64 <= w.size(); i += 4) {
            int t = Classify((const float*)(w.data() + i));
            if (t) cands.push_back({ start + i, t, (int)((intptr_t)(start + i) - (intptr_t)hits[h]) });
        }
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.addr < b.addr; });
    cands.erase(std::unique(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.addr == b.addr; }), cands.end());
    if (cands.size() > 8000) cands.resize(8000);

    g_cands = cands;
    g_prev.assign(cands.size() * 16, 0.f);
    g_first.assign(cands.size() * 16, 0.f);
    g_chg.assign(cands.size(), 0);
    g_sum.assign(cands.size(), 0.0);
    g_watchTotal = 300;
    Log("WATCH armed: %zu candidate matrices around %zu projection hits. KEEP RIDING AND TURNING for ~3 seconds.",
        cands.size(), hits.size());
    InterlockedExchange(&g_watchLeft, g_watchTotal);
    InterlockedExchange(&g_scanBusy, 0);
    return 0;
}

// ================= nudge experiment (stage 7) =================
struct NMat { uintptr_t addr; int type; bool view; bool hasLast; float last[16]; };
static std::vector<NMat> g_nm;
static volatile LONG g_nudgeMode = 0;   // 0 off, 1 yaw, 2 lift
static volatile LONG g_nudgeRun = 0;

static bool SafeWrite(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// type 3: rotation rows in m[0..10], translation in m[12..14] (row-vector convention)
// type 4: rotation rows in m[0..10], translation in m[3], m[7], m[11] (column-vector convention)
static void ExtractRT(const float* m, int type, double R[3][3], double t[3]) {
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) R[i][j] = m[i * 4 + j];
    if (type == 3) { t[0] = m[12]; t[1] = m[13]; t[2] = m[14]; }
    else           { t[0] = m[3];  t[1] = m[7];  t[2] = m[11]; }
}

// camera world position recovered from a VIEW matrix (verified numerically on the first capture)
static void CamPosFromView(const double R[3][3], const double t[3], int type, double p[3]) {
    for (int j = 0; j < 3; j++) {
        double s = 0;
        for (int k = 0; k < 3; k++) s += (type == 3) ? t[k] * R[j][k] : R[k][j] * t[k];
        p[j] = -s;
    }
}

static void NudgeMatrix(const float* in, float* out, const NMat& e, int mode) {
    double R[3][3], t[3], c[3];
    ExtractRT(in, e.type, R, t);
    if (e.view) CamPosFromView(R, t, e.type, c); else { c[0] = t[0]; c[1] = t[1]; c[2] = t[2]; }
    double R2[3][3], t2[3];
    memcpy(R2, R, sizeof(R2));
    memcpy(t2, t, sizeof(t2));
    if (mode == 1) {                       // rotate the camera about the world vertical (Y) axis
        const double th = 35.0 * 3.14159265358979 / 180.0, cs = cos(th), sn = sin(th);
        const double Q[3][3] = { { cs, 0, sn }, { 0, 1, 0 }, { -sn, 0, cs } };
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
            double s = 0;
            for (int k = 0; k < 3; k++) {
                if (e.view && e.type == 3)      s += Q[i][k] * R[k][j];   // R'  = Q R
                else if (e.view)                s += R[i][k] * Q[j][k];   // R4' = R4 Q^T
                else if (e.type == 3)           s += R[i][k] * Q[j][k];   // Rw' = Rw Q^T
                else                            s += Q[i][k] * R[k][j];   // Rw4' = Q Rw4
            }
            R2[i][j] = s;
        }
        if (e.view) {                      // keep the camera position, recompute translation
            for (int j = 0; j < 3; j++) {
                double s = 0;
                for (int k = 0; k < 3; k++) s += (e.type == 3) ? c[k] * R2[k][j] : R2[j][k] * c[k];
                t2[j] = -s;
            }
        }
    } else if (mode == 2) {                // lift the camera 25 units along world Y
        const double d[3] = { 0, 25, 0 };
        if (e.view) {
            for (int j = 0; j < 3; j++) {
                double s = 0;
                for (int k = 0; k < 3; k++) s += (e.type == 3) ? d[k] * R[k][j] : R[j][k] * d[k];
                t2[j] = t[j] - s;
            }
        } else {
            for (int k = 0; k < 3; k++) t2[k] = t[k] + d[k];
        }
    }
    memcpy(out, in, 64);
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) out[i * 4 + j] = (float)R2[i][j];
    if (e.type == 3) { out[12] = (float)t2[0]; out[13] = (float)t2[1]; out[14] = (float)t2[2]; }
    else             { out[3]  = (float)t2[0]; out[7]  = (float)t2[1]; out[11] = (float)t2[2]; }
}

static DWORD WINAPI NudgeThread(LPVOID) {
    while (g_nudgeMode != 0) {
        int mode = (int)g_nudgeMode;
        for (auto& e : g_nm) {
            float cur[16], out[16];
            if (!SafeCopy(cur, (const void*)e.addr, 64)) continue;
            if (e.hasLast && memcmp(cur, e.last, 64) == 0) continue;   // game has not written a fresh value
            NudgeMatrix(cur, out, e, mode);
            if (SafeWrite((void*)e.addr, out, 64)) { memcpy(e.last, out, 64); e.hasLast = true; }
        }
        Sleep(0);
    }
    InterlockedExchange(&g_nudgeRun, 0);
    return 0;
}

struct LiveM { size_t i; int type; float m[16]; double R[3][3], t[3], p[3]; };

static bool ArmNudge() {
    if (g_cands.empty() || g_watchLeft > 0) { Log("NUDGE: press F10 first and wait for the WATCH RESULT block"); return false; }
    int frames = g_watchTotal - 1;
    std::vector<LiveM> v;
    for (size_t i = 0; i < g_cands.size() && v.size() < 1500; i++) {
        int ty = g_cands[i].type;
        if ((ty != 3 && ty != 4) || g_chg[i] < frames / 5) continue;
        LiveM e = {};
        e.i = i; e.type = ty;
        if (!SafeCopy(e.m, (const void*)g_cands[i].addr, 64)) continue;
        if (Classify(e.m) != ty) continue;
        ExtractRT(e.m, ty, e.R, e.t);
        CamPosFromView(e.R, e.t, ty, e.p);
        v.push_back(e);
    }
    auto dist = [](const double* a, const double* b) {
        return sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
    };
    int best = -1, bestScore = 0, bestV = 0, bestW = 0;
    for (size_t a = 0; a < v.size(); a++) {
        int views = 0, worlds = 0;
        for (size_t b = 0; b < v.size(); b++) {
            if (dist(v[b].p, v[a].p) < 3.0) views++;
            if (dist(v[b].t, v[a].p) < 3.0) worlds++;
        }
        if (views >= 1 && worlds >= 1 && views + worlds > bestScore) { best = (int)a; bestScore = views + worlds; bestV = views; bestW = worlds; }
    }
    if (best < 0) { Log("NUDGE: could not match a view matrix with a world twin (%zu live matrices)", v.size()); return false; }
    const double* pref = v[best].p;
    g_nm.clear();
    for (auto& e : v) {
        NMat n = {};
        n.addr = g_cands[e.i].addr; n.type = e.type;
        if (dist(e.p, pref) < 3.0) n.view = true;
        else if (dist(e.t, pref) < 3.0) n.view = false;
        else continue;
        g_nm.push_back(n);
    }
    Log("NUDGE armed: camera world position (%.1f, %.1f, %.1f); %d view matrices + %d world matrices will be rewritten (%zu total)",
        pref[0], pref[1], pref[2], bestV, bestW, g_nm.size());
    for (size_t k = 0; k < g_nm.size() && k < 12; k++)
        Log("    %s type%d addr=%p", g_nm[k].view ? "VIEW " : "WORLD", g_nm[k].type, (const void*)g_nm[k].addr);
    return !g_nm.empty();
}

// ================= vtable patching =================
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
    void** cv = nullptr;
    if (ctx) {
        cv = *(void***)ctx;   // ID3D11DeviceContext: Map = 14, Unmap = 15, UpdateSubresource = 48, ExecuteCommandList = 58
        Log("real immediate context vtable %p", (void*)cv);
        PatchVtbl(cv, 14, HkMapT<0>,   &oMapA[0]);
        PatchVtbl(cv, 15, HkUnmapT<0>, &oUnmapA[0]);
        PatchVtbl(cv, 48, HkUpdT<0>,   &oUpdA[0]);
        if (g_stage >= 5) PatchVtbl(cv, 58, HkExec, &oExec);
        Log("immediate context hooked (Map/Unmap/UpdateSubresource%s)", g_stage >= 5 ? "/ExecuteCommandList" : "");
        ctx->Release();
    }
    if (g_stage >= 5) {
        ID3D11DeviceContext* d = nullptr;
        if (SUCCEEDED(dev->CreateDeferredContext(0, &d)) && d) {
            void** dv = *(void***)d;
            Log("deferred context vtable %p | %s as immediate", (void*)dv, dv == cv ? "SAME" : "DIFFERENT");
            if (dv != cv) {
                PatchVtbl(dv, 14, HkMapT<1>,   &oMapA[1]);
                PatchVtbl(dv, 15, HkUnmapT<1>, &oUnmapA[1]);
                PatchVtbl(dv, 48, HkUpdT<1>,   &oUpdA[1]);
                Log("deferred context class hooked (Map/Unmap/UpdateSubresource)");
            }
            d->Release();
        } else {
            Log("CreateDeferredContext failed");
        }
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
        double n = (double)s.size();
        Log("  per frame: immediate Map %.1f Unmap %.1f Upd %.1f | deferred Map %.1f Unmap %.1f Upd %.1f | ExecuteCommandList %.1f",
            (double)InterlockedExchange(&g_tMap[0], 0) / n, (double)InterlockedExchange(&g_tUnmap[0], 0) / n, (double)InterlockedExchange(&g_tUpd[0], 0) / n,
            (double)InterlockedExchange(&g_tMap[1], 0) / n, (double)InterlockedExchange(&g_tUnmap[1], 0) / n, (double)InterlockedExchange(&g_tUpd[1], 0) / n,
            (double)InterlockedExchange(&g_tExec, 0) / n);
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
                g_cb.clear(); g_hits.clear(); g_pending.clear(); g_kinds.clear();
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
        if (g_stage >= 6) {
            static bool scanPrev = false;
            bool d2 = (GetAsyncKeyState(g_scanKey) & 0x8000) != 0;
            if (d2 && !scanPrev && !g_scanBusy && g_watchLeft <= 0) {
                InterlockedExchange(&g_scanBusy, 1);
                CreateThread(nullptr, 0, ScanThread, nullptr, 0, nullptr);
            }
            scanPrev = d2;
            if (g_watchLeft > 0) WatchStep();
        }
        if (g_stage >= 7) {
            static bool nPrev = false;
            bool d3 = (GetAsyncKeyState(g_nudgeKey) & 0x8000) != 0;
            if (d3 && !nPrev) {
                LONG cur = g_nudgeMode;
                LONG nxt = (cur + 1) % 3;
                if (cur == 0 && !ArmNudge()) nxt = 0;
                InterlockedExchange(&g_nudgeMode, nxt);
                Log("NUDGE mode=%ld (%s)", (long)nxt, nxt == 0 ? "off" : nxt == 1 ? "yaw 35 deg" : "lift 25 units");
                if (nxt != 0 && !g_nudgeRun) {
                    InterlockedExchange(&g_nudgeRun, 1);
                    CreateThread(nullptr, 0, NudgeThread, nullptr, 0, nullptr);
                }
            }
            nPrev = d3;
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

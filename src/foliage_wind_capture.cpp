#include "foliage_wind_capture.h"

#include "layout/bs_geometry.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

// the research notes Fallout4.exe 1.11.240, for
// orientation only (everything is decoded at run time; no address below is
// dereferenced, so none belongs in the address table):
//   BSDFPrePassShader vtable 0x1429157A0, slot 7 SetupGeometry 0x142205540.
//   Tree block (technique bit 10) 0x142206CBD..0x142206F47, rsi = property:
//     xmm11 = [0x14291587C] (1/600), xmm12 = [0x142915884] (2 pi),
//     xmm7 = [0x1429295FC] (300); bt r15d,0xA
//     fade = [rsi+0x48], none if it equals [0x143E5DDF8]
//     leaf = fade ? fade->vfunc[0x220/8]() : null         (BSLeafAnimNode)
//     Wind       = ([0x143E5DE3C], 0, leaf ? leaf[0x1D0] : 0,
//                   [0x143E5DF9C] * xmm11 * xmm12)   and leaf[0x1D0] = Wind.w
//     TreeParams = (fade && fade[0xBC] > 0 ? 2 * fade[0xBC] : FLT_MAX, 0,
//                   leaf ? clamp((1 - (sqrt(leaf[0x1C0]) - [0x143E5DFEC])
//                                / ([0x143E5DFF0] - [0x143E5DFEC])) * amp, 0, amp) : 0,
//                   leaf ? leaf[0x1C8] : 1)
//                  amp = [0x142F974B0] * leaf[0x1C4]           (0x14217FAB0)
//     [0x142F974B0] is the leaf gust, rewritten every frame by the leaf
//     manager (0x1406F5510) from the timer; see FoliageWind::LeafGustScale.
//     WindParams = ([0x143E5DE40] * xmm7, [0x142F97524] * xmm7, [0x142F97528], 0)

namespace FoliageWindCapture {
namespace {

struct Addrs {
    const float* invPeriod = nullptr;   // xmm11
    const float* twoPi = nullptr;       // xmm12
    const float* paramScale = nullptr;  // xmm7
    uint32_t     fadeNodeOff = 0;       // property -> fade node
    const void* const* noFadeNode = nullptr;
    uint32_t     leafVfunc = 0;         // vtable byte offset of the leaf-anim-node cast
    const float* angle = nullptr;
    const float* timer = nullptr;
    uint32_t     prevTimeOff = 0;       // leaf node
    uint32_t     distanceOff = 0;       // leaf node: squared camera distance
    const float* fadeStart = nullptr;
    const float* fadeEnd = nullptr;
    const float* leafAmpScale = nullptr;
    uint32_t     leafAmpOff = 0;        // leaf node
    uint32_t     heightOff = 0;         // fade node
    uint32_t     leafFreqOff = 0;       // leaf node
    const float* ampMin = nullptr;
    const float* ampMax = nullptr;
    const float* speed = nullptr;
};

Addrs                 g_a;
std::atomic<bool>     g_installed{false};
bool                  g_tried = false;
bool                  g_result = false;
std::mutex            g_installMx;

std::mutex            g_mx;
float                 g_lastTime = 0.0f, g_prevTime = 0.0f;
uint64_t              g_seq = 0;
std::atomic<uint64_t> g_windReads{0}, g_treeReads{0}, g_leafNodes{0};

struct Section {
    uintptr_t begin = 0, end = 0;
};

bool FindSection(uintptr_t base, const char* name, Section* out) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++s) {
        if (strncmp(reinterpret_cast<const char*>(s->Name), name, IMAGE_SIZEOF_SHORT_NAME) == 0) {
            out->begin = base + s->VirtualAddress;
            out->end = out->begin + s->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

// The vtable of an RTTI class: type descriptor (name at +0x10) -> complete
// object locator (signature 1, offset 0, type descriptor RVA at +12, own RVA
// at +20) -> the vtable whose slot -1 points at that locator.
uintptr_t FindVtable(uintptr_t base, const char* rttiName) {
    Section data, rdata;
    if (!FindSection(base, ".data", &data) || !FindSection(base, ".rdata", &rdata)) return 0;
    const size_t len = strlen(rttiName) + 1;
    uintptr_t td = 0;
    for (uintptr_t p = data.begin; p + len <= data.end; p += 8) {  // descriptors are 8-aligned
        if (memcmp(reinterpret_cast<const void*>(p + 0x10), rttiName, len) == 0) {
            td = p;
            break;
        }
    }
    if (!td) return 0;
    const uint32_t tdRva = (uint32_t)(td - base);
    uintptr_t col = 0;
    for (uintptr_t p = rdata.begin; p + 24 <= rdata.end; p += 4) {
        const uint32_t* c = reinterpret_cast<const uint32_t*>(p);
        if (c[0] == 1 && c[1] == 0 && c[3] == tdRva && c[5] == (uint32_t)(p - base)) {
            col = p;
            break;
        }
    }
    if (!col) return 0;
    for (uintptr_t p = rdata.begin; p + 16 <= rdata.end; p += 8) {
        if (*reinterpret_cast<const uintptr_t*>(p) == col) return p + 8;
    }
    return 0;
}

// A byte pattern: -1 is any byte.
struct Pattern {
    const int16_t* bytes;
    size_t         len;
};

template <size_t N>
Pattern P(const int16_t (&b)[N]) { return { b, N }; }

uintptr_t Find(uintptr_t from, uintptr_t to, const Pattern& p) {
    for (uintptr_t a = from; a + p.len <= to; ++a) {
        const uint8_t* b = reinterpret_cast<const uint8_t*>(a);
        size_t i = 0;
        while (i < p.len && (p.bytes[i] < 0 || b[i] == (uint8_t)p.bytes[i])) ++i;
        if (i == p.len) return a;
    }
    return 0;
}

uint32_t U32(uintptr_t a) {
    uint32_t v;
    memcpy(&v, reinterpret_cast<const void*>(a), 4);
    return v;
}

// The target of a RIP-relative operand whose disp32 is at `disp` and whose
// instruction ends at `end`.
uintptr_t Rip(uintptr_t disp, uintptr_t end) { return end + (int32_t)U32(disp); }

constexpr int16_t _ = -1;

// movss xmm11,[rip]; movss xmm12,[rip]; movss xmm7,[rip]; bt r15d,0Ah
const int16_t kHead[] = { 0xF3, 0x44, 0x0F, 0x10, 0x1D, _, _, _, _, 0xF3, 0x44, 0x0F, 0x10, 0x25, _, _, _, _,
                          0xF3, 0x0F, 0x10, 0x3D, _, _, _, _, 0x41, 0x0F, 0xBA, 0xE7, 0x0A };
// mov rcx,[rsi+disp8]; cmp rcx,[rip]
const int16_t kFadeNode[] = { 0x48, 0x8B, 0x4E, _, 0x48, 0x3B, 0x0D, _, _, _, _ };
// call [rax+disp32]
const int16_t kVcall[] = { 0xFF, 0x90, _, _, _, _ };
// movss xmm0,[rip]; movss [rax],xmm0
const int16_t kAngle[] = { 0xF3, 0x0F, 0x10, 0x05, _, _, _, _, 0xF3, 0x0F, 0x11, 0x00 };
// movss xmm0,[r15+disp32]
const int16_t kLeafLoad0[] = { 0xF3, 0x41, 0x0F, 0x10, 0x87, _, _, _, _ };
// movss xmm0,[rip]; mulss xmm0,xmm11; mulss xmm0,xmm12
const int16_t kTimer[] = { 0xF3, 0x0F, 0x10, 0x05, _, _, _, _, 0xF3, 0x41, 0x0F, 0x59, 0xC3,
                           0xF3, 0x41, 0x0F, 0x59, 0xC4 };
// movss xmm2,[r15+disp32]
const int16_t kDistance[] = { 0xF3, 0x41, 0x0F, 0x10, 0x97, _, _, _, _ };
// movss xmm10,[rip]; movss xmm9,[rip]
const int16_t kFade[] = { 0xF3, 0x44, 0x0F, 0x10, 0x15, _, _, _, _, 0xF3, 0x44, 0x0F, 0x10, 0x0D, _, _, _, _ };
// mov rcx,r15; call rel32
const int16_t kAmpCall[] = { 0x49, 0x8B, 0xCF, 0xE8, _, _, _, _ };
// movss xmm0,[rip]; mulss xmm0,[rcx+disp32]; ret
const int16_t kAmpFn[] = { 0xF3, 0x0F, 0x10, 0x05, _, _, _, _, 0xF3, 0x0F, 0x59, 0x81, _, _, _, _, 0xC3 };
// movss xmm1,[rax+disp32]; comiss xmm1,xmm14
const int16_t kHeight[] = { 0xF3, 0x0F, 0x10, 0x88, _, _, _, _, 0x41, 0x0F, 0x2F, 0xCE };
// movss xmm0,[r15+disp32]; jmp +4; movaps xmm0,xmm15; movss [rdx+0Ch],xmm0
const int16_t kLeafFreq[] = { 0xF3, 0x41, 0x0F, 0x10, 0x87, _, _, _, _, 0xEB, 0x04, 0x41, 0x0F, 0x28, 0xC7,
                              0xF3, 0x0F, 0x11, 0x42, 0x0C };
// movss xmm0,[rip]; mulss xmm0,xmm7; movss [rdx],xmm0; movss xmm1,[rip]; mulss xmm1,xmm7;
// movss [rdx+4],xmm1; movss xmm0,[rip]
const int16_t kParams[] = { 0xF3, 0x0F, 0x10, 0x05, _, _, _, _, 0xF3, 0x0F, 0x59, 0xC7, 0xF3, 0x0F, 0x11, 0x02,
                            0xF3, 0x0F, 0x10, 0x0D, _, _, _, _, 0xF3, 0x0F, 0x59, 0xCF, 0xF3, 0x0F, 0x11, 0x4A,
                            0x04, 0xF3, 0x0F, 0x10, 0x05, _, _, _, _ };

const float* F(uintptr_t a) { return reinterpret_cast<const float*>(a); }

bool Decode(uintptr_t fn, Addrs* out, const char** failed) {
    Addrs a;
    const uintptr_t head = Find(fn, fn + 0x3000, P(kHead));
    if (!head) { *failed = "tree block"; return false; }
    a.invPeriod = F(Rip(head + 5, head + 9));
    a.twoPi = F(Rip(head + 14, head + 18));
    a.paramScale = F(Rip(head + 22, head + 26));
    const uintptr_t end = head + 0x300;

    const uintptr_t fade = Find(head, end, P(kFadeNode));
    if (!fade) { *failed = "fade node"; return false; }
    a.fadeNodeOff = reinterpret_cast<const uint8_t*>(fade)[3];
    a.noFadeNode = reinterpret_cast<const void* const*>(Rip(fade + 7, fade + 11));
    const uintptr_t vcall = Find(fade, end, P(kVcall));
    if (!vcall) { *failed = "leaf node cast"; return false; }
    a.leafVfunc = U32(vcall + 2);
    const uintptr_t angle = Find(vcall, end, P(kAngle));
    if (!angle) { *failed = "angle"; return false; }
    a.angle = F(Rip(angle + 4, angle + 8));
    const uintptr_t prev = Find(angle, end, P(kLeafLoad0));
    if (!prev) { *failed = "previous time"; return false; }
    a.prevTimeOff = U32(prev + 5);
    const uintptr_t timer = Find(prev, end, P(kTimer));
    if (!timer) { *failed = "timer"; return false; }
    a.timer = F(Rip(timer + 4, timer + 8));
    const uintptr_t dist = Find(timer, end, P(kDistance));
    if (!dist) { *failed = "distance"; return false; }
    a.distanceOff = U32(dist + 5);
    const uintptr_t fadeRange = Find(dist, end, P(kFade));
    if (!fadeRange) { *failed = "fade range"; return false; }
    a.fadeStart = F(Rip(fadeRange + 5, fadeRange + 9));
    a.fadeEnd = F(Rip(fadeRange + 14, fadeRange + 18));
    const uintptr_t ampCall = Find(fadeRange, end, P(kAmpCall));
    if (!ampCall) { *failed = "leaf amplitude call"; return false; }
    const uintptr_t ampFn = Rip(ampCall + 4, ampCall + 8);
    if (Find(ampFn, ampFn + sizeof(kAmpFn) / sizeof(kAmpFn[0]), P(kAmpFn)) != ampFn) { *failed = "leaf amplitude"; return false; }
    a.leafAmpScale = F(Rip(ampFn + 4, ampFn + 8));
    a.leafAmpOff = U32(ampFn + 12);
    const uintptr_t height = Find(ampCall, end, P(kHeight));
    if (!height) { *failed = "height"; return false; }
    a.heightOff = U32(height + 4);
    const uintptr_t freq = Find(height, end, P(kLeafFreq));
    if (!freq) { *failed = "leaf frequency"; return false; }
    a.leafFreqOff = U32(freq + 5);
    const uintptr_t params = Find(freq, end, P(kParams));
    if (!params) { *failed = "wind params"; return false; }
    a.ampMin = F(Rip(params + 4, params + 8));
    a.ampMax = F(Rip(params + 20, params + 24));
    a.speed = F(Rip(params + 37, params + 41));
    *out = a;
    return true;
}

bool InstallOnce() {
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const uintptr_t vt = FindVtable(base, ".?AVBSDFPrePassShader@@");
    if (!vt) {
        _MESSAGE("FO4RemixPlugin: [WindAnim] wind off: tree block not found (no BSDFPrePassShader vtable); trees "
                 "and grass stay still");
        return false;
    }
    const uintptr_t fn = *reinterpret_cast<const uintptr_t*>(vt + 7 * 8);
    const char* failed = "";
    Addrs a;
    if (!Decode(fn, &a, &failed)) {
        _MESSAGE("FO4RemixPlugin: [WindAnim] wind off: tree block not found (BSDFPrePassShader::SetupGeometry "
                 "RVA 0x%llX has no recognised %s); trees and grass stay still",
                 (unsigned long long)(fn - base), failed);
        return false;
    }
    g_a = a;
    auto rva = [base](const void* p) { return (unsigned long long)(reinterpret_cast<uintptr_t>(p) - base); };
    _MESSAGE("FO4RemixPlugin: [WindAnim] decoded BSDFPrePassShader::SetupGeometry (RVA 0x%llX): angle 0x%llX "
             "timer 0x%llX ampMin 0x%llX ampMax 0x%llX speed 0x%llX scale %.4g*%.4g param %.4g fade 0x%llX/0x%llX "
             "leafAmp 0x%llX; fade node +0x%X (none 0x%llX), leaf cast vfunc +0x%X, leaf +0x%X/+0x%X/+0x%X/+0x%X, "
             "height +0x%X",
             (unsigned long long)(fn - base), rva(a.angle), rva(a.timer), rva(a.ampMin), rva(a.ampMax), rva(a.speed),
             *a.invPeriod, *a.twoPi, *a.paramScale, rva(a.fadeStart), rva(a.fadeEnd), rva(a.leafAmpScale),
             a.fadeNodeOff, rva(a.noFadeNode), a.leafVfunc, a.distanceOff, a.leafAmpOff, a.leafFreqOff,
             a.prevTimeOff, a.heightOff);
    return true;
}

bool ReadWindGuarded(float wind[4], float params[4]) {
    __try {
        wind[0] = *g_a.angle;
        wind[1] = 0.0f;
        wind[3] = *g_a.timer * *g_a.invPeriod * *g_a.twoPi;
        params[0] = *g_a.ampMin * *g_a.paramScale;
        params[1] = *g_a.ampMax * *g_a.paramScale;
        params[2] = *g_a.speed;
        params[3] = 0.0f;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

typedef const uint8_t* (__fastcall *LeafCast_t)(const void* self);

// 1 = read with a leaf node, 2 = read without, 0 = fault. Game thread
// only (the resolver), while the engine draws the shape: the leaf cast is a
// virtual call on the fade node.
int ReadTreeGuarded(const void* geometry, float out[3]) {
    __try {
        const uint8_t* prop =
            *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<uintptr_t>(geometry) +
                                                     Layout::BSGeometry::kShaderProperty);
        if (!prop) return 0;
        const uint8_t* fade = *reinterpret_cast<const uint8_t* const*>(prop + g_a.fadeNodeOff);
        if (fade == *g_a.noFadeNode) fade = nullptr;
        const uint8_t* leaf = nullptr;
        if (fade) {
            const uintptr_t* vtbl = *reinterpret_cast<const uintptr_t* const*>(fade);
            const LeafCast_t cast = reinterpret_cast<LeafCast_t>(vtbl[g_a.leafVfunc / 8]);
            leaf = cast(fade);
        }
        const float h = fade ? *reinterpret_cast<const float*>(fade + g_a.heightOff) : 0.0f;
        out[0] = h > 0.0f ? h + h : 3.402823466e+38f;
        if (leaf) {
            // The leaf node's own amplitude only: the game multiplies it by
            // the gust global (leafAmpScale), which changes every frame, so
            // the gust is applied per frame (FoliageWind::LeafGustScale).
            out[1] = *reinterpret_cast<const float*>(leaf + g_a.leafAmpOff);
            out[2] = *reinterpret_cast<const float*>(leaf + g_a.leafFreqOff);
            return 1;
        }
        out[1] = 0.0f;
        out[2] = 1.0f;
        return 2;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool ReadGustGuarded(float* gust, float* timer) {
    __try {
        *gust = *g_a.leafAmpScale;
        *timer = *g_a.timer;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadFadeGuarded(float* start, float* end) {
    __try {
        *start = *g_a.fadeStart;
        *end = *g_a.fadeEnd;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool Install() {
    std::lock_guard<std::mutex> lk(g_installMx);
    if (g_tried) return g_result;
    g_tried = true;
    g_result = InstallOnce();
    g_installed.store(g_result);
    return g_result;
}

bool Installed() { return g_installed.load(); }

bool GetTreeWind(float wind[4], float windParams[4], uint64_t* seq) {
    if (!g_installed.load()) return false;
    if (!ReadWindGuarded(wind, windParams)) return false;
    for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(wind[i]) || !std::isfinite(windParams[i])) return false;
    }
    g_windReads.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_mx);
    if (wind[3] != g_lastTime) {
        g_prevTime = g_lastTime;
        g_lastTime = wind[3];
        ++g_seq;
    }
    wind[2] = g_prevTime;
    if (seq) *seq = g_seq;
    return true;
}

bool GetTreeStatic(const void* geometry, float out[3], bool* hasLeaf) {
    if (!g_installed.load() || !geometry) return false;
    g_treeReads.fetch_add(1, std::memory_order_relaxed);
    const int r = ReadTreeGuarded(geometry, out);
    if (r == 1) g_leafNodes.fetch_add(1, std::memory_order_relaxed);
    if (r == 0) return false;
    for (int i = 0; i < 3; ++i) {
        if (std::isnan(out[i])) return false;
    }
    if (!std::isfinite(out[1]) || !std::isfinite(out[2])) return false;
    if (hasLeaf) *hasLeaf = r == 1;
    return true;
}

bool GetLeafFadeRange(float* start, float* end) {
    if (!g_installed.load()) return false;
    if (!ReadFadeGuarded(start, end)) return false;
    return std::isfinite(*start) && std::isfinite(*end);
}

bool GetLeafGustLive(float* gust, float* timer) {
    if (!g_installed.load()) return false;
    if (!ReadGustGuarded(gust, timer)) return false;
    return std::isfinite(*gust) && std::isfinite(*timer);
}

namespace {
float ReadRateGuarded() {
    __try {
        return *g_a.invPeriod * *g_a.twoPi;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0.0f;
    }
}
}  // namespace

float GetTimeRate() {
    if (!g_installed.load()) return 0.0f;
    const float r = ReadRateGuarded();
    if (std::isfinite(r) && r > 0.0f && r < 1.0f) return r;
    // Unreadable or implausible: the shader's constants (1/600 x 2 pi), so the
    // trees never freeze silently.
    static std::atomic<bool> sLogged{false};
    if (!sLogged.exchange(true)) {
        _MESSAGE("FO4RemixPlugin: [WindAnim] wind time rate unreadable (%g), using 2 pi / 600 per second", r);
    }
    return 0.010471976f;
}

void GetCounters(uint64_t* windReads, uint64_t* treeReads, uint64_t* leafNodes) {
    *windReads = g_windReads.load(std::memory_order_relaxed);
    *treeReads = g_treeReads.load(std::memory_order_relaxed);
    *leafNodes = g_leafNodes.load(std::memory_order_relaxed);
}

}  // namespace FoliageWindCapture

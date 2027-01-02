// Splashdown: Rides Gone Wild's own Direct3D 11 renderer (native_backend.hpp). One thread: every call comes on the drawing thread.
#include "native_backend.hpp"
#include "texture_pack.hpp"

#include "../gs.hpp"
#include "../shader_compiler.hpp"
#include "ps2/os.hpp"
#include "ps2/video.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

extern const char kNativeHlsl[];

namespace ps2::gs {
void swizzle_tables(std::vector<std::uint32_t> &out);  // gs.cpp: the byte offset of each pixel in its page, for every pixel format
}

namespace ps2::gs::native {

std::uint64_t g_record = 0;

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;

Counters g_n{};
Counters counters_now() { return g_n; }

// ---------------------------------------------------------------------------------------------------------------- switches
struct Options {
    bool log = false;        // PS2_NATIVE_LOG=1: a line for every buffer read back, loaded, and every texture taken from memory
    bool dither = true;      // PS2_NATIVE_DITHER=0: no DIMX dither (the classic renderer has none)
    bool exact_blend = false;  // PS2_NATIVE_BLEND=exact: every blend from a copy of the buffer, in the GS's own whole numbers
    bool direct = true;      // PS2_NATIVE_DIRECT=0: never bind a buffer as a texture, always through graphics memory
    bool dead = true;        // PS2_NATIVE_DEAD=0: never drop rows another buffer's clear covers, always write them back first
    u32 sw_prims = 8;        // PS2_NATIVE_SW_PRIMS: a batch that reads the destination with up to this many primitives is drawn one by one
    bool moves = true;       // PS2_NATIVE_MOVES=0: rows never go from one buffer to another on the card, always through graphics memory
    bool shuffle = true;     // PS2_NATIVE_SHUFFLE=0: the channel shuffle goes the general way, through graphics memory
    bool fast_down = true;   // PS2_NATIVE_DOWNLOAD=0: a download goes through graphics memory, not straight from the card's copy
    // Small batches (PS2_NATIVE_SW_PRIMS) that blend with the destination's alpha or a factor over 1 are drawn exactly, one primitive
    // at a time from a copy, only in the narrow buffers (the wake maps, which feed on themselves from frame to frame, so that a
    // rounding grows). PS2_NATIVE_EXACT_SMALL=1: in every buffer, as Stage 1 did (135 batches a frame more in the race).
    bool exact_small = false;
    bool overlap = false;    // PS2_NATIVE_OVERLAP=1: count where primitives of one batch lie over each other in the two blends done batch by batch
    // PS2_NATIVE_ROV=0: not the ordered path (rasterizer ordered views: tests, blends and depth in the shader, exact), but the card's own
    // blending and depth buffer, which round where the GS cuts off and take some batches all at once. That is what a card without them gets.
    bool rov = true, lists = true;
    // PS2_NATIVE_MERGE: what the display's first read circuit adds to the second's picture. 0: nothing. 1: another picture is laid over it
    // as PMODE says. 2: also the same picture moved by a pixel and a line, half and half: the game's filter against the flicker of a
    // television's interlaced lines, which it turns on when its options set the screen to 480i. In a window that is only a blur.
    int merge = 1;
    bool over3 = true;       // PS2_NATIVE_OVER3=0: a blend factor over 1 is done from a copy of the buffer, not in three steps on the card
    bool pages = true;       // PS2_NATIVE_PAGES=0: a row another buffer takes a part of is written back whole, not kept page by page
    bool stats = false;      // PS2_NATIVE_STATS=1: the counters every 600 frames and at the end
} g_opt;

// What a PC can draw better than the console (docs/texture_packs.md). All off, or at 1x, the picture is the console's.
u32 g_aniso = 0;           // PS2_ANISO=2..16: the most samples along the longer side of a slanted texture (0: as the console does)
bool g_lod_scale = true;   // PS2_LOD=console: the smaller levels of a texture come in where they do at 640x448, whatever the resolution
bool g_fine = false;       // the shaders have the finer way to read a texture: there is a pack, or PS2_ANISO is set

bool g_narrow_1x = true;
std::map<std::array<u64, 2>, u64> g_read_what;  // PS2_NATIVE_STATS: what the game reads back, by buffer, format and size
bool g_runs = true;  // PS2_NATIVE_RUNS=0: PACKED vertex runs go one quadword at a time (packed_triangles)
int g_kind_mode = 1;     // PS2_NATIVE_KINDS: 0 none, 1 beside the game, 2 the game waits for them (for comparisons)
u32 g_kind_area = 4096;  // PS2_NATIVE_KIND_AREA: from how many of the card's pixels on a batch is large
void read_options() {
    const auto flag = [](const char *name, bool def) {
        const std::string v = os::env(name);
        return v.empty() ? def : v != "0";
    };
    g_opt.log = flag("PS2_NATIVE_LOG", false);
    g_opt.dither = flag("PS2_NATIVE_DITHER", true);
    g_opt.exact_blend = os::env("PS2_NATIVE_BLEND") == "exact";
    g_opt.direct = flag("PS2_NATIVE_DIRECT", true);
    g_opt.dead = flag("PS2_NATIVE_DEAD", true);
    g_opt.stats = flag("PS2_NATIVE_STATS", false);
    g_opt.moves = flag("PS2_NATIVE_MOVES", true);
    g_opt.shuffle = flag("PS2_NATIVE_SHUFFLE", true);
    g_opt.pages = flag("PS2_NATIVE_PAGES", true);
    if (const std::string v = os::env("PS2_NATIVE_MERGE"); !v.empty()) g_opt.merge = std::atoi(v.c_str());
    if (const std::string v = os::env("PS2_NATIVE_KINDS"); !v.empty()) g_kind_mode = std::atoi(v.c_str());
    if (const std::string v = os::env("PS2_NATIVE_KIND_AREA"); !v.empty()) g_kind_area = static_cast<u32>(std::atoi(v.c_str()));
    // PS2_NATIVE_ROV: 0 = as on a card without ordered views (lists for every pixel), "old" = the card's own test and blending, which is not exact
    if (const std::string v = os::env("PS2_NATIVE_ROV"); !v.empty()) g_opt.rov = v != "0" && v != "old", g_opt.lists = v != "old";
    g_opt.over3 = flag("PS2_NATIVE_OVER3", true);
    g_opt.overlap = flag("PS2_NATIVE_OVERLAP", false);
    g_opt.exact_small = flag("PS2_NATIVE_EXACT_SMALL", false);
    g_narrow_1x = flag("PS2_NATIVE_WAKE_1X", true);
    g_runs = flag("PS2_NATIVE_RUNS", true);
    g_opt.fast_down = flag("PS2_NATIVE_DOWNLOAD", true);
    g_aniso = static_cast<u32>(std::clamp(std::atoi(os::env("PS2_ANISO").c_str()), 0, 16));
    if (g_aniso < 2) g_aniso = 0;
    g_lod_scale = os::env("PS2_LOD") != "console";
    if (const std::string v = os::env("PS2_NATIVE_SW_PRIMS"); !v.empty()) g_opt.sw_prims = static_cast<u32>(std::atoi(v.c_str()));
}

#define NLOG(...)                                                                                                                                                                    \
    do {                                                                                                                                                                             \
        if (g_opt.log) [[unlikely]] {                                                                                                                                                \
            std::fprintf(stderr, "[native] r%llu ", static_cast<unsigned long long>(g_record));                                                                                      \
            std::fprintf(stderr, __VA_ARGS__);                                                                                                                                       \
            std::fputc('\n', stderr);                                                                                                                                                \
        }                                                                                                                                                                            \
    } while (0)

// PS2_NATIVE_STATS: where the drawing thread's time goes
enum { kTimeBack, kTimeLoad, kTimeDecode, kTimeHash, kTimeBatch, kTimeClut, kTimeUpload, kTimePresent, kTimeWait, kTimes };
double g_time[kTimes] = {};
const char *const kTimeNames[kTimes] = {"read back", "load", "texture decode", "texture hash", "batches", "clut", "uploads", "present", "waiting for the card in downloads"};
struct Timed {
    int what;
    LARGE_INTEGER t0;
    explicit Timed(int w) : what(w) {
        if (g_opt.stats) QueryPerformanceCounter(&t0);
    }
    ~Timed() {
        if (!g_opt.stats) return;
        LARGE_INTEGER t1, f;
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&f);
        g_time[what] += static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
    }
};

template <class T>
void release(T *&p) {
    if (p) p->Release();
    p = nullptr;
}

// ---------------------------------------------------------------------------------------------------------------- the card
ID3D11Device *g_dev = nullptr;
ID3D11DeviceContext *g_ctx = nullptr;
IDXGISwapChain *g_swap = nullptr;
ID3D11RenderTargetView *g_back = nullptr;
HWND g_hwnd = nullptr;
u32 g_win_w = 0, g_win_h = 0;
bool g_wide = false;
LARGE_INTEGER g_freq{};

ID3D11VertexShader *g_vs = nullptr, *g_vs_quad = nullptr, *g_vs_whole = nullptr;  // g_vs: of the path in use
ID3D11PixelShader *g_ps_down = nullptr, *g_ps_up = nullptr;
ID3D11PixelShader *g_ps_ways[4] = {}, *g_ps_point_down = nullptr, *g_ps_number_as_colour = nullptr, *g_ps_pages = nullptr, *g_ps_measure = nullptr;
ID3D11PixelShader *g_ps = nullptr, *g_ps_shuffle = nullptr, *g_ps_depth_as_colour = nullptr, *g_ps_depth_out = nullptr, *g_ps_depth_in = nullptr, *g_ps_show = nullptr, *g_ps_overlay = nullptr;
ID3D11ShaderResourceView *g_vb_srv = nullptr;  // the batches' vertices, as vs_main reads them
ID3D11Buffer *g_vb = nullptr, *g_cb_vs = nullptr, *g_cb_ps = nullptr, *g_cb_quad = nullptr;
ID3D11RasterizerState *g_rs = nullptr, *g_rs_plain = nullptr;
ID3D11SamplerState *g_linear = nullptr;
ID3D11BlendState *g_blend_off = nullptr, *g_blend_none = nullptr, *g_blend_over = nullptr;
ID3D11DepthStencilState *g_ds_off = nullptr, *g_ds_always = nullptr;

constexpr u32 kMaxSide = 2048;
// The card's pixels to a GS pixel, each way (PS2_SCALE, the quick menu): every buffer on the card is that much larger. Graphics memory,
// the bookkeeping (rows, pages) and all coordinates below stay in GS pixels; only what touches a buffer's texture multiplies.
u32 g_s = 1;
u32 g_draw_s = 1;  // of the buffers the batch being drawn goes to
// Splashdown's wake maps (192 and 256 pixels wide at 16C0, their depth at 22C0 and 1AC0) are drawn from themselves frame after frame and
// read back by the game: they stay one to one, so the wakes and what the game reads are the same at every scale.

u32 scale_for(u32 bp, u32 bw) { return g_narrow_1x && bw <= 4 && bp >= 0x16C0 && bp < 0x24C0 ? 1 : g_s; }
constexpr u32 kMaxScale = 6;
ID3D11Texture2D *g_stage_rgba = nullptr, *g_stage_u32 = nullptr;                  // read back from here
ID3D11Texture2D *g_zscratch = nullptr;                                             // R32_UINT: a depth buffer's rows on the way out or in
ID3D11RenderTargetView *g_zscratch_rtv = nullptr;
ID3D11ShaderResourceView *g_zscratch_srv = nullptr;
ID3D11Texture2D *g_one = nullptr;                                                  // one-to-one pixels on their way to or from a larger buffer
ID3D11RenderTargetView *g_one_rtv = nullptr;
ID3D11ShaderResourceView *g_one_srv = nullptr;
ID3D11Texture2D *g_stage_big = nullptr;                                            // the picture at its scale, read back
u32 g_stage_big_w = 0, g_stage_big_h = 0;
u32 g_copy_h = 0;                                                                   // GS lines the two copies below have room for
ID3D11Texture2D *g_dstcopy = nullptr, *g_selfcopy = nullptr;                       // the destination for the shader; a buffer drawn from itself
ID3D11ShaderResourceView *g_dstcopy_srv = nullptr, *g_selfcopy_srv = nullptr;
ID3D11Texture2D *g_lut_tex = nullptr;                                              // colour page pixel to depth page pixel at the same bytes
ID3D11ShaderResourceView *g_lut_srv = nullptr;
ID3D11Texture2D *g_pic_tex = nullptr;                                              // the picture, when no buffer on the card is the shown one
ID3D11ShaderResourceView *g_pic_srv = nullptr;
u32 g_pic_w = 0, g_pic_h = 0;
ID3D11Texture2D *g_overlay_tex = nullptr;
ID3D11ShaderResourceView *g_overlay_srv = nullptr;
u32 g_overlay_w = 0, g_overlay_h = 0, g_overlay_x = 0, g_overlay_y = 0;

constexpr u32 kVbBytes = 16u << 20;
// The ordered path (native_shaders.hlsl, ps_ordered): every batch goes through one shader that tests, blends and writes both buffers itself, so
// batches that follow each other on the same buffers wait here and go to the card as one draw (flush_group). A frame of the race is some
// thousand batches and some twenty such draws; between two draws that write the same unordered view Direct3D 11 makes the card run dry,
// which made the shader's blending slow when each batch was a draw.
bool g_ord = false;
bool g_lists = false;  // ... and keeps the order itself with a list for every pixel: the card has no ordered views
struct BatchConst {
    u32 a[4], b[4], c[4];  // native_shaders.hlsl, load_batch
};
static_assert(sizeof(BatchConst) == 48);
constexpr u32 kBatchRing = 16384;  // (the lists have 14 bits for it)
constexpr u32 kEntries = 8u << 20;  // of the lists, 16 bytes each: the pieces of primitives that one draw may have
ID3D11UnorderedAccessView *g_entries = nullptr, *g_heads = nullptr;
u32 g_heads_w = 0, g_heads_h = 0;
ID3D11Buffer *g_batch_buf = nullptr;
ID3D11ShaderResourceView *g_batch_srv = nullptr;
// ---- shaders for one kind of batch
// The general shader decides for every pixel how to sample, test and blend, which costs a small card most of its time. What decides is the
// same for a whole batch, and a frame has only some fifty different settings: a kind. A large batch is drawn with a shader for its kind alone
// (the K_ names in native_shaders.hlsl); many small ones go in one draw, with a shader in which all is fixed that they have in common.
// The sums are the same ones, so the picture is. Such a shader is compiled beside the game the first time it is wanted, and kept in the cache
// folder; until it is there, one that fixes less draws, or the general one.
struct Kind {
    u32 a = 0, b = 0;    // the settings, packed (add_to_group; the places are those of kKindFields)
    u32 va = 0, vb = 0;  // the ones that differ within the group: all bits of the setting (they are 0 in a and b then)
    u32 way = 0;         // which of the shaders: kWays
    bool operator<(const Kind &o) const { return std::tie(way, a, b, va, vb) < std::tie(o.way, o.a, o.b, o.va, o.vb); }
    bool operator==(const Kind &o) const { return a == o.a && b == o.b && va == o.va && vb == o.vb; }
    // whether a shader made for this kind is right for o as well: it fixes nothing that o has otherwise
    bool serves(const Kind &o) const { return way == o.way && ((a ^ o.a) & ~va) == 0 && ((b ^ o.b) & ~vb) == 0 && (o.va & ~va) == 0 && (o.vb & ~vb) == 0; }
};
struct KindField {
    const char *name;
    u32 word, at, bits;
    const char *differs;  // what the name stands for in a group in which the setting differs
};
constexpr KindField kKindFields[] = {{"K_TFX", 0, 13, 2, "f_tfx"},       {"K_ATST", 0, 15, 4, "f_atst"},         {"K_AFAIL", 0, 19, 2, "f_afail"}, {"K_TEXKIND", 0, 21, 3, "f_texkind"}, {"K_ZTST", 0, 24, 2, "f_ztst"},
                                     {"K_ZWRITE", 0, 26, 1, "f_zwrite"}, {"K_ZFORMAT", 0, 27, 2, "f_zformat"},   {"K_RECT", 0, 29, 1, "f_rect"},   {"K_Q1", 0, 30, 1, "0"},             {"K_CFLAT", 0, 31, 1, "0"},
                                     {"K_ABCD", 1, 0, 9, "f_abcd"},      {"K_FRAMEKIND", 1, 9, 2, "f_framekind"}, {"K_WMS", 1, 11, 2, "f_wms"},     {"K_WMT", 1, 13, 2, "f_wmt"},        {"K_KEEP", 1, 15, 2, "2"},
                                     {"K_ZFLAT", 1, 17, 1, "0"},         {"K_TEXSCALE", 1, 18, 2, "2"},          {"K_MMIN", 1, 20, 3, "f_mmin"},   {"K_MMAG", 1, 23, 1, "f_mmag"},      {"K_LODL", 1, 24, 2, "f_lodl"},
                                     {"K_SCALE", 1, 26, 3, "f_scale"},     {"K_FINETEX", 1, 29, 1, "f_finetex"}};
// The ways to draw a group (native_shaders.hlsl has the explanation)
enum : u32 { kWayOrdered, kWayAlone, kWayCollect, kWayResolve };
constexpr struct {
    const char *entry, *macro;
} kWays[] = {{"ps_ordered", nullptr}, {"ps_ordered", "ALONE"}, {"ps_collect", "LISTS"}, {"ps_resolve", "LISTS"}};
constexpr u32 kKindFlags = 0x1FFFu;  // the low bits of `a`: the shader's f_flags, each a setting of its own
// k and one more batch in the same group
void kind_join(Kind &k, const Kind &with) {
    u32 da = (k.a ^ with.a) & ~k.va, db = (k.b ^ with.b) & ~k.vb;
    if (!(da | db)) return;
    for (const KindField &f : kKindFields) {
        const u32 all = ((1u << f.bits) - 1u) << f.at;
        u32 &d = f.word ? db : da;
        if (d & all) d |= all;
    }
    k.va |= da, k.vb |= db;
    k.a &= ~k.va, k.b &= ~k.vb;
}

struct Group {
    u32 count = 0, first = 0;                              // vertices
    ID3D11UnorderedAccessView *colour = nullptr, *depth = nullptr;
    ID3D11ShaderResourceView *tex = nullptr;               // the buffer its batches read as a texture, if any does
    u32 w = 0, h = 0, s = 1;
    s32 sc[4] = {};
} g_group;
Kind g_group_kind;          // what its batches have in common
bool g_group_large = false;  // it holds a batch large enough for a shader of its own kind: only the same kind may join
float g_group_area = 0;     // of the card's pixels, at most
double g_area_own = 0, g_area_general = 0;  // all groups' so far, drawn with a shader of their kind and with the general one
// for the lists only
double g_group_pieces = 0;  // how many entries it can bring, at most
bool g_group_untested = false;                   // it has a batch that writes depths without a test
s32 g_group_box[4] = {};                         // what it covers, in GS pixels
std::vector<std::array<s32, 6>> g_group_tris;    // its triangles in 1/16 pixels, up to kAloneMost + 1
constexpr std::size_t kAloneMost = 96;
u8 *g_vb_map = nullptr;                                    // both stay mapped while a group is open
BatchConst *g_batch_map = nullptr;
u32 g_batch_at = 0;
void flush_group();
struct Target;
Target *g_group_colour = nullptr, *g_group_depth = nullptr;  // whose views they are

// The textures of the ordered path lie in one buffer, so that batches with different ones can share a draw. Offsets and sizes in texels.
constexpr u32 kHeapOwn = 32u << 20;  // the game's own textures
u32 g_heap_texels = kHeapOwn;        // and with a texture pack, its pictures
ID3D11Buffer *g_heap = nullptr;
ID3D11ShaderResourceView *g_heap_srv = nullptr;
std::map<u32, u32> g_heap_free;  // offset, size
u32 g_pack_texels = 0;           // what of it the pack's pictures take
u32 heap_take(u32 texels) {      // ~0: no room
    texels = (texels + 63u) & ~63u;
    for (auto it = g_heap_free.begin(); it != g_heap_free.end(); ++it) {
        if (it->second < texels) continue;
        const u32 at = it->first, left = it->second - texels;
        g_heap_free.erase(it);
        if (left) g_heap_free[at + texels] = left;
        return at;
    }
    return ~0u;
}
void heap_give(u32 at, u32 texels) {
    texels = (texels + 63u) & ~63u;
    auto next = g_heap_free.lower_bound(at);
    if (next != g_heap_free.end() && at + texels == next->first) texels += next->second, next = g_heap_free.erase(next);
    if (next != g_heap_free.begin()) {
        auto before = std::prev(next);
        if (before->first + before->second == at) {
            before->second += texels;
            return;
        }
    }
    g_heap_free[at] = texels;
}

u32 g_vb_at = 0;
bool g_append = false;  // the driver lets a batch be added behind others the card has not read yet (all since Windows 8)

struct GpuVertex {
    float x, y;
    u32 z;
    float s, t, q;
    u32 rgba;
    u32 fog;  // the low byte; above it in a triangle's first two vertices: 1 / its doubled area, a half in each (put_area)
};
static_assert(sizeof(GpuVertex) == 32);

// 1 / the doubled area of a triangle where the shader finds it (native_shaders.hlsl, Verts)
inline void put_area(GpuVertex *o, float area) {
    const float inv = 1.0f / area;
    u32 bits;
    std::memcpy(&bits, &inv, 4);
    o[0].fog |= bits << 16, o[1].fog |= bits & 0xFFFF0000u;
}

struct PsConst {
    u32 flags, tfx, atst, aref;
    u32 pass, blend, fix, fbmask;
    u32 fogcol, ta0, ta1, texkind;
    u32 framekind;
    float zmax;
    u32 abcd, csel;
    s32 tw, th;
    u32 wms, wmt;
    s32 region[4];
    s32 dimx[4][4];
    s32 mxl, mmag, mmin, lodl;
    s32 lodk16, levels, scale, texscale;
    u32 ztst, zwrite, afail, first;
    u32 rect, pad[3];
};
static_assert(sizeof(PsConst) % 16 == 0);

struct QuadConst {
    float pos[4], uv[4];
};

// what is bound now, so that a batch only sets what changed; a helper pass forgets it all
struct Bound {
    bool valid = false;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11DepthStencilView *dsv = nullptr;
    ID3D11ShaderResourceView *srv0 = nullptr, *srv1 = nullptr;
    ID3D11BlendState *blend = nullptr;
    ID3D11DepthStencilState *ds = nullptr;
    u32 vw = 0, vh = 0, vs = 0;
    float zmax = 0;
    s32 sc[4] = {-1, -1, -1, -1};
} g_bound;

std::string g_cache;  // the folder for compiled shaders; empty: none
bool compile(const char *entry, const char *profile, std::vector<u8> &out, const D3D_SHADER_MACRO *macros) {
    ID3DBlob *blob = nullptr, *errors = nullptr;
    const HRESULT hr = ps2::gs::shader_compiler::compile(kNativeHlsl, std::strlen(kNativeHlsl), "native_shaders.hlsl", macros, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, reinterpret_cast<void **>(&blob), reinterpret_cast<void **>(&errors));
    if (FAILED(hr)) {
        std::fprintf(stderr, "[native] shader %s: %s\n", entry, errors ? static_cast<const char *>(errors->GetBufferPointer()) : "no message");
        if (errors) errors->Release();
        return false;
    }
    if (errors) errors->Release();
    const u8 *at = static_cast<const u8 *>(blob->GetBufferPointer());
    out.assign(at, at + blob->GetBufferSize());
    blob->Release();
    return true;
}

ID3D11Texture2D *make_texture(u32 w, u32 h, DXGI_FORMAT format, UINT bind, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.Format = format, d.SampleDesc.Count = 1, d.Usage = usage, d.BindFlags = bind, d.CPUAccessFlags = cpu;
    ID3D11Texture2D *t = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &t))) std::fprintf(stderr, "[native] no texture of %ux%u\n", w, h);
    return t;
}

ID3D11BlendState *make_blend(bool on, D3D11_BLEND src, D3D11_BLEND dst, D3D11_BLEND_OP op, u8 mask) {
    D3D11_BLEND_DESC d{};
    auto &t = d.RenderTarget[0];
    t.BlendEnable = on;
    t.SrcBlend = src, t.DestBlend = dst, t.BlendOp = op;
    t.SrcBlendAlpha = D3D11_BLEND_ONE, t.DestBlendAlpha = D3D11_BLEND_ZERO, t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    t.RenderTargetWriteMask = mask;
    ID3D11BlendState *s = nullptr;
    g_dev->CreateBlendState(&d, &s);
    return s;
}

std::unordered_map<u32, ID3D11BlendState *> g_blends;
ID3D11BlendState *blend_state(bool on, D3D11_BLEND src, D3D11_BLEND dst, D3D11_BLEND_OP op, u8 mask) {
    const u32 key = (on ? 1u : 0u) | (static_cast<u32>(src) << 1) | (static_cast<u32>(dst) << 7) | (static_cast<u32>(op) << 13) | (static_cast<u32>(mask) << 17);
    auto it = g_blends.find(key);
    if (it != g_blends.end()) return it->second;
    return g_blends[key] = make_blend(on, src, dst, op, mask);
}

ID3D11DepthStencilState *g_ds_states[4][2] = {};  // ZTST (never is not drawn), write
ID3D11DepthStencilState *depth_state(int ztst, bool write) {
    ID3D11DepthStencilState *&s = g_ds_states[ztst & 3][write];
    if (s) return s;
    D3D11_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = true;
    d.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = ztst == 2 ? D3D11_COMPARISON_GREATER_EQUAL : ztst == 3 ? D3D11_COMPARISON_GREATER : D3D11_COMPARISON_ALWAYS;
    g_dev->CreateDepthStencilState(&d, &s);
    return s;
}

void make_back() {
    release(g_back);
    if (!g_swap) return;
    ID3D11Texture2D *t = nullptr;
    if (SUCCEEDED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&t)))) {
        g_dev->CreateRenderTargetView(t, nullptr, &g_back);
        t->Release();
    }
}

// The context, for everything that is not a draw of ps_ordered: what waits in the group is drawn first.
// (NVIDIA's driver has a call that lets draws on unordered views overlap. It was used here once and is not worth having: ended and begun
// again between two draws it makes no wait at all, so a draw could read a buffer as its texture before that was finished (dark marks in
// the menu, a different number each run). With the batches drawn together the waits cost nothing that could be measured, up to 4x.)
ID3D11DeviceContext *for_copy() {
    flush_group();
    return g_ctx;
}

// The two copies a batch may need (the destination for the shader, a buffer drawn from itself), for buffers up to `lines` GS lines high.
bool make_copies(u32 lines) {
    release(g_dstcopy_srv), release(g_selfcopy_srv), release(g_dstcopy), release(g_selfcopy);
    g_dstcopy = make_texture(1024 * g_s, lines * g_s, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    g_selfcopy = make_texture(1024 * g_s, lines * g_s, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    if (!g_dstcopy || !g_selfcopy) return false;
    g_dev->CreateShaderResourceView(g_dstcopy, nullptr, &g_dstcopy_srv);
    g_dev->CreateShaderResourceView(g_selfcopy, nullptr, &g_selfcopy_srv);
    g_copy_h = lines;
    return true;
}

// The adapter to draw with. PS2_NATIVE_ADAPTER: "warp" (Windows' software one), or a part of an adapter's name ("nvidia", "amd", "intel");
// empty: the system's first.
IDXGIAdapter1 *choose_adapter() {
    std::string want = os::env("PS2_NATIVE_ADAPTER");
    if (want.empty() || want == "warp") return nullptr;
    const auto lower = [](std::string t) {
        for (char &c : t) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        return t;
    };
    want = lower(want);
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) return nullptr;
    IDXGIAdapter1 *a = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        std::string name;
        for (const WCHAR *c = d.Description; *c; ++c) name += static_cast<char>(*c < 128 ? *c : '?');
        if (lower(name).find(want) != std::string::npos) {
            factory->Release();
            return a;
        }
        a->Release();
    }
    factory->Release();
    std::fprintf(stderr, "[native] PS2_NATIVE_ADAPTER=%s: no adapter with that name, the system's first one is used\n", want.c_str());
    return nullptr;
}
u32 g_vendor = 0;  // the PCI number of the adapter's maker: 10DE NVIDIA, 1002 AMD, 8086 Intel, 1414 Microsoft (WARP)
void name_adapter() {
    IDXGIDevice *dxgi = nullptr;
    IDXGIAdapter *adapter = nullptr;
    g_dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi));
    if (dxgi) dxgi->GetAdapter(&adapter);
    if (adapter) {
        DXGI_ADAPTER_DESC d{};
        adapter->GetDesc(&d);
        g_vendor = d.VendorId;
        std::fprintf(stderr, "[native] adapter: %ls (vendor %04X)\n", d.Description, d.VendorId);
    }
    release(adapter), release(dxgi);
}

// A shader's code from the cache folder, or compiled and kept there; make() gives it to Direct3D. The file's name is made of everything the code
// comes from. A file that is damaged is not taken: Direct3D checks the code's own sum. Runs on several threads at once.
template <typename Make> bool shader_code(const char *entry, const char *profile, const D3D_SHADER_MACRO *macros, Make make) {
    static const std::string sample = os::env("PS2_NATIVE_SAMPLE");  // "x,y", a test (native_shaders.hlsl, within)
    static const std::string sample_x = sample.substr(0, sample.find(',')), sample_y = sample.substr(sample.find(',') + 1);
    std::vector<D3D_SHADER_MACRO> with;
    const std::string aniso = std::to_string(g_aniso ? g_aniso : 8u);  // (a pack's pictures without PS2_ANISO: 8)
    if (!sample.empty() || g_fine) {
        for (const D3D_SHADER_MACRO *m = macros; m && m->Name; ++m) with.push_back(*m);
        if (!sample.empty()) with.push_back({"SAMPLE_X", sample_x.c_str()}), with.push_back({"SAMPLE_Y", sample_y.c_str()});
        if (g_fine) with.push_back({"FINE", aniso.c_str()});
        with.push_back({nullptr, nullptr});
        macros = with.data();
    }
    std::string file;
    std::vector<u8> code;
    HRESULT hr = E_FAIL;
    if (!g_cache.empty()) {
        u64 h = 0xCBF29CE484222325ull;
        const auto mix = [&h](const char *t) {
            do h = (h ^ static_cast<u8>(*t)) * 0x100000001B3ull;
            while (*t++);
        };
        mix(kNativeHlsl);
        for (const D3D_SHADER_MACRO *m = macros; m && m->Name; ++m) mix(m->Name), mix(m->Definition);
        char name[96];
        std::snprintf(name, sizeof name, "/native_%s_%d_%016llx.bin", entry, D3D_COMPILER_VERSION, static_cast<unsigned long long>(h));
        file = g_cache + name;
        std::ifstream in(os::path(file), std::ios::binary);
        code.assign(std::istreambuf_iterator<char>(in), {});
        if (!code.empty()) hr = make(code);
        if (SUCCEEDED(hr)) return true;
        if (!code.empty()) std::fprintf(stderr, "[native] a file in the shader cache is damaged (%s), compiled again\n", entry);
    }
    if (!compile(entry, profile, code, macros)) return false;
    hr = make(code);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[native] shader %s: %08lX\n", entry, static_cast<unsigned long>(hr));
        return false;
    }
    if (!file.empty()) {
        // through a name of its own: another copy of the game may start at the same time
        const std::string part = file + "." + std::to_string(GetCurrentProcessId());
        std::error_code error;
        bool whole;
        {
            std::ofstream out(os::path(part), std::ios::binary);
            out.write(reinterpret_cast<const char *>(code.data()), static_cast<std::streamsize>(code.size()));
            out.close();
            whole = !out.fail();  // (the disk may be full, the folder read-only: then without a cache)
        }
        if (whole) std::filesystem::rename(os::path(part), os::path(file), error);
        if (!whole || error) std::filesystem::remove(os::path(part), error);
    }
    return true;
}

bool make_shaders() {
    const D3D_SHADER_MACRO batch_vs[] = {{"PSC_AT", "b1"}, {nullptr, nullptr}}, ordered[] = {{"ORDERED", "1"}, {nullptr, nullptr}}, cards_depth[] = {{"CARDS_DEPTH", "1"}, {nullptr, nullptr}},
                           alone[] = {{"ORDERED", "1"}, {"ALONE", "1"}, {nullptr, nullptr}}, lists[] = {{"ORDERED", "1"}, {"LISTS", "1"}, {nullptr, nullptr}};
    const struct {
        const char *entry;
        ID3D11VertexShader **vs;
        ID3D11PixelShader **ps;
        const D3D_SHADER_MACRO *macros;
        int when;  // 0 always, 1 the ordered path, 2 the other one, 3 the ordered path with ordered views, 4 with lists
    } all[] = {{"vs_main", &g_vs, nullptr, g_ord ? ordered : batch_vs, 0}, {"vs_quad", &g_vs_quad, nullptr, nullptr, 0},
               {"ps_ordered", nullptr, &g_ps_ways[kWayOrdered], ordered, 3}, {"ps_ordered", nullptr, &g_ps_ways[kWayAlone], alone, 4}, {"ps_collect", nullptr, &g_ps_ways[kWayCollect], lists, 4},
               {"ps_resolve", nullptr, &g_ps_ways[kWayResolve], lists, 4}, {"vs_whole", &g_vs_whole, nullptr, lists, 4}, {"ps_point_down", nullptr, &g_ps_point_down, nullptr, 1}, {"ps_number_as_colour", nullptr, &g_ps_number_as_colour, nullptr, 1}, {"ps_pages", nullptr, &g_ps_pages, nullptr, 1},
               {"ps_main", nullptr, &g_ps, g_vendor == 0x1002 ? cards_depth : nullptr, 2}, {"ps_depth_as_colour", nullptr, &g_ps_depth_as_colour, nullptr, 2}, {"ps_depth_out", nullptr, &g_ps_depth_out, nullptr, 2}, {"ps_depth_in", nullptr, &g_ps_depth_in, nullptr, 2},
               {"ps_measure", nullptr, &g_ps_measure, nullptr, 0}, {"ps_shuffle", nullptr, &g_ps_shuffle, nullptr, 0}, {"ps_down", nullptr, &g_ps_down, nullptr, 0}, {"ps_up", nullptr, &g_ps_up, nullptr, 0}, {"ps_show", nullptr, &g_ps_show, nullptr, 0}, {"ps_overlay", nullptr, &g_ps_overlay, nullptr, 0}};
    // side by side
    constexpr std::size_t n = std::size(all);
    bool ok[n];
    std::vector<std::thread> work;
    for (std::size_t k = 0; k < n; ++k) {
        const auto &p = all[k];
        ok[k] = true;
        if (p.when && !(p.when == 1 ? g_ord : p.when == 2 ? !g_ord : p.when == 3 ? g_ord && !g_lists : g_lists)) continue;
        work.emplace_back([&p, &ok = ok[k]] {
            ok = shader_code(p.entry, p.vs ? "vs_5_0" : "ps_5_0", p.macros, [&p](const std::vector<u8> &code) {
                return p.vs ? g_dev->CreateVertexShader(code.data(), code.size(), nullptr, p.vs) : g_dev->CreatePixelShader(code.data(), code.size(), nullptr, p.ps);
            });
        });
    }
    for (std::thread &t : work) t.join();
    for (const bool one : ok)
        if (!one) return false;
    return true;
}

// The shaders for the kinds (Kind).
struct KindShader {
    std::atomic<ID3D11PixelShader *> ps{nullptr};
    u32 wanted = 0;  // how often, until it was asked for
};
std::map<Kind, KindShader> g_kinds;  // the drawing thread's; the workers only write into an entry, which does not move
std::deque<std::pair<Kind, KindShader *>> g_kind_queue;
std::mutex g_kind_lock;
std::condition_variable g_kind_wake;
std::vector<std::thread> g_kind_workers;
bool g_kind_stop = false;
ID3D11PixelShader *make_kind(const Kind &k) {
    std::vector<std::pair<std::string, std::string>> names = {{"ORDERED", "1"}, {"K_FLAGS", std::to_string(k.a & kKindFlags)}, {"K_VARY", std::to_string(k.va & kKindFlags)}};
    for (const KindField &f : kKindFields) {
        const u32 all = (1u << f.bits) - 1u, value = ((f.word ? k.b : k.a) >> f.at) & all;
        const bool differs = ((f.word ? k.vb : k.va) >> f.at) & all;
        std::string is = differs ? f.differs : std::to_string(value);
        if (!std::strcmp(f.name, "K_ABCD")) {
            if (!differs && (value & 256u)) is = "0xFFFFFFFFu";  // no blending
            names.emplace_back("K_CSEL", differs ? "f_csel" : std::to_string((value >> 4) & 3u));
        }
        names.emplace_back(f.name, is);
    }
    if (kWays[k.way].macro) names.emplace_back(kWays[k.way].macro, "1");
    std::vector<D3D_SHADER_MACRO> macros;
    for (const auto &n : names) macros.push_back({n.first.c_str(), n.second.c_str()});
    macros.push_back({nullptr, nullptr});
    ID3D11PixelShader *ps = nullptr;
    shader_code(kWays[k.way].entry, "ps_5_0", macros.data(), [&](const std::vector<u8> &code) { return g_dev->CreatePixelShader(code.data(), code.size(), nullptr, &ps); });
    return ps;
}
void kind_worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        std::pair<Kind, KindShader *> job;
        {
            std::unique_lock lock(g_kind_lock);
            g_kind_wake.wait(lock, [] { return g_kind_stop || !g_kind_queue.empty(); });
            if (g_kind_stop) return;
            job = g_kind_queue.front();
            g_kind_queue.pop_front();
        }
        job.second->ps.store(make_kind(job.first), std::memory_order_release);
    }
}
// The shader for a group of this kind; null: the general one.
ID3D11PixelShader *kind_shader(const Kind &k) {
    const auto [it, fresh] = g_kinds.try_emplace(k);
    KindShader &e = it->second;
    if (ID3D11PixelShader *ps = e.ps.load(std::memory_order_acquire)) return ps;
    // groups of small batches come together by chance: only one that comes back is worth a shader
    if (const u32 often = k.va | k.vb ? 30u : 1u; g_kind_mode == 2) {
        ID3D11PixelShader *ps = make_kind(k);
        e.ps.store(ps);
        return ps;
    }
    else if (++e.wanted == often) {
        if (g_kind_workers.empty())
            for (u32 i = 0; i < std::clamp(std::thread::hardware_concurrency() / 4u, 1u, 4u); ++i) g_kind_workers.emplace_back(kind_worker);
        {
            std::lock_guard lock(g_kind_lock);
            g_kind_queue.emplace_back(k, &e);
        }
        g_kind_wake.notify_one();
    }
    ID3D11PixelShader *best = nullptr;
    int least = 99;
    for (auto &o : g_kinds) {
        if (!o.first.serves(k)) continue;
        const int open = std::popcount(o.first.va) + std::popcount(o.first.vb);
        if (open < least)
            if (ID3D11PixelShader *ps = o.second.ps.load(std::memory_order_acquire)) best = ps, least = open;
    }
    return best;
}
void close_kinds() {
    {
        std::lock_guard lock(g_kind_lock);
        g_kind_stop = true;
        g_kind_queue.clear();
    }
    g_kind_wake.notify_all();
    for (std::thread &t : g_kind_workers) t.join();
    g_kind_workers.clear();
    for (auto &k : g_kinds)
        if (ID3D11PixelShader *ps = k.second.ps.exchange(nullptr)) ps->Release();
    g_kinds.clear();
    g_kind_stop = false;
}

extern bool g_only_warp;
bool open_device() {
    const D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    UINT flags = 0;
    if (!os::env("PS2_NATIVE_DEBUG").empty()) flags |= D3D11_CREATE_DEVICE_DEBUG;
    IDXGIAdapter1 *chosen = choose_adapter();
    if (g_only_warp) release(chosen);
    const bool warp = !chosen && (g_only_warp || os::env("PS2_NATIVE_ADAPTER") == "warp");
    const HRESULT made = D3D11CreateDevice(chosen, chosen ? D3D_DRIVER_TYPE_UNKNOWN : warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, want, 2, D3D11_SDK_VERSION, &g_dev, &got, &g_ctx);
    release(chosen);
    if (FAILED(made)) {
        std::fprintf(stderr, "[native] no Direct3D 11 device\n");
        return false;
    }
    name_adapter();
    if (g_hwnd) {
        IDXGIDevice *dxgi = nullptr;
        IDXGIAdapter *adapter = nullptr;
        IDXGIFactory *factory = nullptr;
        g_dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi));
        if (dxgi) dxgi->GetAdapter(&adapter);
        if (adapter) adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void **>(&factory));
        if (factory) {
            DXGI_SWAP_CHAIN_DESC d{};
            d.BufferCount = 2;
            d.BufferDesc.Width = g_win_w, d.BufferDesc.Height = g_win_h, d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            d.OutputWindow = g_hwnd;
            d.SampleDesc.Count = 1;
            d.Windowed = TRUE;
            d.SwapEffect = static_cast<DXGI_SWAP_EFFECT>(4);  // DXGI_SWAP_EFFECT_FLIP_DISCARD: the old copying kind showed nothing in this window
            if (FAILED(factory->CreateSwapChain(g_dev, &d, &g_swap))) std::fprintf(stderr, "[native] no swap chain for the window\n");
            else factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
        }
        release(factory), release(adapter), release(dxgi);
        make_back();
    }
    if (g_opt.rov) {
        // D3D11_FEATURE_DATA_D3D11_OPTIONS2 (feature 14), which not every SDK's header has
        struct {
            BOOL stencil_ref, typed_uav_load, rovs;
            UINT conservative, tiled;
            BOOL map_default, standard_swizzle, unified;
        } o2{};
        D3D11_FEATURE_DATA_D3D11_OPTIONS o{};
        g_ord = SUCCEEDED(g_dev->CheckFeatureSupport(static_cast<D3D11_FEATURE>(14), &o2, sizeof o2)) && o2.rovs && SUCCEEDED(g_dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)) &&
                o.MapNoOverwriteOnDynamicBufferSRV;
    }
    g_lists = !g_ord && g_opt.lists;
    if (g_lists) g_ord = true;
    pack::open();
    if (!g_ord && (pack::any() || g_aniso)) std::fprintf(stderr, "[native] PS2_NATIVE_ROV=old draws without texture packs and PS2_ANISO\n");
    g_fine = g_ord && (pack::any() || g_aniso);
    if (g_lists && (g_opt.log || g_opt.stats)) std::fprintf(stderr, "[native] no rasterizer ordered views: the order is kept with lists\n");
    if (!make_shaders()) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = kVbBytes, bd.Usage = D3D11_USAGE_DYNAMIC, bd.BindFlags = D3D11_BIND_SHADER_RESOURCE, bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE, bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    g_dev->CreateBuffer(&bd, nullptr, &g_vb);
    if (g_vb) {
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        vd.Format = DXGI_FORMAT_R32_TYPELESS, vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX, vd.BufferEx.NumElements = kVbBytes / 4, vd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        g_dev->CreateShaderResourceView(g_vb, &vd, &g_vb_srv);
        D3D11_FEATURE_DATA_D3D11_OPTIONS o{};
        g_append = SUCCEEDED(g_dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)) && o.MapNoOverwriteOnDynamicBufferSRV;
    }
    bd.MiscFlags = 0;
    if (g_ord) {
        D3D11_BUFFER_DESC d = bd;
        d.ByteWidth = kBatchRing * sizeof(BatchConst), d.BindFlags = D3D11_BIND_SHADER_RESOURCE, d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, d.StructureByteStride = sizeof(BatchConst);
        g_dev->CreateBuffer(&d, nullptr, &g_batch_buf);
        if (g_batch_buf) g_dev->CreateShaderResourceView(g_batch_buf, nullptr, &g_batch_srv);
        d.ByteWidth = kHeapOwn * 4, d.Usage = D3D11_USAGE_DEFAULT, d.CPUAccessFlags = 0, d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, d.StructureByteStride = 0;
        g_heap_texels = kHeapOwn;
        if (pack::any()) {
            // PS2_TEXTURES_VRAM: how many MB of the card the pack may take (1024 without it, less where the card does not give that)
            const int mb = std::atoi(os::env("PS2_TEXTURES_VRAM").c_str());
            for (u32 more = static_cast<u32>(std::clamp(mb > 0 ? mb : 1024, 64, 1900)) << 18; !g_heap && more >= (64u << 18); more /= 2) {
                d.ByteWidth = (kHeapOwn + more) * 4;
                if (SUCCEEDED(g_dev->CreateBuffer(&d, nullptr, &g_heap))) g_heap_texels = kHeapOwn + more;
            }
            d.ByteWidth = kHeapOwn * 4;
        }
        if (!g_heap) g_dev->CreateBuffer(&d, nullptr, &g_heap);
        g_pack_texels = 0;
        if (g_heap) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R32_TYPELESS, vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX, vd.BufferEx.NumElements = g_heap_texels, vd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
            g_dev->CreateShaderResourceView(g_heap, &vd, &g_heap_srv);
        }
        g_heap_free = {{0u, g_heap_texels}};
        if (!g_batch_srv || !g_heap_srv) return false;
        if (g_lists) {
            d.ByteWidth = kEntries * 16, d.BindFlags = D3D11_BIND_UNORDERED_ACCESS, d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, d.StructureByteStride = 16;
            ID3D11Buffer *b = nullptr;
            g_dev->CreateBuffer(&d, nullptr, &b);
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER, ud.Buffer.NumElements = kEntries, ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_COUNTER;
            if (b) g_dev->CreateUnorderedAccessView(b, &ud, &g_entries);
            release(b);
            if (!g_entries) return false;
        }
    }
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.ByteWidth = 16;
    g_dev->CreateBuffer(&bd, nullptr, &g_cb_vs);
    bd.ByteWidth = sizeof(PsConst);
    g_dev->CreateBuffer(&bd, nullptr, &g_cb_ps);
    bd.ByteWidth = sizeof(QuadConst);
    g_dev->CreateBuffer(&bd, nullptr, &g_cb_quad);
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID, rd.CullMode = D3D11_CULL_NONE, rd.DepthClipEnable = FALSE, rd.ScissorEnable = TRUE;
    g_dev->CreateRasterizerState(&rd, &g_rs);
    rd.ScissorEnable = FALSE;
    g_dev->CreateRasterizerState(&rd, &g_rs_plain);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&sd, &g_linear);
    g_blend_off = make_blend(false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15);
    g_blend_none = make_blend(false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 0);
    g_blend_over = make_blend(true, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, 15);
    D3D11_DEPTH_STENCIL_DESC dd{};
    g_dev->CreateDepthStencilState(&dd, &g_ds_off);
    dd.DepthEnable = true, dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    g_dev->CreateDepthStencilState(&dd, &g_ds_always);
    g_stage_rgba = make_texture(kMaxSide, kMaxSide, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    g_stage_u32 = make_texture(kMaxSide, kMaxSide, DXGI_FORMAT_R32_UINT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    g_zscratch = make_texture(kMaxSide, kMaxSide, DXGI_FORMAT_R32_UINT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    g_one = make_texture(kMaxSide, kMaxSide, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (!g_stage_rgba || !g_stage_u32 || !g_zscratch || !g_one || !make_copies(1024)) return false;
    g_dev->CreateRenderTargetView(g_zscratch, nullptr, &g_zscratch_rtv);
    g_dev->CreateShaderResourceView(g_zscratch, nullptr, &g_zscratch_srv);
    g_dev->CreateRenderTargetView(g_one, nullptr, &g_one_rtv);
    g_dev->CreateShaderResourceView(g_one, nullptr, &g_one_srv);
    return g_vb_srv && g_cb_ps;
}

// a helper pass: a rectangle with one of the small pixel shaders. Leaves nothing bound that a batch relies on.
void quad_pass(ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, u32 tw, u32 th, ID3D11PixelShader *ps, ID3D11ShaderResourceView *srv, const QuadConst &qc, ID3D11BlendState *blend,
               ID3D11DepthStencilState *ds, ID3D11ShaderResourceView *srv1 = nullptr, const PsConst *pc = nullptr, float factor = 1.0f) {
    flush_group();
    g_bound.valid = false;
    ID3D11ShaderResourceView *none[2] = {nullptr, nullptr};
    g_ctx->PSSetShaderResources(0, 2, none);
    g_ctx->OMSetRenderTargets(1, &rtv, dsv);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(tw), static_cast<float>(th), 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(g_rs_plain);
    const float factors[4] = {factor, factor, factor, factor};
    g_ctx->OMSetBlendState(blend, factors, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(ds, 0);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_ctx->Map(g_cb_quad, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &qc, sizeof qc);
        g_ctx->Unmap(g_cb_quad, 0);
    }
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_ctx->VSSetShader(g_vs_quad, nullptr, 0);
    g_ctx->VSSetConstantBuffers(0, 1, &g_cb_quad);
    g_ctx->PSSetShader(ps, nullptr, 0);
    g_ctx->PSSetShaderResources(0, 1, &srv);
    if (srv1) g_ctx->PSSetShaderResources(1, 1, &srv1);
    if (pc) {
        if (SUCCEEDED(g_ctx->Map(g_cb_ps, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, pc, sizeof *pc);
            g_ctx->Unmap(g_cb_ps, 0);
        }
        g_ctx->PSSetConstantBuffers(0, 1, &g_cb_ps);
    } else {
        g_ctx->PSSetConstantBuffers(0, 1, &g_cb_quad);
    }
    g_ctx->PSSetSamplers(0, 1, &g_linear);
    g_ctx->Draw(4, 0);
    g_ctx->PSSetShaderResources(0, 2, none);
    ID3D11RenderTargetView *no_rtv = nullptr;
    g_ctx->OMSetRenderTargets(1, &no_rtv, nullptr);
}

// ---------------------------------------------------------------------------------------------------------------- graphics memory
u8 *g_mem = nullptr;
std::vector<u32> g_swizzle;
const u32 *g_off[6] = {};  // by layout: CT32, CT16, CT16S, Z32, Z16, Z16S
const u32 *g_off8 = nullptr, *g_off4 = nullptr;
constexpr u32 kMemMask = kMemorySize - 1;

enum Layout { kC32 = 0, kC16, kC16S, kZ32, kZ16, kZ16S };
bool half_layout(int l) { return l != kC32 && l != kZ32; }

bool g_halves_pair = false;

void build_tables() {
    g_mem = memory();
    swizzle_tables(g_swizzle);
    const u32 *p = g_swizzle.data();
    g_off[kC32] = p, p += 32 * 64;
    g_off[kZ32] = p, p += 32 * 64;
    g_off[kC16] = p, p += 64 * 64;
    g_off[kC16S] = p, p += 64 * 64;
    g_off[kZ16] = p, p += 64 * 64;
    g_off[kZ16S] = p, p += 64 * 64;
    g_off8 = p, p += 64 * 128;
    g_off4 = p;
    // What the channel shuffle rests on: in a 16-bit page, the pixel eight to the right of one in the left half of a 16-pixel column is the
    // upper half of the same four bytes.
    g_halves_pair = true;
    for (u32 y = 0; y < 64; ++y)
        for (u32 x = 0; x < 64; ++x)
            if ((x & 15u) >= 8 && (g_off[kC16][y * 64 + x] != g_off[kC16][y * 64 + x - 8] + 2 || (g_off[kC16][y * 64 + x - 8] & 3u))) g_halves_pair = false;
}

inline u32 bwp(u32 bw) { return bw ? bw : 1; }
// byte address of a pixel of a 32-bit or 16-bit layout
inline u32 addr(int layout, u32 bp, u32 bw, u32 x, u32 y) {
    if (half_layout(layout)) return (bp * 256 + ((x >> 6) + (y >> 6) * bwp(bw)) * 8192 + g_off[layout][(y & 63) * 64 + (x & 63)]) & kMemMask;
    return (bp * 256 + ((x >> 6) + (y >> 5) * bwp(bw)) * 8192 + g_off[layout][(y & 31) * 64 + (x & 63)]) & kMemMask;
}
inline u32 get32(u32 a) {
    u32 v;
    std::memcpy(&v, g_mem + a, 4);
    return v;
}
inline void put32(u32 a, u32 v) { std::memcpy(g_mem + a, &v, 4); }
inline u32 get16(u32 a) {
    u16 v;
    std::memcpy(&v, g_mem + a, 2);
    return v;
}
inline void put16(u32 a, u32 v) {
    const u16 w = static_cast<u16>(v);
    std::memcpy(g_mem + a, &w, 2);
}

int color_layout(u32 psm) { return psm == PSMCT16 ? kC16 : psm == PSMCT16S ? kC16S : kC32; }
int depth_layout(u32 psm) { return psm == PSMZ16 ? kZ16 : psm == PSMZ16S ? kZ16S : kZ32; }
u32 psm_bits(u32 psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

// The 256-byte blocks of graphics memory, each with the count of changes when it last changed: a texture taken from memory is good
// while none of its blocks changed.
u32 g_block_gen[16384] = {};
u32 g_gen = 1;

// the blocks a rectangle of a buffer in format psm lies in
void rect_blocks(u32 psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h, std::vector<u32> &out) {
    out.clear();
    if (!w || !h) return;
    u32 bwx, bhy, pw, ph;  // block and page size in pixels
    switch (psm) {
    case PSMT8: bwx = 16, bhy = 16, pw = 128, ph = 64; break;
    case PSMT4: bwx = 32, bhy = 16, pw = 128, ph = 128; break;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: bwx = 16, bhy = 8, pw = 64, ph = 64; break;
    default: bwx = 8, bhy = 8, pw = 64, ph = 32; break;
    }
    const u32 per_row = std::max<u32>(1, bw * 64 / pw);
    for (u32 y = y0 / bhy * bhy; y < y0 + h; y += bhy)
        for (u32 x = x0 / bwx * bwx; x < x0 + w; x += bwx) {
            u32 a = bp * 256 + ((x / pw) + (y / ph) * per_row) * 8192;
            switch (psm) {
            case PSMT8: a += g_off8[(y & 63) * 128 + (x & 127)]; break;
            case PSMT4: a += g_off4[(y & 127) * 128 + (x & 127)] / 2; break;
            case PSMCT16: a += g_off[kC16][(y & 63) * 64 + (x & 63)]; break;
            case PSMCT16S: a += g_off[kC16S][(y & 63) * 64 + (x & 63)]; break;
            case PSMZ16: a += g_off[kZ16][(y & 63) * 64 + (x & 63)]; break;
            case PSMZ16S: a += g_off[kZ16S][(y & 63) * 64 + (x & 63)]; break;
            case PSMZ32: case PSMZ24: a += g_off[kZ32][(y & 31) * 64 + (x & 63)]; break;
            default: a += g_off[kC32][(y & 31) * 64 + (x & 63)]; break;
            }
            out.push_back((a & kMemMask) >> 8);
        }
}

void touch_blocks(const std::vector<u32> &blocks) {
    ++g_gen;
    for (const u32 b : blocks) g_block_gen[b] = g_gen;
}
void touch_bytes(u32 a, u32 b) {
    ++g_gen;
    for (u32 k = a >> 8; k < (b + 255) >> 8; ++k) g_block_gen[k & 16383] = g_gen;
}

// first and one past the last byte of the pages a rectangle lies in (not wrapped: b may pass the end of memory)
void rect_bytes(u32 psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h, u32 &a, u32 &b) {
    const u32 bits = psm_bits(psm);
    const bool direct8 = psm == PSMT8, direct4 = psm == PSMT4;
    const u32 pw = direct8 || direct4 ? 128 : 64, ph = direct4 ? 128 : (direct8 || bits == 16) ? 64 : 32;
    const u32 per_row = std::max<u32>(1, bw * 64 / pw);
    a = bp * 256 + ((x0 / pw) + (y0 / ph) * per_row) * 8192;
    b = bp * 256 + (((x0 + w - 1) / pw) + ((y0 + h - 1) / ph) * per_row + 1) * 8192;
    if (y0 / ph != (y0 + h - 1) / ph) a = bp * 256 + (y0 / ph) * per_row * 8192;  // more than one row of pages: from the row's start
}

// ---------------------------------------------------------------------------------------------------------------- buffers on the card
// A frame or depth buffer the game draws into (a depth buffer of the ordered path is made like a colour one: the number's four bytes). Its rows of pages (32 pixels high, 64 in the 16-bit formats) are each either on the card
// (`have`), and then perhaps newer there than in graphics memory (`dirty`), or only in graphics memory.
struct Target {
    bool depth = false;
    u32 bp = 0, bw = 0;
    int layout = kC32;
    u32 psm = 0;
    u32 w = 0, h = 0;  // in GS pixels
    u32 s = 1;         // the card's pixels to a GS pixel, each way
    ID3D11Texture2D *tex = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11UnorderedAccessView *uav = nullptr;
    ID3D11DepthStencilView *dsv = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    u64 have = 0, dirty = 0;
    // Pages of a dirty row that another buffer has taken over since (it holds or wrote those bytes): they are not this buffer's any more.
    // Such a row is not in `have`; its other pages are still newer here than in memory.
    u32 gone[64] = {};
    u64 stamp = 0;     // changes whenever what the card holds for it may have changed
    bool z32 = false;  // a 32-bit depth format was drawn: all four bytes go back to memory
    u64 used = 0;      // the frame it was last drawn into or read
    u32 row_height() const { return half_layout(layout) ? 64 : 32; }
    u32 row_bytes() const { return bwp(bw) * 8192; }
    u32 base() const { return bp * 256; }
    u32 rows() const { return std::min<u32>(h / row_height(), 64); }
};
std::vector<std::unique_ptr<Target>> g_targets;
u64 g_frame = 0;

inline u32 page_mask(u32 bw) { return bwp(bw) >= 32 ? ~0u : (1u << bwp(bw)) - 1u; }
u64 row_mask(s32 r0, s32 r1) {  // r0 to r1, both counted
    r0 = std::max(r0, 0), r1 = std::min(r1, 63);
    if (r0 > r1) return 0;
    const u64 upto = r1 == 63 ? ~0ull : (1ull << (r1 + 1)) - 1;
    return upto & ~((1ull << r0) - 1);
}
// the rows of t that share bytes with [a, b)
u64 rows_touching(const Target &t, u32 a, u32 b) {
    const u32 base = t.base(), rb = t.row_bytes();
    if (b <= base) return 0;
    const s32 r0 = a <= base ? 0 : static_cast<s32>((a - base) / rb), r1 = static_cast<s32>((b - 1 - base) / rb);
    return row_mask(r0, r1) & row_mask(0, static_cast<s32>(t.rows()) - 1);
}
void rows_span(u64 rows, s32 &r0, s32 &r1) {
    r0 = static_cast<s32>(__builtin_ctzll(rows));
    r1 = 63 - static_cast<s32>(__builtin_clzll(rows));
}
void rows_bytes(const Target &t, u64 rows, u32 &a, u32 &b) {
    s32 r0, r1;
    rows_span(rows, r0, r1);
    a = t.base() + static_cast<u32>(r0) * t.row_bytes();
    b = t.base() + static_cast<u32>(r1 + 1) * t.row_bytes();
}

u64 g_stamp = 0;
void free_target(Target &t) {
    flush_group();
    t.stamp = ++g_stamp;
    release(t.rtv), release(t.uav), release(t.dsv), release(t.srv), release(t.tex);
}

bool alloc_target(Target &t, u32 h) {
    free_target(t);
    t.w = bwp(t.bw) * 64, t.h = h;
    t.z32 = g_ord && t.depth && t.layout == kZ32;  // (whole numbers: all four bytes are always right)
    if (t.depth && !g_ord) {
        t.tex = make_texture(t.w * t.s, t.h * t.s, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        if (!t.tex) return false;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT, dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        g_dev->CreateDepthStencilView(t.tex, &dv, &t.dsv);
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT, sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, sv.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(t.tex, &sv, &t.srv);
    } else {
        t.tex = make_texture(t.w * t.s, t.h * t.s, g_ord ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (g_ord ? D3D11_BIND_UNORDERED_ACCESS : 0));
        if (!t.tex) return false;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM, rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        g_dev->CreateRenderTargetView(t.tex, &rv, &t.rtv);
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, sv.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(t.tex, &sv, &t.srv);
        if (g_ord) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R32_UINT, uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            g_dev->CreateUnorderedAccessView(t.tex, &uv, &t.uav);
        }
    }
    t.have = t.dirty = 0;
    std::memset(t.gone, 0, sizeof t.gone);
    t.stamp = ++g_stamp;
    if (t.h > g_copy_h) make_copies(kMaxSide), g_bound.valid = false;
    return true;
}

void map_failed(const char *what) { std::fprintf(stderr, "[native] %s: the card gave no memory\n", what); }

// Lines y0 to y1 of a colour buffer as a texture of one-to-one pixels, at the same place: the buffer itself, or at a larger scale a
// reduced copy.
ID3D11Texture2D *one_to_one(const Target &t, u32 y0, u32 y1) {
    if (t.s == 1) return t.tex;
    QuadConst qc{{-1.0f, 1.0f - 2.0f * static_cast<float>(y0) / kMaxSide, -1.0f + 2.0f * static_cast<float>(t.w) / kMaxSide, 1.0f - 2.0f * static_cast<float>(y1) / kMaxSide}, {static_cast<float>(t.s), 0, 0, 0}};
    quad_pass(g_one_rtv, nullptr, kMaxSide, kMaxSide, t.depth ? g_ps_point_down : g_ps_down, t.srv, qc, g_blend_off, g_ds_off);
    return g_one;
}

// GS pixels x0..x1, y0..y1 of a colour buffer from `pixels` (one to one, `pitch` of them a line).
void put_pixels(Target &t, u32 x0, u32 y0, u32 x1, u32 y1, const u32 *pixels, u32 pitch) {
    const D3D11_BOX box{x0, y0, 0, x1, y1, 1};
    if (t.s == 1) {
        for_copy()->UpdateSubresource(t.tex, 0, &box, pixels, pitch * 4, 0);
        return;
    }
    for_copy()->UpdateSubresource(g_one, 0, &box, pixels, pitch * 4, 0);
    const float fw = static_cast<float>(t.w), fh = static_cast<float>(t.h), l = static_cast<float>(x0), tp = static_cast<float>(y0), r = static_cast<float>(x1), b = static_cast<float>(y1);
    const QuadConst qc{{-1.0f + 2.0f * l / fw, 1.0f - 2.0f * tp / fh, -1.0f + 2.0f * r / fw, 1.0f - 2.0f * b / fh}, {l, tp, r, b}};
    quad_pass(t.rtv, nullptr, t.w * t.s, t.h * t.s, g_ps_up, g_one_srv, qc, g_blend_off, g_ds_off);
}

// Rows of a buffer from the card into graphics memory.
void flush_rows(Target &t, u64 rows) {
    rows &= t.dirty;
    if (!rows) return;
    u64 whole = 0;  // rows with pages that are still this buffer's
    for (s32 r = 0; r < 64; ++r)
        if (((rows >> r) & 1) && (t.gone[r] & page_mask(t.bw)) != page_mask(t.bw)) whole |= 1ull << r;
    if (!whole) {
        for (s32 r = 0; r < 64; ++r)
            if ((rows >> r) & 1) t.gone[r] = 0;
        t.dirty &= ~rows;
        return;
    }
    Timed timed(kTimeBack);
    s32 r0, r1;
    rows_span(rows, r0, r1);
    const u32 rh = t.row_height(), y0 = static_cast<u32>(r0) * rh, y1 = std::min<u32>(static_cast<u32>(r1 + 1) * rh, t.h);
    g_n.readbacks++, g_n.readback_pixels += static_cast<u64>(t.w) * (y1 - y0);
    NLOG("back %s %X bw %u layout %d rows %d-%d", t.depth ? "depth" : "colour", t.bp, t.bw, t.layout, r0, r1);
    ID3D11Texture2D *stage = t.depth && !g_ord ? g_stage_u32 : g_stage_rgba;
    const D3D11_BOX box{0, y0, 0, t.w, y1, 1};
    if (t.depth && !g_ord) {
        // through a whole-number copy: a depth texture cannot be copied in part
        QuadConst qc{{-1.0f, 1.0f - 2.0f * static_cast<float>(y0) / kMaxSide, -1.0f + 2.0f * static_cast<float>(t.w) / kMaxSide, 1.0f - 2.0f * static_cast<float>(y1) / kMaxSide}, {static_cast<float>(t.s), 0, 0, 0}};
        quad_pass(g_zscratch_rtv, nullptr, kMaxSide, kMaxSide, g_ps_depth_out, t.srv, qc, g_blend_off, g_ds_off);
        for_copy()->CopySubresourceRegion(stage, 0, 0, 0, 0, g_zscratch, 0, &box);
    } else {
        for_copy()->CopySubresourceRegion(stage, 0, 0, 0, 0, one_to_one(t, y0, y1), 0, &box);
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(stage, 0, D3D11_MAP_READ, 0, &m))) {
        map_failed("read back");
        return;
    }
    const bool is16 = half_layout(t.layout);
    for (s32 r = r0; r <= r1; ++r) {
        if (!((rows >> r) & 1)) continue;
        const u32 gone = t.gone[r];
        t.gone[r] = 0;
        for (u32 y = static_cast<u32>(r) * rh; y < std::min<u32>(static_cast<u32>(r + 1) * rh, t.h); ++y) {
            const u32 *src = reinterpret_cast<const u32 *>(static_cast<const u8 *>(m.pData) + static_cast<std::size_t>(y - y0) * m.RowPitch);
            if (!is16) {
                const bool keep_top = t.depth && !t.z32;
                for (u32 x = 0; x < t.w; ++x) {
                    if ((gone >> (x >> 6)) & 1u) continue;
                    const u32 a = addr(t.layout, t.bp, t.bw, x, y);
                    put32(a, keep_top ? (get32(a) & 0xFF000000u) | (src[x] & 0xFFFFFFu) : src[x]);
                }
            } else if (t.depth) {
                for (u32 x = 0; x < t.w; ++x)
                    if (!((gone >> (x >> 6)) & 1u)) put16(addr(t.layout, t.bp, t.bw, x, y), std::min<u32>(src[x], 0xFFFFu));
            } else {
                for (u32 x = 0; x < t.w; ++x) {
                    if ((gone >> (x >> 6)) & 1u) continue;
                    const u32 c = src[x];
                    put16(addr(t.layout, t.bp, t.bw, x, y), ((c >> 3) & 0x1Fu) | (((c >> 11) & 0x1Fu) << 5) | (((c >> 19) & 0x1Fu) << 10) | ((c & 0x80000000u) ? 0x8000u : 0u));
                }
            }
        }
    }
    g_ctx->Unmap(stage, 0);
    t.dirty &= ~rows;
    u32 a, b;
    rows_bytes(t, rows, a, b);
    touch_bytes(a, b);
}

// What any buffer on the card has newer than graphics memory in [a, b): into memory.
void sync_bytes(u32 a, u32 b, const Target *but = nullptr) {
    for (auto &t : g_targets)
        if (t->dirty && t.get() != but)
            if (const u64 rows = rows_touching(*t, a, b) & t->dirty) flush_rows(*t, rows);
}
void sync_all() {
    for (auto &t : g_targets) flush_rows(*t, t->dirty);
}

// Graphics memory in [a, b) changed (an upload, a copy): no buffer on the card has those rows any more. Call sync_bytes first.
void forget_bytes(u32 a, u32 b) {
    for (auto &t : g_targets)
        if (const u64 cut = rows_touching(*t, a, b) & t->have) t->have &= ~cut, t->stamp = ++g_stamp;
}

std::vector<u32> g_scratch;

// Rows of a colour buffer that other colour buffers of the same pixel layout hold newer than graphics memory: page by page on the card,
// without the way through memory. The other buffer keeps them (prepare_rows drops them there when this one is drawn into).
// Returns the rows that still have to come from memory.
// The buffer that holds the page at byte `at` newer than memory, for a colour buffer of pixel layout `layout`: another colour buffer of that
// layout, or for 32-bit colour a 32-bit depth buffer whose four bytes are all on the card.
Target *page_source(const Target *self, int layout, u32 at, u32 &x, u32 &y) {
    const u32 rh = half_layout(layout) ? 64 : 32;
    for (auto &o : g_targets) {
        if (o.get() == self || !o->dirty || at < o->base() || (self && o->s != self->s && !o->depth)) continue;  // colour at another scale: through memory
        if (o->depth ? !(layout == kC32 && o->layout == kZ32 && o->z32 && g_lut_srv) : o->layout != layout) continue;
        const u32 page = (at - o->base()) / 8192, orow = page / bwp(o->bw);
        if (orow >= o->rows() || !((o->dirty >> orow) & 1) || ((o->gone[orow] >> (page % bwp(o->bw))) & 1u)) continue;
        x = (page % bwp(o->bw)) * 64, y = orow * rh;
        return o.get();
    }
    return nullptr;
}

// One page of a colour buffer from the buffer page_source named.
void move_page(Target &t, s32 r, u32 k, Target &from, u32 sx, u32 sy) {
    const u32 rh = t.row_height(), dx = k * 64, dy = static_cast<u32>(r) * rh;
    if (from.depth) {
        const float l = -1.0f + 2.0f * static_cast<float>(dx) / static_cast<float>(t.w), tp = 1.0f - 2.0f * static_cast<float>(dy) / static_cast<float>(t.h);
        const QuadConst qc{{l, tp, l + 128.0f / static_cast<float>(t.w), tp - 2.0f * static_cast<float>(rh) / static_cast<float>(t.h)}, {static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(t.s), static_cast<float>(from.s)}};
        quad_pass(t.rtv, nullptr, t.w * t.s, t.h * t.s, g_ord ? g_ps_number_as_colour : g_ps_depth_as_colour, from.srv, qc, g_blend_off, g_ds_off, g_lut_srv);
        g_n.converted_pages++;
        return;
    }
    const D3D11_BOX box{sx * t.s, sy * t.s, 0, (sx + 64) * t.s, (sy + rh) * t.s, 1};
    for_copy()->CopySubresourceRegion(t.tex, 0, dx * t.s, dy * t.s, 0, from.tex, 0, &box);
}

u64 move_rows(Target &t, u64 rows) {
    if (t.depth || !g_opt.moves) return rows;
    const u32 rh = t.row_height(), bw = bwp(t.bw);
    u64 left = rows;
    Target *run_of = nullptr;
    s32 run_from = 0, run_to = 0;
    const auto send = [&] {
        if (!run_of) return;
        const Target &o = *run_of;
        const float fh = static_cast<float>(t.h);
        const QuadConst qc{{-1.0f, 1.0f - 2.0f * static_cast<float>(static_cast<u32>(run_from) * rh) / fh, -1.0f + 2.0f * static_cast<float>(bw * 64) / static_cast<float>(t.w), 1.0f - 2.0f * static_cast<float>(static_cast<u32>(run_to) * rh) / fh},
                           {static_cast<float>((static_cast<s32>(t.base()) - static_cast<s32>(o.base())) / 8192), static_cast<float>(bw + 64 * bwp(o.bw)), static_cast<float>(t.s + 16 * o.s), o.depth ? 1.0f : rh == 64 ? 2.0f : 0.0f}};
        quad_pass(t.rtv, nullptr, t.w * t.s, t.h * t.s, g_ps_pages, o.srv, qc, g_blend_off, g_ds_off, g_lut_srv);
        if (o.depth) g_n.converted_pages += static_cast<u64>(run_to - run_from) * bw;
        run_of = nullptr;
    };
    for (s32 r = 0; r < 64; ++r) {
        if (!((rows >> r) & 1)) continue;
        struct Source {
            Target *o;
            u32 x, y;
        } from[64];
        bool all = true;
        for (u32 k = 0; k < bw && all; ++k) {
            const u32 at = t.base() + (static_cast<u32>(r) * bw + k) * 8192;
            from[k].o = page_source(&t, t.layout, at, from[k].x, from[k].y);
            all = from[k].o != nullptr;
        }
        if (!all) continue;
        bool one = g_ord && !((t.bp ^ from[0].o->bp) & 31u);
        for (u32 k = 1; k < bw && one; ++k) one = from[k].o == from[0].o;
        // rows that come from one buffer: together, and in one pass
        if (one && run_of == from[0].o && run_to == r) {
            ++run_to;
        } else {
            send();
            if (one) run_of = from[0].o, run_from = r, run_to = r + 1;
            else
                for (u32 k = 0; k < bw; ++k) move_page(t, r, k, *from[k].o, from[k].x, from[k].y);
        }
        g_n.moved_rows++;
        t.have |= 1ull << r;
        left &= ~(1ull << r);
    }
    send();
    return left;
}

// Rows of a buffer from graphics memory onto the card.
// One page of a buffer from graphics memory onto the card.
void load_page(Target &t, s32 r, u32 k) {
    Timed timed(kTimeLoad);
    const u32 rh = t.row_height(), x0 = k * 64, y0 = static_cast<u32>(r) * rh, y1 = std::min<u32>(y0 + rh, t.h);
    if (y1 <= y0) return;
    g_n.loads++, g_n.load_pixels += 64ull * (y1 - y0);
    g_scratch.resize(64u * rh);
    const bool is16 = half_layout(t.layout);
    for (u32 y = y0; y < y1; ++y) {
        u32 *dst = g_scratch.data() + static_cast<std::size_t>(y - y0) * 64;
        for (u32 x = 0; x < 64; ++x) {
            const u32 a = addr(t.layout, t.bp, t.bw, x0 + x, y);
            if (!is16) dst[x] = get32(a) & (t.depth && !g_ord && t.psm == PSMZ24 ? 0xFFFFFFu : 0xFFFFFFFFu);
            else if (t.depth) dst[x] = get16(a);
            else {
                const u32 c = get16(a);
                dst[x] = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | ((c & 0x8000u) ? 0x80000000u : 0u);
            }
        }
    }
    const D3D11_BOX box{x0, y0, 0, x0 + 64, y1, 1};
    if (t.depth && !g_ord) {
        for_copy()->UpdateSubresource(g_zscratch, 0, &box, g_scratch.data(), 64 * 4, 0);
        const float fw = static_cast<float>(t.w), fh = static_cast<float>(t.h), l = static_cast<float>(x0), tp = static_cast<float>(y0), rt = l + 64.0f, bt = static_cast<float>(y1);
        QuadConst qc{{-1.0f + 2.0f * l / fw, 1.0f - 2.0f * tp / fh, -1.0f + 2.0f * rt / fw, 1.0f - 2.0f * bt / fh}, {l, tp, rt, bt}};
        quad_pass(nullptr, t.dsv, t.w * t.s, t.h * t.s, g_ps_depth_in, g_zscratch_srv, qc, g_blend_none, g_ds_always);
    } else {
        put_pixels(t, x0, y0, x0 + 64, y1, g_scratch.data(), 64);
    }
}

void load_rows(Target &t, u64 rows) {
    rows &= ~t.have & row_mask(0, static_cast<s32>(t.rows()) - 1);
    if (!rows) return;
    // rows that are still partly this buffer's: only the pages that went to another buffer come back
    for (s32 r = 0; r < 64; ++r) {
        if (!((rows >> r) & 1) || !((t.dirty >> r) & 1)) continue;
        for (u32 k = 0; k < bwp(t.bw); ++k) {
            if (!((t.gone[r] >> k) & 1u)) continue;
            const u32 at = t.base() + (static_cast<u32>(r) * bwp(t.bw) + k) * 8192;
            u32 sx = 0, sy = 0;
            Target *from = t.depth || !g_opt.moves ? nullptr : page_source(&t, t.layout, at, sx, sy);
            if (from) {
                move_page(t, r, k, *from, sx, sy);
            } else {
                sync_bytes(at, at + 8192, &t);
                load_page(t, r, k);
            }
        }
        g_n.partial_rows++;
        t.gone[r] = 0;
        t.have |= 1ull << r;
        rows &= ~(1ull << r);
    }
    if (!rows) return;
    rows = move_rows(t, rows);
    if (!rows) return;
    u32 a, b;
    rows_bytes(t, rows, a, b);
    sync_bytes(a, b);
    Timed timed(kTimeLoad);
    s32 r0, r1;
    rows_span(rows, r0, r1);
    const u32 rh = t.row_height(), y0 = static_cast<u32>(r0) * rh, y1 = std::min<u32>(static_cast<u32>(r1 + 1) * rh, t.h);
    g_n.loads++, g_n.load_pixels += static_cast<u64>(t.w) * (y1 - y0);
    NLOG("load %s %X bw %u layout %d rows %d-%d", t.depth ? "depth" : "colour", t.bp, t.bw, t.layout, r0, r1);
    g_scratch.resize(static_cast<std::size_t>(t.w) * (y1 - y0));
    const bool is16 = half_layout(t.layout);
    for (u32 y = y0; y < y1; ++y) {
        u32 *dst = g_scratch.data() + static_cast<std::size_t>(y - y0) * t.w;
        if (!is16) {
            const u32 mask = t.depth && !g_ord && t.psm == PSMZ24 ? 0xFFFFFFu : 0xFFFFFFFFu;
            for (u32 x = 0; x < t.w; ++x) dst[x] = get32(addr(t.layout, t.bp, t.bw, x, y)) & mask;
        } else if (t.depth) {
            for (u32 x = 0; x < t.w; ++x) dst[x] = get16(addr(t.layout, t.bp, t.bw, x, y));
        } else {
            for (u32 x = 0; x < t.w; ++x) {
                const u32 c = get16(addr(t.layout, t.bp, t.bw, x, y));
                dst[x] = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | ((c & 0x8000u) ? 0x80000000u : 0u);
            }
        }
    }
    const D3D11_BOX box{0, y0, 0, t.w, y1, 1};
    if (t.depth && !g_ord) {
        for_copy()->UpdateSubresource(g_zscratch, 0, &box, g_scratch.data(), t.w * 4, 0);
        // rows that are not asked for inside the span keep what they have: one rectangle per run of rows
        for (s32 r = r0; r <= r1;) {
            if (!((rows >> r) & 1)) {
                ++r;
                continue;
            }
            s32 e = r;
            while (e < r1 && ((rows >> (e + 1)) & 1)) ++e;
            const float top = static_cast<float>(static_cast<u32>(r) * rh), bottom = static_cast<float>(std::min<u32>(static_cast<u32>(e + 1) * rh, t.h));
            QuadConst qc{{-1.0f, 1.0f - 2.0f * top / static_cast<float>(t.h), 1.0f, 1.0f - 2.0f * bottom / static_cast<float>(t.h)}, {0, top, static_cast<float>(t.w), bottom}};
            quad_pass(nullptr, t.dsv, t.w * t.s, t.h * t.s, g_ps_depth_in, g_zscratch_srv, qc, g_blend_none, g_ds_always);
            r = e + 1;
        }
    } else {
        for (s32 r = r0; r <= r1; ++r) {
            if (!((rows >> r) & 1)) continue;
            const u32 top = static_cast<u32>(r) * rh, bottom = std::min<u32>(top + rh, t.h);
            put_pixels(t, 0, top, t.w, bottom, g_scratch.data() + static_cast<std::size_t>(top - y0) * t.w, t.w);
        }
    }
    t.have |= rows;
}

Target *find_target(bool depth, u32 bp, u32 bw, int layout) {
    for (auto &t : g_targets)
        if (t->depth == depth && t->bp == bp && t->bw == bw && t->layout == layout) return t.get();
    return nullptr;
}

Target *get_target(bool depth, u32 bp, u32 bw, int layout, u32 need_h) {
    Target *t = find_target(depth, bp, bw, layout);
    const u32 want = need_h > 1024 ? kMaxSide : 1024;
    if (!t) {
        g_targets.push_back(std::make_unique<Target>());
        t = g_targets.back().get();
        t->depth = depth, t->bp = bp, t->bw = bw, t->layout = layout, t->s = scale_for(bp, bw);
        if (!alloc_target(*t, want)) {
            g_targets.pop_back();
            return nullptr;
        }
        NLOG("new %s %X bw %u layout %d", depth ? "depth" : "colour", bp, bw, layout);
    } else if (t->h < want) {
        flush_rows(*t, t->dirty);
        if (!alloc_target(*t, want)) return nullptr;
    }
    t->used = g_frame;
    return t;
}

void drop_targets() {
    for (auto &t : g_targets) free_target(*t);
    g_targets.clear();
    g_bound.valid = false;
}

// Before a batch draws into rows of t. `cover`: the rows among them that the batch writes every pixel of.
void prepare_rows(Target &t, u64 rows, u64 cover, bool writes) {
    rows &= row_mask(0, static_cast<s32>(t.rows()) - 1);
    cover &= rows;
    if (!rows) return;
    // what is not here yet and not about to be written whole: from another buffer on the card, or from memory
    if (const u64 need = rows & ~cover & ~t.have) load_rows(t, need);
    if (writes) {
        u32 a, b;
        rows_bytes(t, rows, a, b);
        for (auto &o : g_targets) {
            if (o.get() == &t) continue;
            const u64 over = rows_touching(*o, a, b);
            if (!over) continue;
            if (u64 lost = over & o->dirty) {
                // A row of the other buffer that lies wholly in rows this one now holds or writes whole has nothing left to say: this buffer
                // has its bytes. The rest goes to memory first.
                u64 dead = 0;
                for (s32 r = 0; r < 64; ++r) {
                    if (!((lost >> r) & 1)) continue;
                    const u32 ra = o->base() + static_cast<u32>(r) * o->row_bytes(), rb = ra + o->row_bytes();
                    const u64 mine = rows_touching(t, ra, rb);
                    if (!mine || (mine & ~rows)) continue;
                    if (ra < t.base() + static_cast<u32>(__builtin_ctzll(mine)) * t.row_bytes() || rb > t.base() + static_cast<u32>(64 - __builtin_clzll(mine)) * t.row_bytes()) continue;
                    // held here means: written whole now, or the same pixel layout so that its pixels could come over on the card
                    const bool same = g_opt.moves && !t.depth && (o->depth ? t.layout == kC32 && o->layout == kZ32 && o->z32 && g_lut_srv : t.layout == o->layout);
                    if (!(mine & ~cover) ? g_opt.dead || same : same) dead |= 1ull << r;
                }
                g_n.dead_rows += static_cast<u64>(__builtin_popcountll(dead));
                o->dirty &= ~dead;
                lost &= ~dead;
                for (s32 r = 0; r < 64; ++r)
                    if ((dead >> r) & 1) o->gone[r] = 0;
                // The rest page by page: a page of the other buffer that lies wholly in rows this one holds is gone there, and the row
                // stays on the card with its other pages.
                if (lost && g_opt.pages && !((t.bp | o->bp) & 31u)) {
                    const u32 obw = bwp(o->bw);
                    const u32 all = page_mask(o->bw);
                    for (s32 r = 0; r < 64; ++r) {
                        if (!((lost >> r) & 1)) continue;
                        bool ok = true;
                        u32 gone = 0;
                        for (u32 k = 0; k < obw && ok; ++k) {
                            const u32 pa = o->base() + (static_cast<u32>(r) * obw + k) * 8192;
                            const u64 mine = rows_touching(t, pa, pa + 8192);
                            if (!(mine & rows) || ((o->gone[r] >> k) & 1u)) continue;  // not in what is written now, or gone before
                            if (pa < a || pa + 8192 > b) { ok = false; break; }
                            const bool same = g_opt.moves && !t.depth && (o->depth ? t.layout == kC32 && o->layout == kZ32 && o->z32 && g_lut_srv : t.layout == o->layout);
                            if ((mine & ~cover) && !same) ok = false;
                            gone |= 1u << k;
                        }
                        if (!ok) continue;
                        o->gone[r] |= gone;
                        lost &= ~(1ull << r);
                        g_n.gone_pages += static_cast<u64>(__builtin_popcount(gone));
                        if ((o->gone[r] & all) == all) o->dirty &= ~(1ull << r), o->gone[r] = 0;
                    }
                }
                if (lost) {
                    NLOG("  (drawing into %s %X bw %u layout %d rows %llX cover %llX takes rows %llX of the next)", t.depth ? "depth" : "colour", t.bp, t.bw, t.layout, static_cast<unsigned long long>(rows), static_cast<unsigned long long>(cover), static_cast<unsigned long long>(lost));
                    flush_rows(*o, lost);
                }
            }
            if (o->have & over) o->stamp = ++g_stamp;
            o->have &= ~over;
        }
    }
    if (writes) t.stamp = ++g_stamp;
    for (s32 r = 0; r < 64; ++r)
        if ((rows >> r) & 1) t.gone[r] = 0;
    t.have |= rows;
    if (writes) t.dirty |= rows;
}

// ---------------------------------------------------------------------------------------------------------------- registers
struct Regs {
    u64 prim = 0, prmode = 0, prmodecont = 1, rgbaq = 0, st = 0, uv = 0, fog = 0, texclut = 0, scanmsk = 0, texa = 0, fogcol = 0, dimx = 0, dthe = 0, colclamp = 1, pabe = 0;
    u64 bitbltbuf = 0, trxpos = 0, trxreg = 0, trxdir = 3;
    Context ctx[2] = {};
    float q = 1.0f;
} R;
u32 g_clut[512] = {};
u32 g_clut_cbp[2] = {~0u, ~0u};
u64 g_clut_hash = 0;

inline u64 mix(u64 h, u64 v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h *= 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 32);
}
u64 hash_bytes(const u8 *p, std::size_t n, u64 h) {
    if (n >= 64) {
        // four chains side by side: the multiplies of one do not wait for the other's
        u64 a = h, b = h ^ 0x9E3779B97F4A7C15ull, c = h ^ 0xC2B2AE3D27D4EB4Full, d = h ^ 0x165667B19E3779F9ull;
        for (; n >= 32; n -= 32, p += 32) {
            u64 v[4];
            std::memcpy(v, p, 32);
            a = (a ^ v[0]) * 0xFF51AFD7ED558CCDull, a ^= a >> 29;
            b = (b ^ v[1]) * 0xC4CEB9FE1A85EC53ull, b ^= b >> 31;
            c = (c ^ v[2]) * 0x9FB21C651E98DF25ull, c ^= c >> 28;
            d = (d ^ v[3]) * 0xD6E8FEB86659FD93ull, d ^= d >> 32;
        }
        h = mix(mix(a, b), mix(c, d));
    }
    for (; n >= 8; n -= 8, p += 8) {
        u64 v;
        std::memcpy(&v, p, 8);
        h = mix(h, v);
    }
    u64 v = 0;
    if (n) std::memcpy(&v, p, n), h = mix(h, v);
    return h;
}

inline u32 eff_prim() { return static_cast<u32>((R.prmodecont & 1u) ? R.prim : (R.prim & 7u) | (R.prmode & ~7ull)); }

// ---------------------------------------------------------------------------------------------------------------- textures from memory
struct TexEntry {
    ID3D11Texture2D *tex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    u32 heap = 0, texels = 0;  // where it lies in g_heap instead
    u32 levels = 1;
    u32 max_alpha = 255;  // the largest alpha any of its texels has
    u64 used = 0;
    // for texture packs
    bool named = false;
    u64 name = 0;
    pack::File *file = nullptr;  // what is drawn in its place
    u64 seen_at = 0;             // for the dump: the frame it was last drawn in, while its texels wait to be written
    u32 psm = 0, bp = 0, full_w = 0, full_h = 0;
    std::vector<u32> texels_kept;
};
std::unordered_map<u64, TexEntry> g_textures;  // by what they were made from, contents included

struct TexBinding {
    TexEntry *entry = nullptr;
    u32 checked = 0;
    std::vector<u32> blocks;
};
std::unordered_map<u64, TexBinding> g_bindings;  // by the registers alone

u32 expand16(u32 c, u32 ta0, u32 ta1, bool aem) {
    const u32 r = (c & 0x1Fu) << 3, g = ((c >> 5) & 0x1Fu) << 3, b = ((c >> 10) & 0x1Fu) << 3;
    const u32 a = (c & 0x8000u) ? ta1 : (aem && !(c & 0x7FFFu)) ? 0u : ta0;
    return r | (g << 8) | (b << 16) | (a << 24);
}

// One level of a texture out of graphics memory, as the colours the pixel pipeline starts from (raster.cpp, fetch).
void leave_card(pack::File &f);
void free_texture(TexEntry &t) {
    if (!t.texels_kept.empty()) pack::dump_left_out(t.psm, t.full_w, t.full_h, t.bp, "gone after a few frames (a film, or made anew all the time)");
    if (t.texels) {
        flush_group();
        heap_give(t.heap, t.texels);
        t.texels = 0;
    }
    release(t.srv), release(t.tex);
}
void drop_textures() {
    pack::for_all([](pack::File &f) { leave_card(f); });
    for (auto &t : g_textures) free_texture(t.second);
    g_textures.clear();
    g_bindings.clear();
}

void decode_level(u32 psm, u32 bp, u32 bw, u32 w, u32 h, u32 cpsm, u32 csa, u32 *out) {
    const u32 ta0 = static_cast<u32>(R.texa) & 0xFFu, ta1 = static_cast<u32>(R.texa >> 32) & 0xFFu;
    const bool aem = (R.texa >> 15) & 1u;
    const bool clut32 = cpsm == PSMCT32 || cpsm == PSMCT24;
    g_n.decodes++, g_n.decode_pixels += static_cast<u64>(w) * h;
    Timed timed(kTimeDecode);
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x) {
            u32 c;
            switch (psm) {
            case PSMCT32: c = get32(addr(kC32, bp, bw, x, y)); break;
            case PSMZ32: c = get32(addr(kZ32, bp, bw, x, y)); break;
            case PSMCT24: c = get32(addr(kC32, bp, bw, x, y)) & 0xFFFFFFu, c |= ((aem && !c) ? 0u : ta0) << 24; break;
            case PSMZ24: c = get32(addr(kZ32, bp, bw, x, y)) & 0xFFFFFFu, c |= ((aem && !c) ? 0u : ta0) << 24; break;
            case PSMCT16: c = expand16(get16(addr(kC16, bp, bw, x, y)), ta0, ta1, aem); break;
            case PSMCT16S: c = expand16(get16(addr(kC16S, bp, bw, x, y)), ta0, ta1, aem); break;
            case PSMZ16: c = expand16(get16(addr(kZ16, bp, bw, x, y)), ta0, ta1, aem); break;
            case PSMZ16S: c = expand16(get16(addr(kZ16S, bp, bw, x, y)), ta0, ta1, aem); break;
            case PSMT8: case PSMT8H: {
                const u32 e = g_clut[read_pixel(psm, bp, bw, x, y) & 255u];
                c = clut32 ? e : expand16(e, ta0, ta1, aem);
                break;
            }
            case PSMT4: case PSMT4HL: case PSMT4HH: {
                const u32 e = g_clut[((csa & 15u) * 16u + (read_pixel(psm, bp, bw, x, y) & 15u)) & 511u];
                c = clut32 ? e : expand16(e, ta0, ta1, aem);
                break;
            }
            default: c = get32(addr(kC32, bp, bw, x, y)); break;
            }
            out[static_cast<std::size_t>(y) * w + x] = c;
        }
}

bool indexed(u32 psm) { return psm == PSMT8 || psm == PSMT4 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; }
// the format the texture's bytes lie in, for the blocks it covers
u32 storage_psm(u32 psm) {
    switch (psm) {
    case PSMT8H: case PSMT4HL: case PSMT4HH: case PSMCT24: return PSMCT32;
    case PSMZ24: return PSMZ32;
    default: return psm;
    }
}

struct TexSource {
    u32 bp[7], bw[7];
    u32 psm, tw, th, cpsm, csa;
    u32 w, h;      // of level 0 as decoded: 2^TW by 2^TH cut to the buffer's width and to the rows that are used
    u32 levels;
};

std::vector<u32> g_blocks_tmp, g_decoded;

std::vector<u32> blocks_of(const TexSource &src) {
    std::vector<u32> out;
    for (u32 n = 0; n < src.levels; ++n) {
        rect_blocks(storage_psm(src.psm), src.bp[n], src.bw[n], 0, 0, std::max(src.w >> n, 1u), std::max(src.h >> n, 1u), g_blocks_tmp);
        out.insert(out.end(), g_blocks_tmp.begin(), g_blocks_tmp.end());
    }
    return out;
}

// ---- texture packs and the dump (texture_pack.hpp)
// What was sent to an address last: a texture whose size is no power of two is given to the GS as the next larger one, and what lies in the
// rest of that is something else. {width, height, buffer width, format}
std::unordered_map<u32, std::array<u32, 4>> g_sent;
void note_sent(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h) {
    std::array<u32, 4> &s = g_sent[bp];
    if (x || y) {
        if (s[2] == bw && s[3] == psm) s[0] = std::max(s[0], x + w), s[1] = std::max(s[1], y + h);  // more of the same
        return;
    }
    s = {w, h, bw, psm};
}
void sent_size(const TexSource &src, u32 &w, u32 &h) {
    w = std::min<u32>(1u << src.tw, bwp(src.bw[0]) * 64), h = 1u << src.th;
    const auto it = g_sent.find(src.bp[0]);
    if (it == g_sent.end()) return;
    auto [sw, sh, sbw, spsm] = it->second;
    const u32 store = storage_psm(src.psm);
    if (storage_psm(spsm) != store) {
        // sent as 32-bit pixels, which is quicker for the console: a page of them is 64 x 32, one of 8 bits 128 x 64, one of 4 bits 128 x 128
        if (storage_psm(spsm) != PSMCT32 || (store != PSMT8 && store != PSMT4) || sbw * 2 != src.bw[0]) return;
        sw *= 2, sh *= store == PSMT8 ? 2 : 4;
    } else if (sbw != src.bw[0]) return;
    if (sw >= 8 && sh >= 8) w = std::min(w, sw), h = std::min(h, sh);
}
// Finds out what a texture is called, and with it what the pack has in its place. The name is made of the whole texture, also when the game reads
// only some rows of it. Not for anything that lies where the card draws: that is a picture of the game's own making.
void name_texture(TexEntry &e, const TexSource &src) {
    e.named = true;
    u32 w, h, a, b;
    sent_size(src, w, h);
    e.psm = src.psm, e.bp = src.bp[0], e.full_w = w, e.full_h = h;
    rect_bytes(storage_psm(src.psm), src.bp[0], src.bw[0], 0, 0, w, h, a, b);
    for (const auto &t : g_targets)
        if (rows_touching(*t, a, b) & t->have) return pack::dump_left_out(src.psm, w, h, src.bp[0], "a buffer the game draws into");
    static std::vector<u32> all;
    const u32 *texels = g_decoded.data();
    if (w != src.w || h != src.h) {
        all.resize(static_cast<std::size_t>(w) * h);
        decode_level(src.psm, src.bp[0], src.bw[0], w, h, src.cpsm, src.csa, all.data());
        texels = all.data();
    }
    e.name = pack::name_of(texels, w, h, src.psm);
    if (pack::File *f = pack::find(e.name)) {
        if (f->w == w && f->h == h) e.file = f;
        else {
            static int said = 0;
            if (said++ < 8) std::fprintf(stderr, "[textures] %016llx is %ux%u and not %ux%u as the file's name says; the game's own is used\n", static_cast<unsigned long long>(e.name), w, h, f->w, f->h);
        }
    }
    if (pack::dumping()) e.texels_kept.assign(texels, texels + static_cast<std::size_t>(w) * h);
}
void leave_card(pack::File &f) {
    if (!f.on_card) return;
    flush_group();
    heap_give(f.heap, f.on_card);
    g_pack_texels -= f.on_card;
    f.on_card = 0;
}
u32 g_pack_sent = 0;  // texels brought to the card in this frame
double g_pack_ms = 0, g_pack_worst_ms = 0;
u64 g_pack_uploads = 0;
// The replacement on the card; false: not (yet), the game's own is drawn.
bool on_card(pack::File &f) {
    f.used = g_frame;
    if (f.on_card) return true;
    constexpr u32 kPerFrame = 16u << 20;  // 64 MB, some milliseconds
    if (g_pack_sent >= kPerFrame || !pack::want(f)) return false;
    const u32 texels = static_cast<u32>(f.texels.size()), room = g_heap_texels - kHeapOwn;
    if (texels > room) return false;
    static bool said = false;
    const auto make_place = [&] {
        // the one that was not drawn with for the longest time goes; none that this frame or the last one had
        pack::File *oldest = nullptr;
        static pack::File **best = nullptr;
        best = &oldest;
        pack::for_all([](pack::File &o) {
            if (o.on_card && o.used + 1 < g_frame && (!*best || o.used < (*best)->used)) *best = &o;
        });
        if (oldest) leave_card(*oldest);
        else if (!said) said = true, std::fprintf(stderr, "[textures] the pack's pictures for this place do not fit into %u MB on the card (PS2_TEXTURES_VRAM); the game's own are used for the rest\n", room >> 18);
        return oldest != nullptr;
    };
    while (g_pack_texels + texels > room)
        if (!make_place()) return false;
    u32 at;
    while ((at = heap_take(texels)) == ~0u)
        if (!make_place()) return false;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    const D3D11_BOX box{at * 4, 0, 0, (at + texels) * 4, 1, 1};
    g_ctx->UpdateSubresource(g_heap, 0, &box, f.texels.data(), 0, 0);
    QueryPerformanceCounter(&t1);
    const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(g_freq.QuadPart);
    g_pack_ms += ms, g_pack_worst_ms = std::max(g_pack_worst_ms, ms), ++g_pack_uploads;
    f.heap = at, f.on_card = texels;
    g_pack_texels += texels, g_pack_sent += texels;
    pack::loaded_on_card(f);
    return true;
}
void count_for_dump(TexEntry &e) {
    if (e.texels_kept.empty() || e.seen_at == g_frame + 1) return;
    e.seen_at = g_frame + 1;
    static std::unordered_map<u64, u32> seen;  // by name: a texture may come and go
    if (++seen[e.name] < (indexed(e.psm) ? pack::kDumpAfterIndexed : pack::kDumpAfter)) return;
    pack::dump(e.name, e.psm, e.full_w, e.full_h, std::move(e.texels_kept));
    std::vector<u32>().swap(e.texels_kept);
}

TexEntry *memory_texture(const TexSource &src) {
    u64 sig = 0x5D2;
    sig = mix(sig, src.psm | (src.tw << 8) | (src.th << 12) | (src.cpsm << 16) | (src.csa << 20) | (src.levels << 26));
    sig = mix(sig, src.w | (static_cast<u64>(src.h) << 32));
    for (u32 n = 0; n < src.levels; ++n) sig = mix(sig, src.bp[n] | (static_cast<u64>(src.bw[n]) << 32));
    if (indexed(src.psm)) sig = mix(sig, g_clut_hash);
    const u32 bits = psm_bits(src.psm);
    if (bits == 24 || bits == 16 || (indexed(src.psm) && src.cpsm != PSMCT32 && src.cpsm != PSMCT24)) sig = mix(sig, R.texa);
    TexBinding &b = g_bindings[sig];
    if (b.entry && b.checked == g_gen) {
        b.entry->used = g_frame;
        g_n.tex_hits++;
        return b.entry;
    }
    const u32 store = storage_psm(src.psm);
    if (b.blocks.empty()) b.blocks = blocks_of(src);
    // what a buffer on the card has newer than memory comes back first
    for (u32 n = 0; n < src.levels; ++n) {
        u32 a, e;
        rect_bytes(store, src.bp[n], src.bw[n], 0, 0, std::max(src.w >> n, 1u), std::max(src.h >> n, 1u), a, e);
        sync_bytes(a, e);
    }
    if (b.entry) {
        u32 newest = 0;
        for (const u32 k : b.blocks) newest = std::max(newest, g_block_gen[k]);
        if (newest <= b.checked) {
            b.checked = g_gen;
            b.entry->used = g_frame;
            g_n.tex_hits++;
            return b.entry;
        }
    }
    u64 h = sig;
    {
        Timed timed(kTimeHash);
        for (const u32 k : b.blocks) h = hash_bytes(g_mem + (static_cast<std::size_t>(k) << 8), 256, h);
    }
    auto it = g_textures.find(h);
    if (it == g_textures.end()) {
        std::size_t total = 0;
        for (u32 n = 0; n < src.levels; ++n) total += static_cast<std::size_t>(std::max(src.w >> n, 1u)) * std::max(src.h >> n, 1u);
        g_decoded.resize(total);
        D3D11_SUBRESOURCE_DATA init[7] = {};
        std::size_t at = 0;
        for (u32 n = 0; n < src.levels; ++n) {
            const u32 w = std::max(src.w >> n, 1u), hh = std::max(src.h >> n, 1u);
            decode_level(src.psm, src.bp[n], src.bw[n], w, hh, src.cpsm, src.csa, g_decoded.data() + at);
            init[n].pSysMem = g_decoded.data() + at, init[n].SysMemPitch = w * 4;
            at += static_cast<std::size_t>(w) * hh;
        }
        TexEntry e;
        e.max_alpha = 0;
        for (const u32 c : g_decoded) e.max_alpha = std::max(e.max_alpha, c >> 24);
        if (g_ord) {
            if (pack::any() || pack::dumping()) name_texture(e, src);
            if (g_aniso && src.levels == 1) {  // smaller levels for the slanted view, which the game has not made
                e.levels = pack::add_levels(g_decoded, src.w, src.h, 7);
                total = g_decoded.size();
            }
            const u32 texels = static_cast<u32>(total);
            e.heap = heap_take(texels);
            if (e.heap == ~0u) {
                // Full. A game that makes textures anew every frame (SSX on Tour: about 0.6 million texels a frame) fills the buffer
                // faster than age_textures() empties it: what the last two frames did not draw with goes first, and the textures in
                // use stay. Only when that is not enough does everything go, and what is still used comes again.
                static u64 trims = 0, refills = 0;
                bool any = false;
                for (auto old = g_textures.begin(); old != g_textures.end();) {
                    if (old->second.used + 2 < g_frame) {
                        free_texture(old->second);
                        old = g_textures.erase(old);
                        any = true;
                    } else ++old;
                }
                if (any) g_bindings.clear();  // they point at entries
                e.heap = heap_take(texels);
                if (e.heap == ~0u) {
                    drop_textures();
                    if (!refills++) std::fprintf(stderr, "[native] the texture buffer was full of textures in use and is filled anew (said once)\n");
                    e.heap = heap_take(texels);
                    if (e.heap == ~0u) return nullptr;
                } else if (!trims++) std::fprintf(stderr, "[native] the texture buffer was full: textures not drawn with in the last two frames were dropped (said once)\n");
            }
            e.texels = texels;
            const D3D11_BOX box{e.heap * 4, 0, 0, (e.heap + texels) * 4, 1, 1};
            g_ctx->UpdateSubresource(g_heap, 0, &box, g_decoded.data(), 0, 0);  // (no batch that waits in the group reads that place)
        } else {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = src.w, d.Height = src.h, d.MipLevels = src.levels, d.ArraySize = 1, d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_IMMUTABLE, d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dev->CreateTexture2D(&d, init, &e.tex))) return nullptr;
        g_dev->CreateShaderResourceView(e.tex, nullptr, &e.srv);
        }
        e.levels = std::max(e.levels, src.levels);
        it = g_textures.emplace(h, std::move(e)).first;
        NLOG("texture %X bw %u psm %02X %ux%u levels %u from memory", src.bp[0], src.bw[0], src.psm, src.w, src.h, src.levels);
    } else {
        g_n.tex_hits++;
    }
    TexBinding &kept = g_bindings[sig];  // (b may be gone with drop_textures)
    if (kept.blocks.empty()) kept.blocks = blocks_of(src);
    kept.entry = &it->second;
    kept.checked = g_gen;
    it->second.used = g_frame;
    return kept.entry;
}

// textures nothing drew with for two seconds go
void age_textures() {
    if (g_frame % 64) return;
    bool any = false;
    for (auto it = g_textures.begin(); it != g_textures.end();) {
        if (g_frame - it->second.used > 120) {
            free_texture(it->second);
            it = g_textures.erase(it);
            any = true;
        } else ++it;
    }
    if (any) g_bindings.clear();  // they point at entries
}

// The colours a TEX0 loads (gs.cpp, read_clut and load_clut).
void load_clut(u64 tex0) {
    const u32 cld = static_cast<u32>(tex0 >> 61) & 7u, cbp = static_cast<u32>(tex0 >> 37) & 0x3FFFu;
    switch (cld) {
    case 0: return;
    case 1: break;
    case 2: g_clut_cbp[0] = cbp; break;
    case 3: g_clut_cbp[1] = cbp; break;
    case 4:
        if (g_clut_cbp[0] == cbp) return;
        g_clut_cbp[0] = cbp;
        break;
    case 5:
        if (g_clut_cbp[1] == cbp) return;
        g_clut_cbp[1] = cbp;
        break;
    default: return;
    }
    const u32 psm = static_cast<u32>(tex0 >> 20) & 0x3Fu;
    const u32 cpsm_raw = static_cast<u32>(tex0 >> 51) & 0xFu;
    const u32 cpsm = (cpsm_raw == 0 || cpsm_raw == PSMCT24) ? static_cast<u32>(PSMCT32) : cpsm_raw;
    const u32 csm = static_cast<u32>(tex0 >> 55) & 1u, csa = static_cast<u32>(tex0 >> 56) & 0x1Fu;
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    const u32 entries = eight ? 256u : 16u, texclut = static_cast<u32>(R.texclut);
    const u32 cbw = csm ? texclut & 0x3Fu : 1u;
    {
        u32 a, b;
        if (csm) rect_bytes(cpsm, cbp, cbw, ((texclut >> 6) & 0x3Fu) * 16, (texclut >> 12) & 0x3FFu, entries, 1, a, b);
        else rect_bytes(cpsm, cbp, 1, 0, 0, 16, 16, a, b);
        sync_bytes(a, b);
    }
    for (u32 i = 0; i < entries; ++i) {
        u32 x, y, slot;
        if (csm) {
            x = ((texclut >> 6) & 0x3Fu) * 16 + i, y = (texclut >> 12) & 0x3FFu;
            slot = (csa * 16 + i) & 511u;
        } else if (eight) {
            const u32 j = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            x = j & 15u, y = j >> 4, slot = i;
        } else {
            x = i & 7u, y = i >> 3, slot = ((csa & 15u) * 16u + i) & 255u;
        }
        g_clut[slot] = read_pixel(cpsm, cbp, cbw, x, y);
    }
    g_clut_hash = hash_bytes(reinterpret_cast<const u8 *>(g_clut), sizeof g_clut, 0xC1);
}

// ---------------------------------------------------------------------------------------------------------------- image transfers
struct Transfer {
    bool active = false;
    u32 x = 0, y = 0;
    u8 part[4] = {};
    u32 part_bytes = 0;
    bool synced = false;
    bool direct = false;  // a download that reads the card's copy of a buffer, not graphics memory
} g_xfer;

// A download's source as it is on the card: the rows of one buffer, kept while nothing draws into it. The game reads three rectangles
// of its wake map one after the other; this is one read back for the three, and nothing goes to graphics memory.
struct Download {
    const Target *t = nullptr;
    u64 stamp = 0;
    u32 y0 = 0, y1 = 0, w = 0;
    std::vector<u32> px;
} g_dl;

void flush_batch();

void transfer_rect(bool dest, u32 &bp, u32 &bw, u32 &psm, u32 &x, u32 &y, u32 &w, u32 &h) {
    const int s = dest ? 32 : 0;
    bp = static_cast<u32>(R.bitbltbuf >> s) & 0x3FFFu, bw = static_cast<u32>(R.bitbltbuf >> (s + 16)) & 0x3Fu, psm = static_cast<u32>(R.bitbltbuf >> (s + 24)) & 0x3Fu;
    x = static_cast<u32>(R.trxpos >> s) & 0x7FFu, y = static_cast<u32>(R.trxpos >> (s + 16)) & 0x7FFu;
    w = static_cast<u32>(R.trxreg) & 0xFFFu, h = static_cast<u32>(R.trxreg >> 32) & 0xFFFu;
}

// memory in a rectangle is about to change: what the card has newer comes back first, and no buffer has those rows after
void claim_rect(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h) {
    if (!w || !h) return;
    u32 a, b;
    rect_bytes(storage_psm(psm), bp, bw, x, y, w, h, a, b);
    sync_bytes(a, b);
    forget_bytes(a, b);
    rect_blocks(storage_psm(psm), bp, bw, x, y, w, h, g_blocks_tmp);
    touch_blocks(g_blocks_tmp);
}

void local_copy() {
    u32 sbp, sbw, spsm, sx, sy, w, h, dbp, dbw, dpsm, dx, dy;
    transfer_rect(false, sbp, sbw, spsm, sx, sy, w, h);
    transfer_rect(true, dbp, dbw, dpsm, dx, dy, w, h);
    if (!w || !h) return;
    u32 a, b;
    rect_bytes(storage_psm(spsm), sbp, sbw, sx, sy, w, h, a, b);
    sync_bytes(a, b);
    claim_rect(dpsm, dbp, dbw, dx, dy, w, h);
    const u32 dir = static_cast<u32>(R.trxpos >> 59) & 3u;
    std::vector<u32> pixels(static_cast<std::size_t>(w) * h);
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x) pixels[static_cast<std::size_t>(y) * w + x] = read_pixel(spsm, sbp, sbw, (sx + x) & 0x7FFu, (sy + y) & 0x7FFu);
    (void)dir;  // the copy is made from a snapshot, so the scan order does not show
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x) write_pixel(dpsm, dbp, dbw, (dx + x) & 0x7FFu, (dy + y) & 0x7FFu, pixels[static_cast<std::size_t>(y) * w + x]);
}

void start_transfer(u64 value) {
    flush_batch();
    R.trxdir = value;
    g_xfer = Transfer{};
    const u32 dir = static_cast<u32>(value) & 3u;
    if (dir == 0) {
        g_xfer.active = true;
        u32 bp, bw, psm, x, y, w, h;
        transfer_rect(true, bp, bw, psm, x, y, w, h);
        claim_rect(psm, bp, bw, x, y, w, h);
        if (pack::any() || pack::dumping()) note_sent(psm, bp, bw, x, y, w, h);
        g_n.uploads++, g_n.upload_pixels += static_cast<u64>(w) * h;
    } else if (dir == 1) {
        g_xfer.active = true;
    } else if (dir == 2) {
        local_copy();
    }
}

void image_data(const u8 *data, std::size_t bytes) {
    if (!g_xfer.active || (R.trxdir & 3u) != 0) return;
    flush_batch();
    Timed timed(kTimeUpload);
    u32 bp, bw, psm, dx, dy, w, h;
    transfer_rect(true, bp, bw, psm, dx, dy, w, h);
    if (!w || !h) {
        g_xfer.active = false;
        return;
    }
    const u32 bits = psm_bits(psm);
    const u32 y_first = g_xfer.y;
    const u32 per_row8 = std::max<u32>(1, bw >> 1);
    const auto pixel = [&](u32 v) {
        const u32 x = (dx + g_xfer.x) & 0x7FFu, y = (dy + g_xfer.y) & 0x7FFu;
        if (psm == PSMCT32) put32(addr(kC32, bp, bw, x, y), v);
        else if (psm == PSMT8) g_mem[(bp * 256 + ((x >> 7) + (y >> 6) * per_row8) * 8192 + g_off8[(y & 63) * 128 + (x & 127)]) & kMemMask] = static_cast<u8>(v);
        else write_pixel(psm, bp, bw, x, y, v);
        if (++g_xfer.x >= w) {
            g_xfer.x = 0;
            if (++g_xfer.y >= h) g_xfer.active = false;
        }
    };
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && g_xfer.active; ++i) {
            g_xfer.part[g_xfer.part_bytes++] = data[i];
            if (g_xfer.part_bytes == 3) {
                pixel(g_xfer.part[0] | (g_xfer.part[1] << 8) | (g_xfer.part[2] << 16));
                g_xfer.part_bytes = 0;
            }
        }
    } else if ((psm == PSMT8 || psm == PSMT4 || psm == PSMCT32) && dx + w <= 2048 && dy + h <= 2048) {
        // the three formats the game's textures and colour tables come in: row by row
        std::size_t left = bytes * 8 / bits;  // pixels in this part
        const u8 *src = data;
        u32 nib = 0;  // for 4 bits: which half of *src is next
        while (left && g_xfer.active) {
            const u32 n = static_cast<u32>(std::min<std::size_t>(left, w - g_xfer.x));
            const u32 y = dy + g_xfer.y;
            u32 x = dx + g_xfer.x;
            if (psm == PSMT8) {
                const u32 *row = g_off8 + (y & 63) * 128;
                const u32 base = bp * 256 + (y >> 6) * per_row8 * 8192;
                for (u32 i = 0; i < n; ++i, ++x) g_mem[(base + (x >> 7) * 8192 + row[x & 127]) & kMemMask] = src[i];
                src += n;
            } else if (psm == PSMT4) {
                const u32 *row = g_off4 + (y & 127) * 128;
                const u32 base = bp * 256 + (y >> 7) * per_row8 * 8192;
                for (u32 i = 0; i < n; ++i, ++x) {
                    const u32 v = (*src >> (nib * 4)) & 15u, at = row[x & 127];
                    u8 &b = g_mem[(base + (x >> 7) * 8192 + at / 2) & kMemMask];
                    b = (at & 1u) ? static_cast<u8>((b & 0x0Fu) | (v << 4)) : static_cast<u8>((b & 0xF0u) | v);
                    src += nib, nib ^= 1u;
                }
            } else {
                const u32 *row = g_off[kC32] + (y & 31) * 64;
                const u32 base = bp * 256 + (y >> 5) * bwp(bw) * 8192;
                for (u32 i = 0; i < n; ++i, ++x) std::memcpy(g_mem + ((base + (x >> 6) * 8192 + row[x & 63]) & kMemMask), src + i * 4, 4);
                src += n * 4;
            }
            left -= n;
            if ((g_xfer.x += n) >= w) {
                g_xfer.x = 0;
                if (++g_xfer.y >= h) g_xfer.active = false;
            }
        }
    } else {
        for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_xfer.active; bit += bits) {
            u32 v = 0;
            if (bits == 4) v = (data[bit / 8] >> (bit & 4)) & 15u;
            else std::memcpy(&v, data + bit / 8, bits / 8);
            pixel(v);
        }
    }
    // the rows that came, should something have drawn from the rectangle between two parts of the upload
    const u32 y_last = std::min(g_xfer.active ? g_xfer.y : h - 1, h - 1);
    rect_blocks(storage_psm(psm), bp, bw, dx, dy + y_first, w, y_last - y_first + 1, g_blocks_tmp);
    touch_blocks(g_blocks_tmp);
}

// True when the rectangle of a 32-bit download lies in rows a colour buffer of that address holds on the card: g_dl then has them.
bool download_direct(u32 psm, u32 bp, u32 bw, u32 sx, u32 sy, u32 w, u32 h) {
    if (!g_opt.fast_down || psm != PSMCT32) return false;
    Target *t = find_target(false, bp, bw, kC32);
    if (!t || !t->tex || sx + w > t->w || sy + h > t->h) return false;
    const u64 rows = row_mask(static_cast<s32>(sy / 32), static_cast<s32>((sy + h - 1) / 32));
    if ((rows & ~t->have) || !(rows & t->dirty)) return false;
    s32 r0, r1;
    rows_span(rows, r0, r1);
    const u32 y0 = static_cast<u32>(r0) * 32, y1 = std::min<u32>(static_cast<u32>(r1 + 1) * 32, t->h);
    if (g_dl.t == t && g_dl.stamp == t->stamp && g_dl.y0 <= y0 && g_dl.y1 >= y1) return true;
    // all the rows it holds that way around the ones asked for: the next rectangle is likely beside this one
    Timed timed(kTimeBack);
    const D3D11_BOX box{0, y0, 0, t->w, y1, 1};
    for_copy()->CopySubresourceRegion(g_stage_rgba, 0, 0, 0, 0, one_to_one(*t, y0, y1), 0, &box);
    D3D11_MAPPED_SUBRESOURCE m{};
    {
        Timed wait(kTimeWait);
        if (FAILED(g_ctx->Map(g_stage_rgba, 0, D3D11_MAP_READ, 0, &m))) {
            map_failed("download");
            return false;
        }
    }
    g_n.readbacks++, g_n.readback_pixels += static_cast<u64>(t->w) * (y1 - y0);
    g_dl.px.resize(static_cast<std::size_t>(t->w) * (y1 - y0));
    for (u32 y = 0; y < y1 - y0; ++y) std::memcpy(g_dl.px.data() + static_cast<std::size_t>(y) * t->w, static_cast<const u8 *>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch, static_cast<std::size_t>(t->w) * 4);
    g_ctx->Unmap(g_stage_rgba, 0);
    g_dl.t = t, g_dl.stamp = t->stamp, g_dl.y0 = y0, g_dl.y1 = y1, g_dl.w = t->w;
    NLOG("download from the card: colour %X bw %u rows %d-%d", t->bp, t->bw, r0, r1);
    return true;
}

void read_image(u8 *data, u32 qwords) {
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    std::memset(data, 0, bytes);
    g_n.downloads++;
    if (g_opt.stats) [[unlikely]] g_read_what[{R.bitbltbuf & 0x3F3F3FFFull, R.trxreg}]++;
    if (!g_xfer.active || (R.trxdir & 3u) != 1) return;
    flush_batch();
    u32 bp, bw, psm, sx, sy, w, h;
    transfer_rect(false, bp, bw, psm, sx, sy, w, h);
    if (!w || !h) return;
    if (!g_xfer.synced || g_xfer.direct) {
        g_xfer.direct = download_direct(psm, bp, bw, sx, sy, w, h);
        if (!g_xfer.direct) {
            u32 a, b;
            rect_bytes(storage_psm(psm), bp, bw, sx, sy, w, h, a, b);
            sync_bytes(a, b);
        }
        g_xfer.synced = true;
    }
    const u32 bits = psm_bits(psm);
    const bool direct = g_xfer.direct;
    const auto next = [&]() {
        const u32 v = direct ? g_dl.px[static_cast<std::size_t>(sy + g_xfer.y - g_dl.y0) * g_dl.w + sx + g_xfer.x] : read_pixel(psm, bp, bw, (sx + g_xfer.x) & 0x7FFu, (sy + g_xfer.y) & 0x7FFu);
        if (++g_xfer.x >= w) {
            g_xfer.x = 0;
            if (++g_xfer.y >= h) g_xfer.active = false;
        }
        return v;
    };
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && (g_xfer.active || g_xfer.part_bytes); ++i) {
            if (!g_xfer.part_bytes) {
                const u32 v = next();
                g_xfer.part[0] = static_cast<u8>(v), g_xfer.part[1] = static_cast<u8>(v >> 8), g_xfer.part[2] = static_cast<u8>(v >> 16);
                g_xfer.part_bytes = 3;
            }
            data[i] = g_xfer.part[3 - g_xfer.part_bytes--];
        }
        return;
    }
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_xfer.active; bit += bits) {
        const u32 v = next();
        if (bits == 4) data[bit / 8] |= static_cast<u8>((v & 15u) << (bit & 4));
        else std::memcpy(data + bit / 8, &v, bits / 8);
    }
}

// ---------------------------------------------------------------------------------------------------------------- the batch
struct QueuedVertex {
    s32 x, y;
    u32 z, rgba;
    float s, t, q;
    u32 u, v;
    u8 f;
};
QueuedVertex g_q[3];
int g_qn = 0;

// The batch's vertices (triangles, three vertices each): room for the largest batch from the start, so adding one checks nothing.
struct VertexList {
    static constexpr std::size_t kRoom = 180000 + 6 * 2100;  // draw_prim flushes at 180000; one line adds at most 6 * 2048
    std::unique_ptr<GpuVertex[]> mem{new GpuVertex[kRoom]};
    std::size_t n = 0;
    bool empty() const { return n == 0; }
    std::size_t size() const { return n; }
    void clear() { n = 0; }
    GpuVertex *data() { return mem.get(); }
    GpuVertex &operator[](std::size_t i) { return mem[i]; }
    GpuVertex &back() { return mem[n - 1]; }
    GpuVertex *begin() { return mem.get(); }
    GpuVertex *end() { return mem.get() + n; }
    void push_back(const GpuVertex &v) {
        if (n < kRoom) mem[n++] = v;
    }
    GpuVertex *grow(std::size_t k) {  // k more, for the caller to fill
        GpuVertex *at = mem.get() + n;
        n += k;
        return at;
    }
} g_bv;
u32 g_bprims = 0, g_bvpp = 3;   // primitives in it, and vertices each has (3, or 6: a sprite, a point, a line)
bool g_bsprite = false;
u32 g_bamax = 0;  // the largest alpha of its vertices
float g_bx0, g_by0, g_bx1, g_by1, g_bu0, g_bv0, g_bu1, g_bv1;

bool g_bounds_done = true, g_vbounds_done = true;  // triangles: the bounds are worked out when the batch is drawn
// where the batch's triangles lie and their largest alpha
void finish_bounds() {
    if (g_bounds_done) return;
    g_bounds_done = true;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    u32 amax = 0;
    for (const GpuVertex &v : g_bv) {
        x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
        amax = std::max(amax, v.rgba >> 24);
    }
    g_bx0 = std::min(g_bx0, x0), g_bx1 = std::max(g_bx1, x1), g_by0 = std::min(g_by0, y0), g_by1 = std::max(g_by1, y1);
    g_bamax = std::max(g_bamax, amax);
}
// the rows of the texture its triangles read
void finish_vbounds() {
    if (g_vbounds_done) return;
    g_vbounds_done = true;
    float v0 = 1e30f, v1 = -1e30f;
    for (const GpuVertex &v : g_bv) {
        const float t = v.t / (v.q != 0.0f ? v.q : 1.0f);
        v0 = std::min(v0, t), v1 = std::max(v1, t);
    }
    g_bv0 = std::min(g_bv0, v0), g_bv1 = std::max(g_bv1, v1);
}
void reset_batch() {
    g_bounds_done = g_vbounds_done = true;
    g_bv.clear();
    g_bprims = 0;
    g_bamax = 0;
    g_bx0 = g_by0 = g_bu0 = g_bv0 = 1e30f;
    g_bx1 = g_by1 = g_bu1 = g_bv1 = -1e30f;
}

void bind_draw(ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, u32 w, u32 h, const s32 sc[4], ID3D11ShaderResourceView *srv0, ID3D11ShaderResourceView *srv1, ID3D11BlendState *blend,
               ID3D11DepthStencilState *ds, float zmax = 4294967296.0f) {
    Bound &b = g_bound;
    if (!b.valid) {
        g_ctx->IASetInputLayout(nullptr);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g_ctx->VSSetShader(g_vs, nullptr, 0);
        ID3D11Buffer *const both[2] = {g_cb_vs, g_cb_ps};
        g_ctx->VSSetConstantBuffers(0, 2, both);
        g_ctx->VSSetShaderResources(2, 1, &g_vb_srv);
        g_ctx->PSSetShader(g_ps, nullptr, 0);
        g_ctx->PSSetConstantBuffers(0, 1, &g_cb_ps);
        g_ctx->RSSetState(g_rs);
        ID3D11ShaderResourceView *none[2] = {nullptr, nullptr};
        g_ctx->PSSetShaderResources(0, 2, none);
        b = Bound{};
        b.valid = true;
        b.rtv = reinterpret_cast<ID3D11RenderTargetView *>(~std::uintptr_t{0});
    }
    if (b.rtv != rtv || b.dsv != dsv) {
        // a texture that becomes the target is taken out of its texture slot by Direct3D: set the slots again below
        ID3D11ShaderResourceView *none[2] = {nullptr, nullptr};
        g_ctx->PSSetShaderResources(0, 2, none);
        b.srv0 = b.srv1 = nullptr;
        g_ctx->OMSetRenderTargets(1, &rtv, dsv);
        b.rtv = rtv, b.dsv = dsv;
    }
    if (b.vw != w || b.vh != h || b.vs != g_draw_s || b.zmax != zmax) {
        b.vs = g_draw_s, b.sc[0] = -1;
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w * g_draw_s), static_cast<float>(h * g_draw_s), 0, 1};
        g_ctx->RSSetViewports(1, &vp);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(g_ctx->Map(g_cb_vs, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            const float scale[4] = {2.0f / static_cast<float>(w), 2.0f / static_cast<float>(h), 0.5f / static_cast<float>(g_draw_s), zmax / 4294967296.0f};
            std::memcpy(m.pData, scale, sizeof scale);
            g_ctx->Unmap(g_cb_vs, 0);
        }
        b.vw = w, b.vh = h, b.zmax = zmax;
    }
    if (std::memcmp(b.sc, sc, sizeof b.sc)) {
        const LONG k = static_cast<LONG>(g_draw_s);
        const D3D11_RECT r{sc[0] * k, sc[1] * k, sc[2] * k, sc[3] * k};
        g_ctx->RSSetScissorRects(1, &r);
        std::memcpy(b.sc, sc, sizeof b.sc);
    }
    if (b.srv0 != srv0) g_ctx->PSSetShaderResources(0, 1, &srv0), b.srv0 = srv0;
    if (b.srv1 != srv1) g_ctx->PSSetShaderResources(1, 1, &srv1), b.srv1 = srv1;
    if (b.blend != blend) g_ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF), b.blend = blend;
    if (b.ds != ds) g_ctx->OMSetDepthStencilState(ds, 0), b.ds = ds;
}

void set_ps_const(const PsConst &pc) {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_ctx->Map(g_cb_ps, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &pc, sizeof pc);
        g_ctx->Unmap(g_cb_ps, 0);
    }
}

// the batch's vertices into the vertex buffer; returns the index of its first vertex
u32 upload_vertices() {
    const u32 bytes = static_cast<u32>(g_bv.size() * sizeof(GpuVertex));
    D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (g_vb_at + bytes > kVbBytes || !g_append) g_vb_at = 0, how = D3D11_MAP_WRITE_DISCARD;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(g_vb, 0, how, 0, &m))) return 0;
    std::memcpy(static_cast<u8 *>(m.pData) + g_vb_at, g_bv.data(), bytes);
    g_ctx->Unmap(g_vb, 0);
    const u32 first = g_vb_at / sizeof(GpuVertex);
    g_vb_at += bytes;
    return first;
}

// How ALPHA goes onto the card's own blending, where it can. C is As or FIX here: the factor is the pixel shader's second colour.
// PS2_NATIVE_OVERLAP: the two blends the card does for a whole batch at once (destination alpha as the factor in two passes; a factor
// over 1 in three steps) are the GS's own sum only where no two primitives of the batch cover the same pixel. Counted per kind: the
// batches, those with at least one pair of primitives that lie over each other, the pairs, and the pixels of the boxes the pairs share
// (an upper bound of the pixels that can come out differently). A batch of more than kOverlapPrims primitives is counted as not looked at.
struct Overlap {
    u64 batches = 0, with = 0, pairs = 0, px = 0, skipped = 0, skipped_prims = 0;
} g_overlap[2];
constexpr u32 kOverlapPrims = 600;
// PS2_NATIVE_STATS: what the read circuits were set to each time the picture was asked for (PMODE, DISPFB1, DISPFB2, DISPLAY1, DISPLAY2)
std::map<std::array<u64, 5>, u64> g_circuits;
void count_overlap(int kind, u32 vpp, const s32 sc[4]);
std::map<u32, std::pair<u64, u64>> g_sw_where;  // PS2_NATIVE_STATS: the batches blended from a copy, by buffer
struct HwBlend {
    u32 mode;  // what the shader puts out: 0 Cs, 1 Cs*f, 2 Cs*(1+f), 3 Cs*(1-f), 4 f
    D3D11_BLEND src, dst;
    D3D11_BLEND_OP op;
};
bool hw_blend(u32 a, u32 b, u32 d, HwBlend &out) {
    const D3D11_BLEND one = D3D11_BLEND_ONE, zero = D3D11_BLEND_ZERO, f = D3D11_BLEND_SRC1_COLOR, nf = D3D11_BLEND_INV_SRC1_COLOR;
    const D3D11_BLEND_OP add = D3D11_BLEND_OP_ADD, sub = D3D11_BLEND_OP_SUBTRACT, rsub = D3D11_BLEND_OP_REV_SUBTRACT;
    if (a == b) {
        out = d == 0 ? HwBlend{0, one, zero, add} : d == 1 ? HwBlend{0, zero, one, add} : HwBlend{0, zero, zero, add};
        return true;
    }
    switch (a * 9 + b * 3 + d) {
    case 0 * 9 + 1 * 3 + 0: out = {2, one, f, sub}; return true;
    case 0 * 9 + 1 * 3 + 1: out = {0, f, nf, add}; return true;
    case 0 * 9 + 1 * 3 + 2: out = {1, one, f, sub}; return true;
    case 0 * 9 + 2 * 3 + 0: out = {2, one, zero, add}; return true;
    case 0 * 9 + 2 * 3 + 1: out = {1, one, one, add}; return true;
    case 0 * 9 + 2 * 3 + 2: out = {1, one, zero, add}; return true;
    case 1 * 9 + 0 * 3 + 0: out = {0, nf, f, add}; return true;
    case 1 * 9 + 0 * 3 + 2: out = {1, one, f, rsub}; return true;
    case 1 * 9 + 2 * 3 + 0: out = {0, one, f, add}; return true;
    case 1 * 9 + 2 * 3 + 1: out = {4, D3D11_BLEND_DEST_COLOR, one, add}; return true;
    case 1 * 9 + 2 * 3 + 2: out = {0, zero, f, add}; return true;
    case 2 * 9 + 0 * 3 + 0: out = {3, one, zero, add}; return true;
    case 2 * 9 + 0 * 3 + 1: out = {1, one, one, rsub}; return true;
    case 2 * 9 + 0 * 3 + 2: out = {0, zero, zero, add}; return true;
    case 2 * 9 + 1 * 3 + 0: out = {0, one, f, sub}; return true;
    case 2 * 9 + 1 * 3 + 1: out = {0, zero, nf, add}; return true;
    case 2 * 9 + 1 * 3 + 2: out = {0, zero, zero, add}; return true;
    default: return false;  // Cd*(1+f) - Cs*f
    }
}

struct TexUse {
    ID3D11ShaderResourceView *srv = nullptr;
    u32 kind = 0, levels = 1, max_alpha = 255, scale = 1;
    u32 heap = 0, w = 0, h = 0;  // of a texture from memory on the ordered path
    bool pack = false;           // it is a replacement, `scale` times as large; w and h are the game's
};

bool resolve_texture(const Context &c, const Target *drawn, const Target *drawn_depth, TexUse &out) {
    const u32 tbp = static_cast<u32>(c.tex0) & 0x3FFFu, tbw = static_cast<u32>(c.tex0 >> 14) & 0x3Fu, psm = static_cast<u32>(c.tex0 >> 20) & 0x3Fu;
    const u32 tw = std::min<u32>(static_cast<u32>(c.tex0 >> 26) & 0xFu, 10u), th = std::min<u32>(static_cast<u32>(c.tex0 >> 30) & 0xFu, 10u);
    const u32 wmt = static_cast<u32>(c.clamp >> 2) & 3u;
    const s32 size_h = 1 << th;
    // the rows of the texture the batch can read
    s32 ylo = 0, yhi = size_h - 1;
    const u32 mxl0 = std::min<u32>(static_cast<u32>(c.tex1 >> 2) & 7u, 6u), mmag0 = static_cast<u32>(c.tex1 >> 5) & 1u, mmin0 = static_cast<u32>(c.tex1 >> 6) & 7u;
    const bool mip0 = mmag0 != static_cast<u32>(mmin0 == 1 || mmin0 >= 4) || (mxl0 > 0 && mmin0 >= 2);
    finish_vbounds();
    if (wmt < 2 && g_bv0 <= g_bv1 && std::isfinite(g_bv0) && std::isfinite(g_bv1) && g_bv0 > -4096.0f && g_bv1 < 8192.0f) {
        // nearest reads floor(v); bilinear reads floor(v - 0.5) and the row after it, which counts only from a sixteenth on (the GS's weights)
        s32 lo, hi;
        if (mip0) lo = static_cast<s32>(std::floor(g_bv0)) - 1, hi = static_cast<s32>(std::floor(g_bv1)) + 1;
        else if (!mmag0) lo = static_cast<s32>(std::floor(g_bv0)), hi = static_cast<s32>(std::floor(g_bv1 + 1.0f / 512.0f));
        else {
            lo = static_cast<s32>(std::floor(g_bv0 - 0.5f));
            const float top = g_bv1 - 0.5f + 1.0f / 512.0f;
            hi = static_cast<s32>(std::floor(top)) + (top - std::floor(top) >= 1.0f / 16.0f - 1.0f / 512.0f ? 1 : 0);
        }
        if (wmt == 1 || (lo >= 0 && hi < size_h)) ylo = std::clamp(lo, 0, size_h - 1), yhi = std::clamp(hi, 0, size_h - 1);
    }
    NLOG("tex %X bw %u psm %02X %ux%u: v %g..%g rows %d..%d wm %u,%u filter %u mip %d prims %u", tbp, tbw, psm, 1u << tw, 1u << th, g_bv0, g_bv1, ylo, yhi, static_cast<u32>(c.clamp) & 3u, wmt, mmag0, mip0, g_bprims);
    if (g_opt.direct && (psm == PSMZ32 || psm == PSMZ24)) {
        // a depth buffer on the card, read where it is
        Target *t = find_target(true, tbp, tbw, kZ32);
        const u64 rows = row_mask(ylo / 32, yhi / 32);
        if (t && t != drawn_depth && !(rows & ~row_mask(0, static_cast<s32>(t->rows()) - 1)) && (psm == PSMZ24 || t->z32)) {
            load_rows(*t, rows);
            t->used = g_frame;
            g_n.direct++;
            out.kind = g_ord ? (psm == PSMZ32 ? 1 : 2) : psm == PSMZ32 ? 4 : 5, out.levels = 1, out.scale = t->s;
            out.max_alpha = psm == PSMZ32 ? 255u : static_cast<u32>(R.texa) & 0xFFu;
            out.srv = t->srv;
            return true;
        }
    }
    if (g_opt.direct) {
        int layout = -1;
        u32 kind = 0;
        if (psm == PSMCT32) layout = kC32, kind = 1;
        else if (psm == PSMCT24) layout = kC32, kind = 2;
        else if (psm == PSMCT16) layout = kC16, kind = 3;
        else if (psm == PSMCT16S) layout = kC16S, kind = 3;
        if (layout >= 0) {
            Target *t = find_target(false, tbp, tbw, layout);
            if (!t && tbw && !(tbp & 31u) && g_opt.moves) {
                // No buffer of that width was drawn at the address, but other buffers of the same pixel layout hold every page of what is read,
                // newer than memory: the same bytes at another width. A buffer of this width takes their pages over on the card.
                const s32 rh = half_layout(layout) ? 64 : 32;
                bool all = true;
                for (s32 r = ylo / rh; r <= yhi / rh && all; ++r)
                    for (u32 k = 0; k < tbw && all; ++k) {
                        u32 px = 0, py = 0;
                        all = page_source(nullptr, layout, tbp * 256 + (static_cast<u32>(r) * tbw + k) * 8192, px, py) != nullptr;
                    }
                if (all) t = get_target(false, tbp, tbw, layout, static_cast<u32>(yhi) + 1);
            }
            if (t) {
                const s32 rh = static_cast<s32>(t->row_height());
                const u64 rows = row_mask(ylo / rh, yhi / rh) & row_mask(0, static_cast<s32>(t->rows()) - 1);
                load_rows(*t, rows);
                t->used = g_frame;
                g_n.direct++;
                out.kind = kind, out.levels = 1, out.scale = t->s;
                out.max_alpha = kind == 2 ? static_cast<u32>(R.texa) & 0xFFu : kind == 3 ? std::max(static_cast<u32>(R.texa) & 0xFFu, static_cast<u32>(R.texa >> 32) & 0xFFu) : 255u;
                if (t == drawn) {
                    // a buffer drawn from itself: from a copy of the rows it reads
                    g_n.feedback++;
                    if (rows) {
                        s32 r0, r1;
                        rows_span(rows, r0, r1);
                        const D3D11_BOX box{0, static_cast<UINT>(r0 * rh) * t->s, 0, t->w * t->s, std::min<UINT>(static_cast<UINT>((r1 + 1) * rh), t->h) * t->s, 1};
                        for_copy()->CopySubresourceRegion(g_selfcopy, 0, 0, box.top, 0, t->tex, 0, &box);
                    }
                    out.srv = g_selfcopy_srv;
                } else {
                    out.srv = t->srv;
                }
                return true;
            }
        }
    }
    TexSource src{};
    mip_levels(c, src.bp, src.bw);
    src.psm = psm, src.tw = tw, src.th = th;
    src.cpsm = static_cast<u32>(c.tex0 >> 51) & 0xFu, src.csa = static_cast<u32>(c.tex0 >> 56) & 0x1Fu;
    const u32 mxl = std::min<u32>(static_cast<u32>(c.tex1 >> 2) & 7u, 6u), mmag = static_cast<u32>(c.tex1 >> 5) & 1u, mmin = static_cast<u32>(c.tex1 >> 6) & 7u;
    const bool min_linear = mmin == 1 || mmin >= 4;
    const bool mip = mmag != static_cast<u32>(min_linear) || (mxl > 0 && mmin >= 2);
    src.w = 1u << tw, src.h = 1u << th, src.levels = 1;
    if (mip && mmin >= 2) {
        src.levels = std::min(mxl, std::max(tw, th)) + 1;  // with its smaller levels: whole, whatever part of the largest is used
    } else {
        src.w = std::min<u32>(src.w, bwp(tbw) * 64);
        src.h = std::min<u32>(src.h, (static_cast<u32>(yhi) + 8) & ~7u);
    }
    out.kind = 0;
    TexEntry *e = memory_texture(src);
    if (!e) return false;
    out.srv = e->srv, out.levels = e->levels, out.max_alpha = e->max_alpha, out.heap = e->heap, out.w = src.w, out.h = src.h;
    if (e->named) {
        count_for_dump(*e);
        if (pack::File *f = e->file; f && ps2::tex_pack_on() && on_card(f->large ? *f->large : *f)) {
            const pack::File &of = f->large ? *f->large : *f;
            out.pack = true, out.heap = of.heap, out.levels = of.levels, out.scale = of.times * (of.w / f->w), out.w = f->w, out.h = f->h;
            // of a texture's smaller size the picture is that many times larger: more than 16 is of no use far away
            for (; out.scale > 16 && !(out.scale & 1u) && out.levels > 1; --out.levels, out.scale /= 2) {
                const u32 size = out.w * out.scale * out.h * out.scale;
                out.heap += size;
            }
            if (out.scale > 31) out.pack = false, out.heap = e->heap, out.levels = e->levels, out.scale = 1, out.w = src.w, out.h = src.h;
        }
    }
    return true;
}

std::unordered_map<u32, std::pair<u64, u64>> g_blend_use;

// The channel shuffle. The game draws into its 32-bit frame as if it were 16-bit, from a 32-bit buffer read as 16-bit, in
// stripes 8 pixels wide that take each 16-bit pixel from the one 8 to its left: in the bytes, that puts the lower half (red, green) of every
// 32-bit pixel of the source into the upper half (blue, alpha) of the pixel at the same place of the frame, as far as FBMSK lets it. Here it
// is one pass on the card over the frame's 32-bit pixels. True: done. False: not that shape, the general way draws it through memory.
bool try_shuffle(const Context &c) {
    if (!g_opt.shuffle || !g_halves_pair || !g_bsprite || !g_bprims) return false;
    const u32 fbp = (static_cast<u32>(c.frame) & 0x1FFu) * 32u, fbw = static_cast<u32>(c.frame >> 16) & 0x3Fu, fbmsk = static_cast<u32>(c.frame >> 32);
    const u32 tbp = static_cast<u32>(c.tex0) & 0x3FFFu, tbw = static_cast<u32>(c.tex0 >> 14) & 0x3Fu, tfx = static_cast<u32>(c.tex0 >> 35) & 3u;
    const bool tcc = (c.tex0 >> 34) & 1u;
    if (!fbw || tbw != fbw || (static_cast<u32>(c.tex0 >> 20) & 0x3Fu) != PSMCT16 || !tcc || tfx > 1) return false;
    if ((c.tex1 >> 5) & 1u || ((c.tex1 >> 6) & 7u) != 0 || (c.clamp & 0xFu) != 0) return false;                  // nearest, no mip, repeat (never reached)
    if ((static_cast<u32>(R.texa >> 32) & 0xFFu) < 0x80 || (static_cast<u32>(R.texa) & 0xFFu) >= 0x80) return false;  // the alpha bit comes through
    if ((c.fba & 1u) || (R.dthe & 1u) || (c.test >> 14) & 1u) return false;
    const u32 width = fbw * 64, columns = fbw * 4;
    if (g_bprims != columns) return false;
    float height = 0;
    u64 seen = 0;
    for (u32 k = 0; k < g_bprims; ++k) {
        const GpuVertex &a = g_bv[k * 6 + 2], &b = g_bv[k * 6 + 5];
        if (tfx == 0 && a.rgba != 0x80808080u) return false;
        const float j = (a.x - 8.0f) / 16.0f;
        if (j < 0 || j >= static_cast<float>(columns) || j != std::floor(j) || b.x != a.x + 8.0f || a.y != 0.0f || b.y <= 0.0f) return false;
        if (k == 0) height = b.y;
        if (b.y != height || a.q != 1.0f) return false;
        const float du = a.s - (a.x - 8.0f), dv = a.t - a.y;
        if (du < 0.0f || du >= 1.0f || dv < 0.0f || dv >= 1.0f || b.s - a.s != 8.0f || b.t - a.t != height) return false;
        seen |= 1ull << static_cast<u32>(j);
    }
    if (columns > 64 || seen != (columns == 64 ? ~0ull : (1ull << columns) - 1)) return false;
    const u32 h16 = static_cast<u32>(height);
    if (static_cast<float>(h16) != height || (h16 & 63u)) return false;
    const s32 scx0 = static_cast<s32>(c.scissor & 0x7FFu), scx1 = static_cast<s32>((c.scissor >> 16) & 0x7FFu) + 1;
    const s32 scy0 = static_cast<s32>((c.scissor >> 32) & 0x7FFu), scy1 = static_cast<s32>((c.scissor >> 48) & 0x7FFu) + 1;
    if (scx0 > 0 || scy0 > 0 || scx1 < static_cast<s32>(width) || scy1 < static_cast<s32>(h16)) return false;
    const u32 rows = h16 / 64;  // page rows: 64 lines of 16-bit pixels, 32 of 32-bit ones
    // the source: a 32-bit buffer at the texture's address, whatever its width
    Target *src = nullptr;
    for (auto &o : g_targets)
        if (!o->depth && o->layout == kC32 && o->bp == tbp && o->bw && (!src || __builtin_popcountll(o->have) > __builtin_popcountll(src->have))) src = o.get();
    if (!src) return false;
    const u32 src_rows = (rows * fbw + src->bw - 1) / src->bw;
    if (src_rows > src->rows()) return false;
    Target *dst = get_target(false, fbp, fbw, kC32, rows * 32);
    if (!dst || dst == src || dst->s != src->s) return false;
    dst->psm = PSMCT32;
    load_rows(*src, row_mask(0, static_cast<s32>(src_rows) - 1));
    prepare_rows(*dst, row_mask(0, static_cast<s32>(rows) - 1), 0, true);
    src->used = g_frame;
    const u32 mask16 = ((fbmsk >> 3) & 0x1Fu) | ((fbmsk >> 6) & 0x3E0u) | ((fbmsk >> 9) & 0x7C00u) | ((fbmsk >> 16) & 0x8000u);
    const D3D11_BOX box{0, 0, 0, width * dst->s, rows * 32 * dst->s, 1};
    for_copy()->CopySubresourceRegion(g_dstcopy, 0, 0, 0, 0, dst->tex, 0, &box);
    PsConst pc{};
    pc.scale = static_cast<s32>(dst->s);
    pc.fbmask = mask16;
    pc.tw = static_cast<s32>(fbw), pc.th = static_cast<s32>(src->bw);
    const QuadConst qc{{-1.0f, 1.0f, -1.0f + 2.0f * static_cast<float>(width) / static_cast<float>(dst->w), 1.0f - 2.0f * static_cast<float>(rows * 32) / static_cast<float>(dst->h)}, {0, 0, 0, 0}};
    quad_pass(dst->rtv, nullptr, dst->w * dst->s, dst->h * dst->s, g_ps_shuffle, src->srv, qc, g_blend_off, g_ds_off, g_dstcopy_srv, &pc);
    g_n.shuffles++;
    NLOG("shuffle %X from %X bw %u, %u rows, mask %04X", fbp, tbp, src->bw, rows, mask16);
    return true;
}

// ---- the ordered path's draws
// Whether no two of the triangles have a pixel in common: some edge of one has the other wholly on its far side. (On a line both share, the
// card's rule for edges gives a pixel to one of them only.)
bool apart(const std::array<s32, 6> &a, const std::array<s32, 6> &b) {
    for (int turn = 0; turn < 2; ++turn) {
        const auto &p = turn ? b : a, &q = turn ? a : b;
        for (int e = 0; e < 3; ++e) {
            const std::int64_t x0 = p[e * 2], y0 = p[e * 2 + 1], dx = p[(e * 2 + 2) % 6] - x0, dy = p[(e * 2 + 3) % 6] - y0;
            const auto side = [&](const std::array<s32, 6> &t, int c) { return dx * (t[c * 2 + 1] - y0) - dy * (t[c * 2] - x0); };
            const std::int64_t own = side(p, (e + 2) % 3);
            if (!own) return true;  // covers nothing
            bool beyond = true;
            for (int c = 0; c < 3; ++c) beyond &= own > 0 ? side(q, c) <= 0 : side(q, c) >= 0;
            if (beyond) return true;
        }
    }
    return false;
}
bool none_overlap(const std::vector<std::array<s32, 6>> &t) {
    if (t.size() > kAloneMost) return false;
    for (std::size_t i = 1; i < t.size(); ++i)
        for (std::size_t k = 0; k < i; ++k)
            if (!apart(t[i], t[k])) return false;
    return true;
}
// The first entry of each pixel's list, at least this large and empty (ps_resolve empties what it has read).
bool heads_for(u32 w, u32 h) {
    if (g_heads && w <= g_heads_w && h <= g_heads_h) return true;
    release(g_heads);
    g_heads_w = std::max(w, g_heads_w), g_heads_h = std::max(h, g_heads_h);
    ID3D11Texture2D *t = make_texture(g_heads_w, g_heads_h, DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS);
    if (t) g_dev->CreateUnorderedAccessView(t, nullptr, &g_heads);
    release(t);
    const UINT zero[4] = {0, 0, 0, 0};
    if (g_heads) g_ctx->ClearUnorderedAccessViewUint(g_heads, zero);
    else g_heads_w = g_heads_h = 0;
    return g_heads != nullptr;
}

void flush_group() {
    if (g_vb_map) g_ctx->Unmap(g_vb, 0), g_vb_map = nullptr;
    if (g_batch_map) g_ctx->Unmap(g_batch_buf, 0), g_batch_map = nullptr;
    Group &g = g_group;
    if (!g.count) return;
    const u32 count = g.count;
    g.count = 0;
    g_bound.valid = false;
    ID3D11ShaderResourceView *none[2] = {nullptr, nullptr};
    g_ctx->PSSetShaderResources(0, 2, none);
    const u32 way = !g_lists ? kWayOrdered : none_overlap(g_group_tris) ? kWayAlone : kWayCollect;
    if (way == kWayCollect && !heads_for(g.w * g.s, g.h * g.s)) return;
    ID3D11UnorderedAccessView *const uavs[4] = {g.colour, g.depth, g_heads, g_entries};
    const UINT from_zero[4] = {0, 0, 0, 0};
    g_ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, way == kWayCollect ? 4 : 2, uavs, way == kWayCollect ? from_zero : nullptr);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_ctx->Map(g_cb_vs, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        float scale[4] = {2.0f / static_cast<float>(g.w), 2.0f / static_cast<float>(g.h), 0.5f / static_cast<float>(g.s), 0.0f};
        std::memcpy(&scale[3], &g.first, 4);
        std::memcpy(m.pData, scale, sizeof scale);
        g_ctx->Unmap(g_cb_vs, 0);
    }
    const auto shader = [](u32 for_way) {
        ID3D11PixelShader *own = nullptr;
        if (g_kind_mode && g_group_area >= static_cast<float>(g_kind_area)) {
            Kind k = g_group_kind;
            k.way = for_way;
            own = kind_shader(k);
        }
        if (for_way != kWayResolve) (own ? g_area_own : g_area_general) += g_group_area;
        return own ? own : g_ps_ways[for_way];
    };
    g_ctx->VSSetShader(g_vs, nullptr, 0);
    g_ctx->VSSetConstantBuffers(0, 1, &g_cb_vs);
    g_ctx->VSSetShaderResources(2, 1, &g_vb_srv);
    g_ctx->PSSetShader(shader(way), nullptr, 0);
    ID3D11ShaderResourceView *const lists[2] = {g_batch_srv, g_heap_srv};
    g_ctx->PSSetShaderResources(3, 2, lists);
    g_ctx->PSSetShaderResources(0, 1, &g.tex);
    g_ctx->RSSetState(g_rs);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(g.w * g.s), static_cast<float>(g.h * g.s), 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    const LONG k = static_cast<LONG>(g.s);
    const D3D11_RECT rect{g.sc[0] * k, g.sc[1] * k, g.sc[2] * k, g.sc[3] * k};
    g_ctx->RSSetScissorRects(1, &rect);
    g_ctx->OMSetBlendState(g_blend_off, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_ds_off, 0);
    g_ctx->Draw(count, g.first);
    g_n.draws++;
    // The card gets its work as it comes and not all at the end: PS2_NATIVE_SEND pixels (a vertex counts as 20) at a time, 0: when the driver likes
    static const double portion = os::env("PS2_NATIVE_SEND").empty() ? 150000.0 : std::atof(os::env("PS2_NATIVE_SEND").c_str());
    static double since = 0;
    since += g_group_area + count * 20.0;
    const bool send = portion > 0 && since >= portion;
    if (send) since = 0;
    if (way == kWayCollect) {
        // and now each pixel's list, where there can be one
        const D3D11_RECT box{std::max<LONG>(rect.left, g_group_box[0] * k), std::max<LONG>(rect.top, g_group_box[1] * k), std::min<LONG>(rect.right, g_group_box[2] * k), std::min<LONG>(rect.bottom, g_group_box[3] * k)};
        if (box.right > box.left && box.bottom > box.top) {
            g_ctx->RSSetScissorRects(1, &box);
            g_ctx->VSSetShader(g_vs_whole, nullptr, 0);
            g_ctx->PSSetShader(shader(kWayResolve), nullptr, 0);
            g_ctx->Draw(3, 0);
            g_n.draws++;
        }
    }
    if (send) g_ctx->Flush();
}

// The batch goes behind those that wait, or, when it draws into other buffers or reads another one, they are drawn first.
void add_to_group(const Context &c, u32 attr, Target *tc, Target *tz, const TexUse &tex, u32 framekind, u32 zpsm, u32 keep, u32 test, bool colour, bool wz, u32 ztst) {
    const Target &size_of = tc ? *tc : *tz;
    const s32 sc[4] = {static_cast<s32>(c.scissor & 0x7FFu), static_cast<s32>((c.scissor >> 32) & 0x7FFu), std::min(static_cast<s32>((c.scissor >> 16) & 0x7FFu) + 1, static_cast<s32>(size_of.w)),
                       std::min(static_cast<s32>((c.scissor >> 48) & 0x7FFu) + 1, static_cast<s32>(size_of.h))};
    ID3D11UnorderedAccessView *const cu = tc ? tc->uav : nullptr, *const zu = tz ? tz->uav : nullptr;
    ID3D11ShaderResourceView *const from = tex.kind ? tex.srv : nullptr;
    // How many pieces for the lists this can be: a triangle covers no more pixels than its area, half its edges and one.
    double pieces = 0;
    if (g_lists) {
        const double s = size_of.s;
        for (std::size_t k = 0; k + 2 < g_bv.size(); k += 3) {
            const GpuVertex &v0 = g_bv[k], &v1 = g_bv[k + 1], &v2 = g_bv[k + 2];
            const double w = std::min<double>(std::max({v0.x, v1.x, v2.x}), sc[2]) - std::max<double>(std::min({v0.x, v1.x, v2.x}), sc[0]), h = std::min<double>(std::max({v0.y, v1.y, v2.y}), sc[3]) - std::max<double>(std::min({v0.y, v1.y, v2.y}), sc[1]);
            if (w < 0 || h < 0) continue;
            const double tri = std::abs((double(v1.x) - v0.x) * (double(v2.y) - v0.y) - (double(v2.x) - v0.x) * (double(v1.y) - v0.y)) * 0.5;
            const double edges = std::hypot(v1.x - v0.x, v1.y - v0.y) + std::hypot(v2.x - v1.x, v2.y - v1.y) + std::hypot(v0.x - v2.x, v0.y - v2.y);
            const double one = std::min((w * s + 1) * (h * s + 1), tri * s * s + edges * s * 0.5 + 1);
            if (pieces + one > kEntries && k > 0) {
                // too many for one draw: the batch in parts
                const std::vector<GpuVertex> rest(g_bv.begin() + k, g_bv.end());
                const u32 prims = g_bprims;
                g_bv.n = k, g_bprims = 0;
                add_to_group(c, attr, tc, tz, tex, framekind, zpsm, keep, test, colour, wz, ztst);
                std::copy(rest.begin(), rest.end(), g_bv.begin());
                g_bv.n = rest.size(), g_bprims = prims;
                add_to_group(c, attr, tc, tz, tex, framekind, zpsm, keep, test, colour, wz, ztst);
                return;
            }
            pieces += one;
        }
    }
    const u32 n = static_cast<u32>(g_bv.size()), bytes = n * static_cast<u32>(sizeof(GpuVertex));
    const u32 tme = (attr >> 4) & 1u, mmag = static_cast<u32>(c.tex1 >> 5) & 1u, mmin = static_cast<u32>(c.tex1 >> 6) & 7u, mxl = std::min<u32>(static_cast<u32>(c.tex1 >> 2) & 7u, 6u);
    const bool mip = mmag != static_cast<u32>(mmin == 1 || mmin >= 4) || (mxl > 0 && mmin >= 2);
    const auto bit = [](bool on, u32 at) { return on ? 1u << at : 0u; };
    const u32 flags = bit(tme && colour, 0) | bit((c.tex0 >> 34) & 1u, 1) | bit((attr >> 5) & 1u, 2) | bit(!mip && mmag, 3) | bit((c.fba & 1u) && framekind != 1, 4) | bit((R.dthe & 1u) && g_opt.dither, 5) |
                      bit(R.colclamp & 1u, 6) | bit((c.test >> 14) & 1u, 7) | bit((c.test >> 15) & 1u, 8) | bit((R.texa >> 15) & 1u, 9) | bit(mip, 10) | bit(c.tex1 & 1u, 11) | bit(R.pabe & 1u, 12);
    // The finer way to read a texture: for a pack's always; with PS2_ANISO for the game's own where it filters, but not for what lies flat before
    // the eye (menus, texts, the panel), which has no slant.
    bool fine = tex.pack;
    if (g_aniso && !fine && (flags & 1u) && !tex.kind && g_bvpp == 3 && (mmag || mmin == 1 || mmin >= 4)) {
        const float q0 = g_bv[0].q;
        for (std::size_t k = 0; k < g_bv.size() && !fine; ++k) fine = g_bv[k].q != q0;
    }
    const u32 zformat = zpsm == PSMZ24 ? 1u : zpsm == PSMZ16 || zpsm == PSMZ16S ? 2u : 0u;
    // What kind is it, and is it large enough for a shader of its own?
    Kind kind;
    float area = 0;
    if (g_kind_mode) {
        const float cx0 = static_cast<float>(sc[0]), cy0 = static_cast<float>(sc[1]), cx1 = static_cast<float>(sc[2]), cy1 = static_cast<float>(sc[3]);
        bool zflat = true, cflat = true, q1 = g_bvpp != 3;  // (between corners that all have Q = 1 the sum of the weights may be a hair off 1, and counts)
        for (u32 k = 0; k + 2 < n; k += 3) {
            const GpuVertex &v0 = g_bv[k], &v1 = g_bv[k + 1], &v2 = g_bv[k + 2];
            const float bw = std::min(std::max({v0.x, v1.x, v2.x}), cx1) - std::max(std::min({v0.x, v1.x, v2.x}), cx0), bh = std::min(std::max({v0.y, v1.y, v2.y}), cy1) - std::max(std::min({v0.y, v1.y, v2.y}), cy0);
            if (bw > 0 && bh > 0) area += std::min(bw * bh, std::abs((v1.x - v0.x) * (v2.y - v0.y) - (v2.x - v0.x) * (v1.y - v0.y)) * 0.5f);
            zflat &= v0.z == v1.z && v0.z == v2.z;
            cflat &= v0.rgba == v1.rgba && v0.rgba == v2.rgba;
            q1 &= v0.q == 1.0f && v1.q == 1.0f && v2.q == 1.0f;
        }
        area *= static_cast<float>(size_of.s * size_of.s);
        const bool texture = flags & 1u, depth = tz && (ztst >= 2 || wz), write = colour && keep != 0xFFFFFFFFu;
        const u32 ts = tex.scale == 1 ? 0u : tex.scale == size_of.s ? 1u : 2u;
        Kind &k = kind;
        k.a = (texture ? flags : flags & ~(1u | 2u | 8u | 512u | 1024u | 2048u)) | (test << 15) | (test ? (static_cast<u32>(c.test >> 12) & 3u) << 19 : 0u) | bit(depth && wz, 26) | bit(g_bvpp != 3, 29) | bit(cflat, 31);
        if (texture) k.a |= ((static_cast<u32>(c.tex0 >> 35) & 3u) << 13) | (tex.kind << 21) | bit(q1, 30);
        k.a |= (depth ? ztst : 1u) << 24;
        if (depth) k.a |= zformat << 27;
        k.b = (write && ((attr >> 6) & 1u) ? static_cast<u32>(c.alpha) & 0xFFu : 256u) | (framekind << 9) | ((!write ? 1u : keep ? 2u : 0u) << 15) | bit(zflat, 17) | (size_of.s << 26);
        if (texture) k.b |= ((static_cast<u32>(c.clamp) & 3u) << 11) | ((static_cast<u32>(c.clamp >> 2) & 3u) << 13) | (ts << 18) | (mip ? (mmin << 20) | (mmag << 23) | ((static_cast<u32>(c.tex1 >> 19) & 3u) << 24) : 0u) | bit(fine, 29);
}
    Group &g = g_group;
    if (g.count && g_lists && g_group_pieces + pieces > kEntries) flush_group();
    const bool large = area >= static_cast<float>(g_kind_area * size_of.s);
    if (g.count && g_kind_mode && (large || g_group_large) && !(kind == g_group_kind)) flush_group();
    if (g.count && ((cu && g.colour && cu != g.colour) || (zu && g.depth && zu != g.depth) || (from && g.tex && from != g.tex) || g.w != size_of.w || g.h != size_of.h || g.s != size_of.s || std::memcmp(g.sc, sc, sizeof sc)))
        flush_group();
    // a buffer that waits to be written and is read now, or the other way round
    if (g.count && ((from && ((g_group_colour && g_group_colour->srv == from) || (g_group_depth && g_group_depth->srv == from))) || (g.tex && ((tc && tc->srv == g.tex) || (tz && tz->srv == g.tex))))) flush_group();
    D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE, how_b = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (g_vb_at + bytes > kVbBytes) flush_group(), g_vb_at = 0, how = D3D11_MAP_WRITE_DISCARD;
    if (g_batch_at >= kBatchRing) flush_group(), g_batch_at = 0, how_b = D3D11_MAP_WRITE_DISCARD;
    if (!g_append && !g.count) g_vb_at = g_batch_at = 0, how = how_b = D3D11_MAP_WRITE_DISCARD;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (!g_vb_map) {
        if (FAILED(g_ctx->Map(g_vb, 0, how, 0, &m))) return map_failed("vertices");
        g_vb_map = static_cast<u8 *>(m.pData);
    }
    if (!g_batch_map) {
        if (FAILED(g_ctx->Map(g_batch_buf, 0, how_b, 0, &m))) return map_failed("batches");
        g_batch_map = static_cast<BatchConst *>(m.pData);
    }
    if (!g.count) {
        g = Group{};
        g.first = g_vb_at / sizeof(GpuVertex), g.w = size_of.w, g.h = size_of.h, g.s = size_of.s;
        g_group_kind = kind, g_group_large = false, g_group_area = 0;
        g_group_pieces = 0, g_group_untested = false, g_group_box[0] = g_group_box[1] = INT_MAX, g_group_box[2] = g_group_box[3] = INT_MIN;
        g_group_tris.clear();
        std::memcpy(g.sc, sc, sizeof sc);
        g_group_colour = g_group_depth = nullptr;
    }
    kind_join(g_group_kind, kind), g_group_large |= large, g_group_area += area;
    if (cu) g.colour = cu, g_group_colour = tc;
    if (zu) g.depth = zu, g_group_depth = tz;
    if (from) g.tex = from;
    const bool early = g_lists && tz && !g_group_untested;
    if (g_lists) {
        g_group_pieces += pieces;
        g_group_untested |= tz && wz && ztst < 2;
        for (u32 k = 0; k + 2 < n; k += 3) {
            std::array<s32, 6> t;
            for (u32 v = 0; v < 3; ++v) {
                const float x = g_bv[k + v].x, y = g_bv[k + v].y;
                t[v * 2] = static_cast<s32>(x * 16.0f), t[v * 2 + 1] = static_cast<s32>(y * 16.0f);
                g_group_box[0] = std::min(g_group_box[0], static_cast<s32>(std::floor(x)) - 1), g_group_box[1] = std::min(g_group_box[1], static_cast<s32>(std::floor(y)) - 1);
                g_group_box[2] = std::max(g_group_box[2], static_cast<s32>(std::ceil(x)) + 1), g_group_box[3] = std::max(g_group_box[3], static_cast<s32>(std::ceil(y)) + 1);
            }
            if (g_group_tris.size() <= kAloneMost) g_group_tris.push_back(t);
        }
    }
    for (u32 k = 2; k < n; k += 3) g_bv[k].fog = (g_bv[k].fog & 0xFFFFu) | (g_batch_at << 16);
    std::memcpy(g_vb_map + g_vb_at, g_bv.data(), bytes);
    g_vb_at += bytes, g.count += n;

    BatchConst q;
    q.a[0] = flags | ((static_cast<u32>(c.tex0 >> 35) & 3u) << 15) | (test << 17) | ((static_cast<u32>(c.test >> 4) & 0xFFu) << 21) | ((static_cast<u32>(c.test >> 12) & 3u) << 29);
    q.a[1] = colour ? keep : 0xFFFFFFFFu;
    q.a[2] = (static_cast<u32>(c.alpha) & 0xFFu) | bit(!((attr >> 6) & 1u), 8) | ((static_cast<u32>(c.alpha >> 32) & 0xFFu) << 9) | (framekind << 17) | (tex.kind << 19) | ((tz ? ztst : 1u) << 22) | bit(tz && wz, 24) | (zformat << 25) |
             bit(g_bvpp != 3, 27) | bit(early, 28) | bit(fine, 29);
    q.a[3] = tex.heap;
    q.b[0] = (static_cast<u32>(R.fogcol) & 0xFFFFFFu) | ((static_cast<u32>(R.texa) & 0xFFu) << 24);
    q.b[1] = (static_cast<u32>(R.texa >> 32) & 0xFFu) | (std::min<u32>(static_cast<u32>(c.tex0 >> 26) & 0xFu, 10u) << 8) | (std::min<u32>(static_cast<u32>(c.tex0 >> 30) & 0xFu, 10u) << 12) |
             ((static_cast<u32>(c.clamp) & 3u) << 16) | ((static_cast<u32>(c.clamp >> 2) & 3u) << 18) | (mxl << 20) | (mmin << 23) | (mmag << 26) | ((static_cast<u32>(c.tex1 >> 19) & 3u) << 27) | (size_of.s << 29);
    q.b[2] = tex.w | (tex.h << 12) | (std::min(tex.levels, 7u) << 24) | ((tex.kind || tex.pack ? tex.scale : 1u) << 27);
    // The GS picks the smaller levels for its own number of pixels; with more of them each level comes in that much further away.
    static constexpr s32 kFiner[8] = {0, 0, 16, 25, 32, 37, 41, 45};  // 16 * log2(scale)
    q.b[3] = static_cast<u32>((static_cast<s32>(static_cast<u32>(c.tex1 >> 32) << 20) >> 20) - (g_lod_scale ? kFiner[size_of.s] : 0));
    q.c[0] = (static_cast<u32>(c.clamp >> 4) & 0x3FFu) | ((static_cast<u32>(c.clamp >> 14) & 0x3FFu) << 16);
    q.c[1] = (static_cast<u32>(c.clamp >> 24) & 0x3FFu) | ((static_cast<u32>(c.clamp >> 34) & 0x3FFu) << 16);
    q.c[2] = static_cast<u32>(R.dimx), q.c[3] = static_cast<u32>(R.dimx >> 32);
    g_batch_map[g_batch_at++] = q;
    g_n.batches++, g_n.prims += g_bprims;
}

// Whether the batch's sprites lie side by side over the whole width; y0 to y1 become the lines that all of them reach.
bool strips_cover(s32 width, s32 &y0, s32 &y1) {
    if (g_bvpp != 6 || g_bprims > 64) return false;
    std::array<std::pair<s32, s32>, 64> x;
    for (u32 k = 0; k < g_bprims; ++k) {
        const GpuVertex *v = &g_bv[k * 6];
        const auto [l, r] = std::minmax({v[0].x, v[1].x, v[2].x});
        const auto [t, b] = std::minmax({v[0].y, v[1].y, v[2].y});
        x[k] = {static_cast<s32>(std::ceil(l)), static_cast<s32>(std::ceil(r))};
        y0 = std::max(y0, static_cast<s32>(std::ceil(t))), y1 = std::min(y1, static_cast<s32>(std::ceil(b)));
    }
    std::sort(x.begin(), x.begin() + g_bprims);
    s32 to = 0;
    for (u32 k = 0; k < g_bprims && x[k].first <= to; ++k) to = std::max(to, x[k].second);
    return to >= width && y1 > y0;
}

void draw_batch() {
    finish_bounds();
    const u32 attr = eff_prim();
    const Context &c = R.ctx[(attr >> 9) & 1u];
    const bool tme = attr & 0x10u, fge = attr & 0x20u, abe = attr & 0x40u;
    const u32 fbp = (static_cast<u32>(c.frame) & 0x1FFu) * 32u, fbw = static_cast<u32>(c.frame >> 16) & 0x3Fu, fpsm = static_cast<u32>(c.frame >> 24) & 0x3Fu;
    const u32 fbmsk = static_cast<u32>(c.frame >> 32);
    const u32 zbp = (static_cast<u32>(c.zbuf) & 0x1FFu) * 32u, zpsm = 0x30u | (static_cast<u32>(c.zbuf >> 24) & 0xFu);
    const bool zmsk = (c.zbuf >> 32) & 1u;
    const bool ate = c.test & 1u, date = (c.test >> 14) & 1u, datm = (c.test >> 15) & 1u, zte = (c.test >> 16) & 1u;
    const u32 atst = static_cast<u32>(c.test >> 1) & 7u, aref = static_cast<u32>(c.test >> 4) & 0xFFu, afail = static_cast<u32>(c.test >> 12) & 3u;
    const u32 ztst = zte ? static_cast<u32>(c.test >> 17) & 3u : 1u;
    if (ztst == 0) return;
    const bool at_never = ate && atst == 0, at_always = !ate || atst == 1;

    bool wfb = true, wz = !zmsk && zte, walpha = true;
    if (at_never) {
        if (afail == 0) return;
        if (afail == 1) wz = false;
        else if (afail == 2) wfb = false;
        else wz = false, walpha = false;
    }
    const u32 framekind = (fpsm == PSMCT16 || fpsm == PSMCT16S) ? 2u : fpsm == PSMCT24 ? 1u : 0u;
    u32 mask = fbmsk;
    if (framekind == 1 || !walpha) mask |= 0xFF000000u;
    const u32 bits_used = framekind == 2 ? 0x80F8F8F8u : 0xFFFFFFFFu;
    mask &= bits_used;
    if (mask == bits_used) wfb = false;
    if (!wfb && !wz) return;

    // where it draws
    const s32 scx0 = static_cast<s32>(c.scissor & 0x7FFu), scx1 = static_cast<s32>((c.scissor >> 16) & 0x7FFu) + 1;
    const s32 scy0 = static_cast<s32>((c.scissor >> 32) & 0x7FFu), scy1 = static_cast<s32>((c.scissor >> 48) & 0x7FFu) + 1;
    const s32 tex_w = static_cast<s32>(bwp(fbw) * 64);
    // (at a larger scale what lies between two GS pixels has pixels of the card too)
    const auto from_line = [](float low) { return static_cast<s32>(g_s > 1 ? std::floor(std::max(low, -4096.0f)) : std::ceil(std::max(low, -4096.0f))); };
    const s32 x0 = std::max({from_line(g_bx0), scx0, 0}), x1 = std::min({static_cast<s32>(std::ceil(std::min(g_bx1, 8192.0f))), scx1, tex_w});
    const s32 y0 = std::max({from_line(g_by0), scy0, 0}), y1 = std::min({static_cast<s32>(std::ceil(std::min(g_by1, 8192.0f))), scy1, static_cast<s32>(kMaxSide)});
    if (x0 >= x1 || y0 >= y1) return;
    if (framekind == 2 && fpsm == PSMCT16 && tme && wfb && !abe && !wz && ztst == 1 && (at_always || at_never) && try_shuffle(c)) return;

    // the blend
    const u32 ba = static_cast<u32>(c.alpha) & 3u, bb = static_cast<u32>(c.alpha >> 2) & 3u, bc = static_cast<u32>(c.alpha >> 4) & 3u, bd = static_cast<u32>(c.alpha >> 6) & 3u;
    const u32 fix = static_cast<u32>(c.alpha >> 32) & 0xFFu;
    bool need_dst = false, two = false;
    HwBlend hb{0, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD};
    bool blending = false;
    u8 cmask = 0;
    if (wfb) {
        for (int ch = 0; ch < 4; ++ch) {
            const u32 used = (bits_used >> (ch * 8)) & 0xFFu, m = (mask >> (ch * 8)) & 0xFFu;
            if (!m) cmask |= static_cast<u8>(1 << ch);
            else if (m != used) need_dst = true;  // some bits of a channel: only the shader can do that
        }
        if (date) need_dst = true;
        if (abe) {
            blending = true;
            const bool reads_dst = ba == 1 || bb == 1 || bd == 1 || bc == 1;
            if (ba == bb && bd != 1) blending = bd == 2;  // Cs as it is, or black
            if ((R.pabe & 1u) || !(R.colclamp & 1u)) need_dst = true;
            else if (framekind == 2 && reads_dst) need_dst = true;  // the 5-bit cut comes after the sum
            else if (g_opt.exact_blend && reads_dst) need_dst = true;
            else if (bc == 1 && ba != bb) {
                // the factor is the destination's alpha, which the card counts to 255 where the GS counts to 128: the sum twice
                if (framekind == 0 && ba == 0 && bb == 2 && bd == 1) hb = {0, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD}, two = true;
                else if (framekind == 0 && ba == 2 && bb == 0 && bd == 1) hb = {0, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT}, two = true;
                else need_dst = true;
                if (two && g_bprims <= g_opt.sw_prims && (fbw <= 4 || g_opt.exact_small)) need_dst = true, two = false;  // few enough to do it exactly, one by one
            } else if (!hw_blend(ba, bb, bd, hb)) need_dst = true;
            else if (hb.mode == 2 && hb.op != D3D11_BLEND_OP_ADD) need_dst = true;  // Cs*(1+f) would be cut to 255 before Cd*f is taken off
        }
    }

    // the texture first: it may need rows another buffer has, before this batch's writes make them stale
    Target *tc = nullptr, *tz = nullptr;
    const bool z_used = wz || ztst >= 2;
    const u32 need_h = static_cast<u32>(y1);
    if (wfb) tc = get_target(false, fbp, fbw, color_layout(fpsm), need_h);
    if (z_used) tz = get_target(true, zbp, fbw, depth_layout(zpsm), need_h);
    if (tc && tz && tc->s != tz->s) {
        // (not seen in this game) the depth buffer goes through memory to the colour buffer's scale
        flush_rows(*tz, tz->dirty);
        tz->s = tc->s;
        if (!alloc_target(*tz, tz->h)) return;
    }
    if (tc && tz && tc->h != tz->h) {
        Target *low = tc->h < tz->h ? tc : tz;
        flush_rows(*low, low->dirty);
        alloc_target(*low, kMaxSide);
    }
    if (!tc && !tz) return;
    if (tc) tc->psm = fpsm;
    if (tz) {
        tz->psm = zpsm;
        if (wz && zpsm == PSMZ32) tz->z32 = true;
    }
    TexUse tex;
    if (tme && wfb && !resolve_texture(c, tc, tz, tex)) {
        g_n.unsupported++;
        return;
    }

    // The card's blend factor ends at 1 where the GS's goes to 255/128. Where this batch's factor can be larger: its pixels with a
    // larger factor are drawn apart, from a copy of the buffer (or the whole batch is, one primitive at a time, when it is small).
    bool over = false;
    if (blending && !need_dst && !two && !g_ord) {
        const bool limited = hb.mode == 4 || hb.src == D3D11_BLEND_SRC1_COLOR || hb.src == D3D11_BLEND_INV_SRC1_COLOR || hb.dst == D3D11_BLEND_SRC1_COLOR || hb.dst == D3D11_BLEND_INV_SRC1_COLOR;
        u32 bound = fix;
        if (bc == 0) {
            const u32 av = g_bamax, at = tex.max_alpha, tfx = static_cast<u32>(c.tex0 >> 35) & 3u;
            const bool tcc = (c.tex0 >> 34) & 1u;
            bound = !tme || !tcc ? av : tfx == 0 ? std::min(255u, (at * av) >> 7) : tfx == 2 ? std::min(255u, at + av) : at;
        }
        if (limited && bound > 128) {
            if (g_bprims <= g_opt.sw_prims && (fbw <= 4 || g_opt.exact_small)) need_dst = true;
            else over = true, g_n.over_batches++;
        }
    }
    if (g_opt.overlap && !g_ord && (two || over)) [[unlikely]] {
        const s32 box[4] = {scx0, scy0, scx1, scy1};
        count_overlap(two ? 0 : 1, g_bvpp, box);
    }

    if (g_opt.log && framekind == 2 && tme) {
        const GpuVertex &v0 = g_bv[0], &v5 = g_bv[5 % g_bv.size()], &l0 = g_bv[g_bv.size() - 6 < g_bv.size() ? g_bv.size() - 6 : 0], &l5 = g_bv.back();
        NLOG("16-bit draw: fb %X bw %u psm %02X mask %08X tex0 %016llX tex1 %llX clamp %llX texa %llX test %llX alpha %llX abe %d fba %llX dthe %llX prims %u sprite %d | first %g,%g uv %g,%g q %g to %g,%g uv %g,%g rgba %08X | last %g,%g uv %g,%g to %g,%g uv %g,%g",
             fbp, fbw, fpsm, fbmsk, static_cast<unsigned long long>(c.tex0), static_cast<unsigned long long>(c.tex1), static_cast<unsigned long long>(c.clamp), static_cast<unsigned long long>(R.texa),
             static_cast<unsigned long long>(c.test), static_cast<unsigned long long>(c.alpha), abe, static_cast<unsigned long long>(c.fba), static_cast<unsigned long long>(R.dthe), g_bprims, g_bsprite,
             v0.x, v0.y, v0.s, v0.t, v0.q, v5.x, v5.y, v5.s, v5.t, v0.rgba, l0.x, l0.y, l0.s, l0.t, l5.x, l5.y, l5.s, l5.t);
    }

    // rows, and the ones a sprite writes whole, or several side by side (the game copies pictures in strips)
    u64 cover_c = 0, cover_z = 0;
    s32 whole_y0 = std::max(y0, static_cast<s32>(std::ceil(std::max(g_by0, -4096.0f)))), whole_y1 = y1;
    if (g_bsprite && g_bx0 <= 0.0f && scx0 == 0 && x1 >= tex_w && (g_bprims == 1 || strips_cover(tex_w, whole_y0, whole_y1)) && static_cast<u32>(R.scanmsk & 3u) < 2 && ztst == 1 && !date) {
        if (tc && framekind != 1 && mask == 0 && !need_dst && (!abe || !blending || (ba != 1 && bb != 1 && bd != 1 && bc != 1)) && (at_always || afail == 1)) {
            const s32 rh = static_cast<s32>(tc->row_height());
            cover_c = row_mask((whole_y0 + rh - 1) / rh, whole_y1 / rh - 1);
        }
        if (tz && wz && zpsm != PSMZ24 && (at_always || afail == 2)) {
            const s32 rh = static_cast<s32>(tz->row_height());
            cover_z = row_mask((whole_y0 + rh - 1) / rh, whole_y1 / rh - 1);
        }
        if (cover_c || cover_z) g_n.clears++;
    }
    if (tc) {
        const s32 rh = static_cast<s32>(tc->row_height());
        prepare_rows(*tc, row_mask(y0 / rh, (y1 - 1) / rh), cover_c, true);
    }
    if (tz) {
        const s32 rh = static_cast<s32>(tz->row_height());
        prepare_rows(*tz, row_mask(y0 / rh, (y1 - 1) / rh), cover_z, wz);
    }

    if (g_ord) {
        add_to_group(c, attr, tc, tz, tex, framekind, zpsm, mask | ~bits_used, at_always || at_never ? 0u : atst + 1u, wfb, wz, ztst);
        return;
    }

    // passes: the alpha test's ways to fail need the failing pixels drawn on their own
    struct Pass {
        u32 atst, pass;
        bool zwrite;
        u8 cmask;
        u32 mask_more;
    } passes[2];
    int np = 0;
    const u32 test = at_always || at_never ? 0u : atst + 1u;
    if (!test) passes[np++] = {0, 0, wz, cmask, 0};
    else if (afail == 0) passes[np++] = {test, 0, wz, cmask, 0};
    else if (afail == 1) {
        if (!wz) passes[np++] = {0, 0, false, cmask, 0};
        else passes[np++] = {test, 1, true, cmask, 0}, passes[np++] = {test, 2, false, cmask, 0};
    } else if (afail == 2) {
        if (!wfb) passes[np++] = {0, 0, wz, 0, 0};
        else {
            passes[np++] = {test, 1, wz, cmask, 0};
            if (wz) passes[np++] = {test, 2, true, 0, 0};
        }
    } else {
        if (!wz && !(cmask & 8) && !need_dst) passes[np++] = {0, 0, false, cmask, 0};
        else passes[np++] = {test, 1, wz, cmask, 0}, passes[np++] = {test, 2, false, static_cast<u8>(cmask & 7), 0xFF000000u};
    }

    PsConst pc{};
    pc.flags = (tme && wfb ? 1u : 0u) | (((c.tex0 >> 34) & 1u) ? 2u : 0u) | (fge ? 4u : 0u) | ((c.fba & 1u) && framekind != 1 ? 16u : 0u) | ((R.dthe & 1u) && g_opt.dither ? 32u : 0u) |
               ((R.colclamp & 1u) ? 64u : 0u) | (date ? 128u : 0u) | (datm ? 256u : 0u) | (((R.texa >> 15) & 1u) ? 512u : 0u) | ((R.pabe & 1u) ? 4096u : 0u);
    pc.tfx = static_cast<u32>(c.tex0 >> 35) & 3u;
    pc.aref = aref;
    pc.fix = fix;
    pc.fogcol = static_cast<u32>(R.fogcol) & 0xFFFFFFu;
    pc.ta0 = static_cast<u32>(R.texa) & 0xFFu, pc.ta1 = static_cast<u32>(R.texa >> 32) & 0xFFu;
    pc.texkind = tex.kind;
    pc.framekind = framekind;
    pc.zmax = zpsm == PSMZ24 ? 16777215.0f : (zpsm == PSMZ16 || zpsm == PSMZ16S) ? 65535.0f : 4294967040.0f;
    pc.abcd = abe ? (ba | (bb << 2) | (bc << 4) | (bd << 6)) : 0xFFFFFFFFu;
    pc.csel = bc;
    pc.tw = static_cast<s32>(std::min<u32>(static_cast<u32>(c.tex0 >> 26) & 0xFu, 10u)), pc.th = static_cast<s32>(std::min<u32>(static_cast<u32>(c.tex0 >> 30) & 0xFu, 10u));
    pc.wms = static_cast<u32>(c.clamp) & 3u, pc.wmt = static_cast<u32>(c.clamp >> 2) & 3u;
    pc.region[0] = static_cast<s32>((c.clamp >> 4) & 0x3FFu), pc.region[1] = static_cast<s32>((c.clamp >> 14) & 0x3FFu);
    pc.region[2] = static_cast<s32>((c.clamp >> 24) & 0x3FFu), pc.region[3] = static_cast<s32>((c.clamp >> 34) & 0x3FFu);
    for (int i = 0; i < 16; ++i) {
        const s32 v = static_cast<s32>((R.dimx >> (i * 4)) & 7u);
        pc.dimx[i / 4][i % 4] = v >= 4 ? v - 8 : v;
    }
    pc.mxl = static_cast<s32>(std::min<u32>(static_cast<u32>(c.tex1 >> 2) & 7u, 6u));
    pc.mmag = static_cast<s32>((c.tex1 >> 5) & 1u), pc.mmin = static_cast<s32>((c.tex1 >> 6) & 7u);
    pc.lodl = static_cast<s32>((c.tex1 >> 19) & 3u);
    pc.lodk16 = static_cast<s32>(static_cast<u32>(c.tex1 >> 32) << 20) >> 20;
    pc.levels = static_cast<s32>(tex.levels);
    pc.scale = static_cast<s32>(g_draw_s), pc.texscale = tex.kind ? static_cast<s32>(tex.scale) : 1;
    {
        const bool min_linear = pc.mmin == 1 || pc.mmin >= 4;
        const bool mip = pc.mmag != static_cast<s32>(min_linear) || (pc.mxl > 0 && pc.mmin >= 2);
        if (mip) pc.flags |= 1024u;
        else if (pc.mmag) pc.flags |= 8u;
        if (c.tex1 & 1u) pc.flags |= 2048u;
    }

    if (g_opt.stats) [[unlikely]] {
        // which blends the game uses and how each is done: 0 none, 1 the card's, 2 twice with the destination's alpha, 3 in the shader
        const u32 how = !wfb ? 9u : need_dst ? 3u : two ? 2u : blending ? 1u : 0u;
        const u32 key = (abe ? ba | (bb << 2) | (bc << 4) | (bd << 6) : 0x100u) | (how << 12) | (framekind << 16) | ((mask & 0xFFFFFFu ? 1u : 0u) << 20) | ((mask >> 24 ? 1u : 0u) << 21) |
                        ((bc == 2 && abe ? fix : 0u) << 24);
        auto &e = g_blend_use[key];
        e.first++, e.second += g_bprims;
        if (need_dst) {
            auto &w = g_sw_where[(fbp << 8) | fbw | (g_bprims <= g_opt.sw_prims ? 0x80000000u : 0u)];
            w.first++, w.second += static_cast<u64>(x1 - x0) * static_cast<u64>(y1 - y0);
        }
    }
    const u32 first = upload_vertices();
    const u32 count = static_cast<u32>(g_bv.size());
    pc.first = first, pc.rect = g_bvpp != 3;
    Target *size_of = tc ? tc : tz;
    g_draw_s = size_of->s;
    const s32 sc[4] = {std::max(scx0, 0), std::max(scy0, 0), std::min(scx1, static_cast<s32>(size_of->w)), std::min(scy1, static_cast<s32>(size_of->h))};
    g_n.batches++, g_n.prims += g_bprims;
    for (int p = 0; p < np; ++p) {
        const Pass &ps = passes[p];
        pc.atst = ps.atst, pc.pass = ps.pass;
        ID3D11DepthStencilState *ds = tz ? depth_state(static_cast<int>(ztst), ps.zwrite) : g_ds_off;
        ID3D11RenderTargetView *rtv = tc ? tc->rtv : nullptr;
        ID3D11DepthStencilView *dsv = tz ? tz->dsv : nullptr;
        if (need_dst && ps.cmask) {
            // the shader reads the destination from a copy and puts out the finished pixel
            pc.blend = 5;
            pc.fbmask = (mask | ps.mask_more) | ~bits_used;
            set_ps_const(pc);
            bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, g_dstcopy_srv, g_blend_off, ds);
            g_n.sw_batches++;
            if (g_bprims <= g_opt.sw_prims) {
                for (u32 k = 0; k < g_bprims; ++k) {
                    float px0 = 1e30f, py0 = 1e30f, px1 = -1e30f, py1 = -1e30f;
                    for (u32 i = 0; i < g_bvpp; ++i) {
                        const GpuVertex &v = g_bv[k * g_bvpp + i];
                        px0 = std::min(px0, v.x), py0 = std::min(py0, v.y), px1 = std::max(px1, v.x), py1 = std::max(py1, v.y);
                    }
                    const s32 bx0 = std::max(static_cast<s32>(std::ceil(std::max(px0, -4096.0f))), sc[0]), bx1 = std::min(static_cast<s32>(std::ceil(std::min(px1, 8192.0f))), sc[2]);
                    const s32 by0 = std::max(static_cast<s32>(std::ceil(std::max(py0, -4096.0f))), sc[1]), by1 = std::min(static_cast<s32>(std::ceil(std::min(py1, 8192.0f))), sc[3]);
                    if (bx0 >= bx1 || by0 >= by1) continue;
                    const D3D11_BOX box{static_cast<UINT>(bx0) * g_draw_s, static_cast<UINT>(by0) * g_draw_s, 0, static_cast<UINT>(bx1) * g_draw_s, static_cast<UINT>(by1) * g_draw_s, 1};
                    for_copy()->CopySubresourceRegion(g_dstcopy, 0, box.left, box.top, 0, tc->tex, 0, &box);
                    pc.first = first + k * g_bvpp;
                    set_ps_const(pc);
                    g_ctx->Draw(g_bvpp, 0);
                    g_n.draws++;
                }
                pc.first = first;
            } else {
                g_n.sw_inexact++;
                const D3D11_BOX box{static_cast<UINT>(std::max(x0, sc[0])) * g_draw_s, static_cast<UINT>(std::max(y0, sc[1])) * g_draw_s, 0, static_cast<UINT>(std::min(x1, sc[2])) * g_draw_s, static_cast<UINT>(std::min(y1, sc[3])) * g_draw_s, 1};
                if (box.left < box.right && box.top < box.bottom) {
                    for_copy()->CopySubresourceRegion(g_dstcopy, 0, box.left, box.top, 0, tc->tex, 0, &box);
                    g_ctx->Draw(count, 0);
                    g_n.draws++;
                }
            }
            continue;
        }
        pc.blend = blending ? hb.mode : 0;
        pc.fbmask = 0;
        if (over && ps.cmask) {
            // the pixels whose factor the card can take, then the others with the GS's own sum from a copy
            const u32 flags = pc.flags;
            pc.flags = flags | 8192u;
            set_ps_const(pc);
            bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, blend_state(true, hb.src, hb.dst, hb.op, ps.cmask), ds);
            g_ctx->Draw(count, 0);
            if (g_opt.over3 && ba == 0 && bb == 1 && bd == 1 && bc != 1) {
                // (Cs - Cd)*f + Cd with f = 1 + g over 1 is Cs*f - Cd*g. The card does that in three steps without reading the buffer:
                // Cd*g, then Cs*f as far as 255 minus that, then the rest of Cs*f on top. Each step ends in 0..255 exactly where the
                // GS's sum does. (Primitives of this batch that lie over each other take the steps together, not one after the other.)
                ID3D11DepthStencilState *test_only = tz ? depth_state(static_cast<int>(ztst), false) : g_ds_off;
                pc.flags = flags | 16384u;
                pc.blend = 6;
                set_ps_const(pc);
                bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, blend_state(true, D3D11_BLEND_ZERO, D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_OP_ADD, ps.cmask & 7), test_only);
                g_ctx->Draw(count, 0);
                pc.blend = 7;
                set_ps_const(pc);
                bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, blend_state(true, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_SUBTRACT, ps.cmask & 7), test_only);
                g_ctx->Draw(count, 0);
                pc.blend = 8;
                set_ps_const(pc);
                bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, blend_state(true, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, ps.cmask), ds);
                g_ctx->Draw(count, 0);
                g_n.draws += 4, g_n.over3++;
                pc.flags = flags;
                continue;
            }
            pc.flags = flags | 16384u;
            pc.blend = 5;
            pc.fbmask = (mask | ps.mask_more) | ~bits_used;
            set_ps_const(pc);
            const D3D11_BOX box{static_cast<UINT>(std::max(x0, sc[0])) * g_draw_s, static_cast<UINT>(std::max(y0, sc[1])) * g_draw_s, 0, static_cast<UINT>(std::min(x1, sc[2])) * g_draw_s, static_cast<UINT>(std::min(y1, sc[3])) * g_draw_s, 1};
            if (box.left < box.right && box.top < box.bottom) {
                bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, g_blend_off, ds);
                for_copy()->CopySubresourceRegion(g_dstcopy, 0, box.left, box.top, 0, tc->tex, 0, &box);
                bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, g_dstcopy_srv, g_blend_off, ds);
                g_ctx->Draw(count, 0);
            }
            g_n.draws += 2;
            pc.flags = flags;
            continue;
        }
        set_ps_const(pc);
        if (!ps.cmask) {
            bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, g_blend_none, ds);
            g_ctx->Draw(count, 0);
            g_n.draws++;
        } else if (two) {
            g_n.two_pass++;
            bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, blend_state(true, hb.src, hb.dst, hb.op, ps.cmask & 7), tz ? depth_state(static_cast<int>(ztst), false) : g_ds_off);
            g_ctx->Draw(count, 0);
            bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, blend_state(true, hb.src, hb.dst, hb.op, ps.cmask), ds);
            g_ctx->Draw(count, 0);
            g_n.draws += 2;
        } else {
            bind_draw(rtv, dsv, size_of->w, size_of->h, sc, tex.srv, nullptr, blend_state(blending, hb.src, hb.dst, hb.op, ps.cmask), ds);
            g_ctx->Draw(count, 0);
            g_n.draws++;
        }
    }
}

u64 g_seen_prims = 0, g_seen_batches = 0;
void count_overlap(int kind, u32 vpp, const s32 sc[4]) {
    Overlap &o = g_overlap[kind];
    o.batches++;
    const u32 n = static_cast<u32>(g_bv.size()) / vpp;
    if (n < 2) return;
    if (n > kOverlapPrims) {
        o.skipped++, o.skipped_prims += n;
        return;
    }
    struct Box {
        float x0, y0, x1, y1;
    };
    static std::vector<Box> boxes;
    boxes.resize(n);
    for (u32 k = 0; k < n; ++k) {
        Box b{1e30f, 1e30f, -1e30f, -1e30f};
        for (u32 i = 0; i < vpp; ++i) {
            const GpuVertex &v = g_bv[k * vpp + i];
            b.x0 = std::min(b.x0, v.x), b.y0 = std::min(b.y0, v.y), b.x1 = std::max(b.x1, v.x), b.y1 = std::max(b.y1, v.y);
        }
        b.x0 = std::max(b.x0, static_cast<float>(sc[0])), b.y0 = std::max(b.y0, static_cast<float>(sc[1])), b.x1 = std::min(b.x1, static_cast<float>(sc[2])), b.y1 = std::min(b.y1, static_cast<float>(sc[3]));
        boxes[k] = b;
    }
    // two triangles lie over each other when no edge of either has the other wholly on its far side (touching along an edge is not over)
    const auto apart = [&](u32 a, u32 b) {
        for (int e = 0; e < 3; ++e) {
            const GpuVertex &p = g_bv[a * 3 + e], &q = g_bv[a * 3 + (e + 1) % 3], &r = g_bv[a * 3 + (e + 2) % 3];
            const float nx = q.y - p.y, ny = p.x - q.x;
            const float side = (r.x - p.x) * nx + (r.y - p.y) * ny;
            bool all = true;
            for (int i = 0; i < 3 && all; ++i) {
                const GpuVertex &t = g_bv[b * 3 + i];
                const float d = (t.x - p.x) * nx + (t.y - p.y) * ny;
                all = side > 0.0f ? d <= 0.0f : d >= 0.0f;
            }
            if (all) return true;
        }
        return false;
    };
    bool any = false;
    for (u32 a = 0; a < n; ++a)
        for (u32 b = a + 1; b < n; ++b) {
            const float x0 = std::max(boxes[a].x0, boxes[b].x0), y0 = std::max(boxes[a].y0, boxes[b].y0), x1 = std::min(boxes[a].x1, boxes[b].x1), y1 = std::min(boxes[a].y1, boxes[b].y1);
            if (x1 - x0 < 1.0f / 16.0f || y1 - y0 < 1.0f / 16.0f) continue;
            if (vpp == 3 && (apart(a, b) || apart(b, a))) continue;
            any = true;
            o.pairs++;
            o.px += static_cast<u64>(std::ceil(x1 - x0) * std::ceil(y1 - y0));
        }
    if (any) o.with++;
}

void flush_batch() {
    if (g_bv.empty()) return;
    Timed timed(kTimeBatch);
    g_seen_prims += g_bprims, g_seen_batches++;
    draw_batch();
    reset_batch();
}

// ---------------------------------------------------------------------------------------------------------------- registers and vertices
u64 g_lines = 0, g_points = 0;

void add_vertex(float x, float y, u32 z, float s, float t, float q, u32 rgba, u8 f) {
    g_bv.push_back(GpuVertex{x, y, z, s, t, q, rgba, f});
    g_bamax = std::max(g_bamax, rgba >> 24);
    g_bx0 = std::min(g_bx0, x), g_bx1 = std::max(g_bx1, x), g_by0 = std::min(g_by0, y), g_by1 = std::max(g_by1, y);
}

void draw_prim() {
    const u32 attr = eff_prim(), prim = attr & 7u;
    const Context &c = R.ctx[(attr >> 9) & 1u];
    // what only changes with PRIM, TEX0 and XYOFFSET, kept from one primitive to the next
    static struct Setup {
        u32 attr = ~0u;
        u64 tex0 = ~0ull, xyoffset = ~0ull;
        float ofx, ofy, tw, th;
    } su;
    if (su.attr != attr || su.tex0 != c.tex0 || su.xyoffset != c.xyoffset) [[unlikely]] {
        su.attr = attr, su.tex0 = c.tex0, su.xyoffset = c.xyoffset;
        su.ofx = static_cast<float>(c.xyoffset & 0xFFFFu), su.ofy = static_cast<float>((c.xyoffset >> 32) & 0xFFFFu);
        su.tw = static_cast<float>(1u << std::min<u32>(static_cast<u32>(c.tex0 >> 26) & 0xFu, 10u)), su.th = static_cast<float>(1u << std::min<u32>(static_cast<u32>(c.tex0 >> 30) & 0xFu, 10u));
    }
    const bool tme = attr & 0x10u, fst = attr & 0x100u, iip = attr & 0x8u;
    const float ofx = su.ofx, ofy = su.ofy, tw = su.tw, th = su.th;
    const u32 cls = prim == 6 ? 1u : prim >= 3 ? 0u : 2u;
    const u32 vpp = cls == 0 ? 3u : 6u;
    if (!g_bv.empty() && (g_bvpp != vpp || g_bsprite != (cls == 1) || g_bv.size() >= 180000)) [[unlikely]] flush_batch();
    g_bvpp = vpp, g_bsprite = cls == 1;
    const auto px = [&](const QueuedVertex &v) { return (static_cast<float>(v.x) - ofx) / 16.0f; };
    const auto py = [&](const QueuedVertex &v) { return (static_cast<float>(v.y) - ofy) / 16.0f; };
    const auto ts = [&](const QueuedVertex &v) { return !tme ? 0.0f : fst ? static_cast<float>(v.u) / 16.0f : v.s * tw; };
    const auto tt = [&](const QueuedVertex &v) { return !tme ? 0.0f : fst ? static_cast<float>(v.v) / 16.0f : v.t * th; };
    const auto tq = [&](const QueuedVertex &v) { return !tme || fst ? 1.0f : v.q; };
    const auto bbox_uv = [&](float s, float t, float q) {
        const float d = q != 0.0f ? q : 1.0f;
        const float u = s / d, v = t / d;
        g_bu0 = std::min(g_bu0, u), g_bu1 = std::max(g_bu1, u), g_bv0 = std::min(g_bv0, v), g_bv1 = std::max(g_bv1, v);
    };
    if (cls == 0) {
        const QueuedVertex *v = g_q;
        const float x0 = px(v[0]), y0 = py(v[0]), x1 = px(v[1]), y1 = py(v[1]), x2 = px(v[2]), y2 = py(v[2]);
        const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (area == 0.0f) return;
        GpuVertex *o = g_bv.grow(3);
        const u32 flat = v[2].rgba;
        if (!tme) {
            o[0] = GpuVertex{x0, y0, v[0].z, 0.0f, 0.0f, 1.0f, iip ? v[0].rgba : flat, v[0].f};
            o[1] = GpuVertex{x1, y1, v[1].z, 0.0f, 0.0f, 1.0f, iip ? v[1].rgba : flat, v[1].f};
            o[2] = GpuVertex{x2, y2, v[2].z, 0.0f, 0.0f, 1.0f, flat, v[2].f};
        } else if (fst) {
            o[0] = GpuVertex{x0, y0, v[0].z, static_cast<float>(v[0].u) / 16.0f, static_cast<float>(v[0].v) / 16.0f, 1.0f, iip ? v[0].rgba : flat, v[0].f};
            o[1] = GpuVertex{x1, y1, v[1].z, static_cast<float>(v[1].u) / 16.0f, static_cast<float>(v[1].v) / 16.0f, 1.0f, iip ? v[1].rgba : flat, v[1].f};
            o[2] = GpuVertex{x2, y2, v[2].z, static_cast<float>(v[2].u) / 16.0f, static_cast<float>(v[2].v) / 16.0f, 1.0f, flat, v[2].f};
        } else {
            o[0] = GpuVertex{x0, y0, v[0].z, v[0].s * tw, v[0].t * th, v[0].q, iip ? v[0].rgba : flat, v[0].f};
            o[1] = GpuVertex{x1, y1, v[1].z, v[1].s * tw, v[1].t * th, v[1].q, iip ? v[1].rgba : flat, v[1].f};
            o[2] = GpuVertex{x2, y2, v[2].z, v[2].s * tw, v[2].t * th, v[2].q, flat, v[2].f};
        }
        put_area(o, area);
        g_bounds_done = false, g_vbounds_done = !tme;
        ++g_bprims;
        return;
    }
    if (cls == 1) {
        const QueuedVertex &a = g_q[0], &b = g_q[1];
        const float x0 = px(a), y0 = py(a), x1 = px(b), y1 = py(b);
        const float q = tq(b);
        const float s0 = ts(a), t0 = tt(a), s1 = ts(b), t1 = tt(b);
        // the texture coordinate at a pixel is counted from the first corner, whichever side that is on
        const float xs[2] = {x0, x1}, ys[2] = {y0, y1}, ss[2] = {s0, s1}, tts[2] = {t0, t1};
        const int order[6][2] = {{0, 1}, {1, 0}, {0, 0}, {0, 1}, {1, 0}, {1, 1}};
        for (const auto &o : order) add_vertex(xs[o[0]], ys[o[1]], b.z, ss[o[0]], tts[o[1]], q, b.rgba, b.f);
        if (tme) {
            // where the texture is read: at the first and the last pixel of each direction, not at the corners
            const auto at = [](float c0, float c1, float v0, float v1, bool last) {
                const float lo = std::min(c0, c1), hi = std::max(c0, c1);
                const float p = last ? std::max(std::ceil(hi) - 1.0f, std::ceil(lo)) : std::ceil(lo);
                return c1 != c0 ? v0 + (v1 - v0) * ((p - c0) / (c1 - c0)) : v0;
            };
            bbox_uv(at(x0, x1, s0, s1, false), at(y0, y1, t0, t1, false), q), bbox_uv(at(x0, x1, s0, s1, true), at(y0, y1, t0, t1, true), q);
        }
        ++g_bprims;
        return;
    }
    // points and lines: a square for every pixel
    float x0, y0, x1, y1;
    const QueuedVertex &a = g_q[0], &b = prim == 0 ? g_q[0] : g_q[1];
    if (prim == 0) {
        x0 = std::trunc(px(a)), y0 = std::trunc(py(a)), x1 = x0 + 1.0f, y1 = y0 + 1.0f;
        ++g_points;
        const u32 rgba = a.rgba;
        const float s = ts(a), t = tt(a), q = tq(a);
        const float xs[2] = {x0, x1}, ys[2] = {y0, y1};
        const int order[6][2] = {{0, 1}, {1, 0}, {0, 0}, {0, 1}, {1, 0}, {1, 1}};
        for (const auto &o : order) add_vertex(xs[o[0]], ys[o[1]], a.z, s, t, q, rgba, a.f);
        if (tme) bbox_uv(s, t, q);
        ++g_bprims;
        return;
    }
    if (a.x == b.x && a.y == b.y) return;
    ++g_lines;
    // A line, pixel by pixel as raster.cpp walks it (line and lerp3): each pixel is a square of its own with the values worked out here.
    x0 = px(a), y0 = py(a), x1 = px(b), y1 = py(b);
    const int steps = static_cast<int>(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)));
    const auto channel = [&](int shift, float t) {
        const float ca = static_cast<float>(((iip ? a.rgba : b.rgba) >> shift) & 0xFFu), cb = static_cast<float>((b.rgba >> shift) & 0xFFu);
        return static_cast<u32>(static_cast<int>(ca + (cb - ca) * t + (cb - ca) * 0.0f)) & 0xFFu;
    };
    const float sa = !tme ? 0.0f : fst ? static_cast<float>(a.u) : a.s, sb = !tme ? 0.0f : fst ? static_cast<float>(b.u) : b.s;
    const float ta = !tme ? 0.0f : fst ? static_cast<float>(a.v) : a.t, tb = !tme ? 0.0f : fst ? static_cast<float>(b.v) : b.t;
    const float qa = !tme || fst ? 1.0f : a.q, qb = !tme || fst ? 1.0f : b.q;
    const float scale_s = fst ? 1.0f / 16.0f : tw, scale_t = fst ? 1.0f / 16.0f : th;
    for (int i = 0; i < std::max(steps, 1); ++i) {
        const float t = steps ? static_cast<float>(i) / static_cast<float>(steps) : 0.0f;
        const float wa = 1.0f - t;
        const float lx = static_cast<float>(std::lround(x0 + (x1 - x0) * t)), ly = static_cast<float>(std::lround(y0 + (y1 - y0) * t));
        const u32 rgba = channel(0, t) | (channel(8, t) << 8) | (channel(16, t) << 16) | (channel(24, t) << 24);
        const float s = (sa * wa + sb * t + sb * 0.0f) * scale_s, tt2 = (ta * wa + tb * t + tb * 0.0f) * scale_t, q = qa * wa + qb * t + qb * 0.0f;
        const float fa = static_cast<float>(a.f), fb = static_cast<float>(b.f);
        const u8 fog = static_cast<u8>(static_cast<int>(fa + (fb - fa) * t + (fb - fa) * 0.0f));
        const double za = static_cast<double>(a.z), zb = static_cast<double>(b.z);
        const u32 z = static_cast<u32>(std::clamp(za + (zb - za) * static_cast<double>(t) + (zb - za) * 0.0, 0.0, 4294967295.0));
        const float xs[2] = {lx, lx + 1.0f}, ys[2] = {ly, ly + 1.0f};
        const int order[6][2] = {{0, 1}, {1, 0}, {0, 0}, {0, 1}, {1, 0}, {1, 1}};
        for (const auto &o : order) add_vertex(xs[o[0]], ys[o[1]], z, s, tt2, q, rgba, fog);
        if (tme) bbox_uv(s, tt2, q);
        ++g_bprims;
    }
}

void vertex(u32 x, u32 y, u32 z, u8 f, bool draw) {
    if (g_qn >= 3) g_qn = 2;
    QueuedVertex &v = g_q[g_qn++];
    v.x = static_cast<s32>(x), v.y = static_cast<s32>(y), v.z = z, v.f = f;
    v.rgba = static_cast<u32>(R.rgbaq);
    const u32 qbits = static_cast<u32>(R.rgbaq >> 32), sbits = static_cast<u32>(R.st), tbits = static_cast<u32>(R.st >> 32);
    std::memcpy(&v.q, &qbits, 4), std::memcpy(&v.s, &sbits, 4), std::memcpy(&v.t, &tbits, 4);
    v.u = static_cast<u32>(R.uv) & 0x3FFFu, v.v = static_cast<u32>(R.uv >> 16) & 0x3FFFu;
    const u32 prim = static_cast<u32>(R.prim) & 7u;
    const int needed = prim == 0 ? 1 : (prim == 1 || prim == 2 || prim == 6) ? 2 : prim == 7 ? 1 : 3;
    if (g_qn < needed) return;
    if (draw && prim != 7) draw_prim();
    switch (prim) {
    case 2: g_q[0] = g_q[1], g_qn = 1; break;
    case 4: g_q[0] = g_q[1], g_q[1] = g_q[2], g_qn = 2; break;
    case 5: g_q[1] = g_q[2], g_qn = 2; break;
    default: g_qn = 0; break;
    }
}

struct ClutKey {
    u32 cbp = ~0u, bits = ~0u, texclut = ~0u, checked = 0;
} g_clut_key;

// The colour tables the game loads over and over (its textures are re-uploaded into three slots, each with its own table): what the
// chip's table was after each load, by where it was loaded from, good while those bytes and the table before are the same.
struct ClutKept {
    u32 checked = 0;
    u64 before = 0, after = 0;
    u32 clut[512];
};
std::unordered_map<u64, ClutKept> g_clut_kept;

void tex0_clut(u64 tex0) {
    const u32 cld = static_cast<u32>(tex0 >> 61) & 7u;
    if (cld == 0) return;
    const u32 cbp = static_cast<u32>(tex0 >> 37) & 0x3FFFu;
    if ((cld == 4 && g_clut_cbp[0] == cbp) || (cld == 5 && g_clut_cbp[1] == cbp) || cld > 5) return;
    // the same load as the last one, from bytes that did not change since: nothing to do
    const u32 psm = static_cast<u32>(tex0 >> 20) & 0x3Fu;
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    const u32 bits = (static_cast<u32>(tex0 >> 51) & 0x7FFu) | (eight ? 0x1000u : 0u);  // CPSM, CSM, CSA
    const u32 texclut = (tex0 >> 55) & 1u ? static_cast<u32>(R.texclut) : 0u;
    if (g_clut_key.cbp == cbp && g_clut_key.bits == bits && g_clut_key.texclut == texclut) {
        bool dirty = false;
        for (const auto &t : g_targets)
            if (t->dirty && (rows_touching(*t, cbp * 256, cbp * 256 + 8192) & t->dirty)) dirty = true;
        u32 newest = 0;
        for (u32 k = 0; k < 32; ++k) newest = std::max(newest, g_block_gen[(cbp + k) & 16383]);
        if (!dirty && newest <= g_clut_key.checked && (texclut == 0)) {
            if (cld == 2 || cld == 4) g_clut_cbp[0] = cbp;
            if (cld == 3 || cld == 5) g_clut_cbp[1] = cbp;
            return;
        }
    }
    Timed timed(kTimeClut);
    const u64 before = g_clut_hash;
    u32 old[512];
    std::memcpy(old, g_clut, sizeof old);
    {
        const u64 key = cbp | (static_cast<u64>(bits) << 14) | (static_cast<u64>(texclut) << 32);
        ClutKept &kept = g_clut_kept[key];
        bool good = kept.checked && kept.before == before && texclut == 0;
        if (good) {
            for (const auto &t : g_targets)
                if (t->dirty && (rows_touching(*t, cbp * 256, cbp * 256 + 8192) & t->dirty)) good = false;
            for (u32 k = 0; k < 32 && good; ++k) good = g_block_gen[(cbp + k) & 16383] <= kept.checked;
        }
        if (good) {
            std::memcpy(g_clut, kept.clut, sizeof g_clut);
            g_clut_hash = kept.after;
            if (cld == 2 || cld == 4) g_clut_cbp[0] = cbp;
            if (cld == 3 || cld == 5) g_clut_cbp[1] = cbp;
            kept.checked = g_gen;
        } else {
            load_clut(tex0);
            kept.checked = g_gen, kept.before = before, kept.after = g_clut_hash;
            std::memcpy(kept.clut, g_clut, sizeof g_clut);
            if (g_clut_kept.size() > 4096) g_clut_kept.clear();
        }
    }
    if (g_clut_hash != before) {
        // the batch so far was made with the colours before
        if (!g_bv.empty()) {
            u32 now[512];
            std::memcpy(now, g_clut, sizeof now);
            std::memcpy(g_clut, old, sizeof old);
            const u64 h = g_clut_hash;
            g_clut_hash = before;
            flush_batch();
            std::memcpy(g_clut, now, sizeof now);
            g_clut_hash = h;
        }
    }
    g_clut_key = {cbp, bits, texclut, g_gen};
}

void write_reg(u32 reg, u64 value) {
    const auto set = [&](u64 &to) {
        if (to != value) {
            flush_batch();
            to = value;
        }
    };
    switch (reg) {
    case 0x00:
        if ((R.prmodecont & 1u) && ((R.prim ^ value) & 0x7F8u)) flush_batch();
        R.prim = value;
        g_qn = 0;
        break;
    case 0x01: R.rgbaq = value; break;
    case 0x02: R.st = value; break;
    case 0x03: R.uv = value; break;
    case 0x04: vertex(static_cast<u32>(value) & 0xFFFFu, static_cast<u32>(value >> 16) & 0xFFFFu, static_cast<u32>(value >> 32) & 0xFFFFFFu, static_cast<u8>(value >> 56), true); break;
    case 0x05: vertex(static_cast<u32>(value) & 0xFFFFu, static_cast<u32>(value >> 16) & 0xFFFFu, static_cast<u32>(value >> 32), static_cast<u8>(R.fog >> 56), true); break;
    case 0x06: case 0x07:
        set(R.ctx[reg - 6].tex0);
        tex0_clut(value);
        break;
    case 0x08: case 0x09: set(R.ctx[reg - 8].clamp); break;
    case 0x0A: R.fog = value; break;
    case 0x0C: vertex(static_cast<u32>(value) & 0xFFFFu, static_cast<u32>(value >> 16) & 0xFFFFu, static_cast<u32>(value >> 32) & 0xFFFFFFu, static_cast<u8>(value >> 56), false); break;
    case 0x0D: vertex(static_cast<u32>(value) & 0xFFFFu, static_cast<u32>(value >> 16) & 0xFFFFu, static_cast<u32>(value >> 32), static_cast<u8>(R.fog >> 56), false); break;
    case 0x14: case 0x15: set(R.ctx[reg - 0x14].tex1); break;
    case 0x16: case 0x17: {
        Context &c = R.ctx[reg - 0x16];
        const u64 mask = 0xFFFFFFE0'03F00000ull;
        const u64 next = (c.tex0 & ~mask) | (value & mask);
        if (next != c.tex0) flush_batch(), c.tex0 = next;
        tex0_clut(c.tex0);
        break;
    }
    case 0x18: case 0x19: R.ctx[reg - 0x18].xyoffset = value; break;  // taken at each vertex kick
    case 0x1A: set(R.prmodecont); break;
    case 0x1B: set(R.prmode); break;
    case 0x1C: set(R.texclut); break;
    case 0x22: set(R.scanmsk); break;
    case 0x34: case 0x35: set(R.ctx[reg - 0x34].miptbp1); break;
    case 0x36: case 0x37: set(R.ctx[reg - 0x36].miptbp2); break;
    case 0x3B: set(R.texa); break;
    case 0x3D: set(R.fogcol); break;
    case 0x3F: flush_batch(); break;
    case 0x40: case 0x41: set(R.ctx[reg - 0x40].scissor); break;
    case 0x42: case 0x43: set(R.ctx[reg - 0x42].alpha); break;
    case 0x44: set(R.dimx); break;
    case 0x45: set(R.dthe); break;
    case 0x46: set(R.colclamp); break;
    case 0x47: case 0x48: set(R.ctx[reg - 0x47].test); break;
    case 0x49: set(R.pabe); break;
    case 0x4A: case 0x4B: set(R.ctx[reg - 0x4A].fba); break;
    case 0x4C: case 0x4D: set(R.ctx[reg - 0x4C].frame); break;
    case 0x4E: case 0x4F: set(R.ctx[reg - 0x4E].zbuf); break;
    case 0x50: R.bitbltbuf = value; break;
    case 0x51: R.trxpos = value; break;
    case 0x52: R.trxreg = value; break;
    case 0x53: start_transfer(value); break;
    case 0x54: image_data(reinterpret_cast<const u8 *>(&value), 8); break;
    default: break;
    }
}

void write_packed(u32 reg, const u64 d[2]) {
    const u32 w0 = static_cast<u32>(d[0]), w1 = static_cast<u32>(d[0] >> 32), w2 = static_cast<u32>(d[1]), w3 = static_cast<u32>(d[1] >> 32);
    switch (reg) {
    case 0x0: write_reg(0x00, d[0] & 0x7FFu); break;
    case 0x1: {
        u32 qbits;
        std::memcpy(&qbits, &R.q, 4);
        R.rgbaq = (w0 & 0xFFu) | ((w1 & 0xFFu) << 8) | ((w2 & 0xFFu) << 16) | ((w3 & 0xFFu) << 24) | (static_cast<u64>(qbits) << 32);
        break;
    }
    case 0x2:
        R.st = d[0];
        std::memcpy(&R.q, &w2, 4);
        break;
    case 0x3: R.uv = (w0 & 0x3FFFu) | ((w1 & 0x3FFFu) << 16); break;
    case 0x4: vertex(w0 & 0xFFFFu, w1 & 0xFFFFu, (w2 >> 4) & 0xFFFFFFu, static_cast<u8>((w3 >> 4) & 0xFFu), !((d[1] >> 47) & 1u)); break;
    case 0x5: vertex(w0 & 0xFFFFu, w1 & 0xFFFFu, w2, static_cast<u8>(R.fog >> 56), !((d[1] >> 47) & 1u)); break;
    case 0xA: R.fog = static_cast<u64>((w3 >> 4) & 0xFFu) << 56; break;
    case 0xC: vertex(w0 & 0xFFFFu, w1 & 0xFFFFu, (w2 >> 4) & 0xFFFFFFu, static_cast<u8>((w3 >> 4) & 0xFFu), false); break;
    case 0xD: vertex(w0 & 0xFFFFu, w1 & 0xFFFFu, w2, static_cast<u8>(R.fog >> 56), false); break;
    case 0xE: write_reg(static_cast<u32>(d[1] & 0xFFu), d[0]); break;
    case 0xF: case 0xB: break;
    default: write_reg(reg, d[0]); break;
    }
}

// A PACKED run of whole (STQ, RGBAQ, XYZF2 or XYZ2) loops for triangles, strips and fans: what write_packed, vertex and draw_prim do
// for each of its quadwords, with what stays the same through the run (PRIM, TEX0, XYOFFSET, UV, FOG) taken once. Nearly every vertex of
// the race comes this way (VU1's strips), about 175,000 a frame. False when the run is not of that kind: the caller goes one by one.
bool packed_triangles(const u8 *data, u32 n, bool xyzf) {
    const u32 attr = eff_prim(), prim = attr & 7u;
    if (prim < 3 || prim > 5 || n < 3 || g_qn > 2 || !g_runs) return false;
    const Context &c = R.ctx[(attr >> 9) & 1u];
    const float ofx = static_cast<float>(c.xyoffset & 0xFFFFu), ofy = static_cast<float>((c.xyoffset >> 32) & 0xFFFFu);
    const float tw = static_cast<float>(1u << std::min<u32>(static_cast<u32>(c.tex0 >> 26) & 0xFu, 10u)), th = static_cast<float>(1u << std::min<u32>(static_cast<u32>(c.tex0 >> 30) & 0xFu, 10u));
    const bool tme = attr & 0x10u, fst = attr & 0x100u, iip = attr & 0x8u;
    const u32 uv_u = static_cast<u32>(R.uv) & 0x3FFFu, uv_v = static_cast<u32>(R.uv >> 16) & 0x3FFFu;
    const float fu = static_cast<float>(uv_u) / 16.0f, fv = static_cast<float>(uv_v) / 16.0f;
    const u32 fog_now = static_cast<u32>(R.fog >> 56);
    const auto queued = [&](const u8 *p) {  // one loop as vertex() keeps it
        u32 w[12];
        std::memcpy(w, p, 48);
        QueuedVertex v;
        v.x = static_cast<s32>(w[8] & 0xFFFFu), v.y = static_cast<s32>(w[9] & 0xFFFFu);
        v.z = xyzf ? (w[10] >> 4) & 0xFFFFFFu : w[10];
        v.f = static_cast<u8>(xyzf ? (w[11] >> 4) & 0xFFu : fog_now);
        v.rgba = (w[4] & 0xFFu) | ((w[5] & 0xFFu) << 8) | ((w[6] & 0xFFu) << 16) | ((w[7] & 0xFFu) << 24);
        std::memcpy(&v.s, &w[0], 4), std::memcpy(&v.t, &w[1], 4), std::memcpy(&v.q, &w[2], 4);
        v.u = uv_u, v.v = uv_v;
        return v;
    };
    const auto made = [&](const QueuedVertex &v) {  // and as draw_prim hands it to the card
        GpuVertex g;
        g.x = (static_cast<float>(v.x) - ofx) / 16.0f, g.y = (static_cast<float>(v.y) - ofy) / 16.0f;
        g.z = v.z;
        if (!tme) g.s = 0.0f, g.t = 0.0f, g.q = 1.0f;
        else if (fst) g.s = fu, g.t = fv, g.q = 1.0f;
        else g.s = v.s * tw, g.t = v.t * th, g.q = v.q;
        g.rgba = v.rgba, g.fog = v.f;
        return g;
    };
    GpuVertex cv[3];
    int from[3] = {-1, -2, -3};  // where each queued vertex came from: a loop of the run, or -1 - k for g_q[k]
    int qn = g_qn;
    for (int k = 0; k < qn; ++k) cv[k] = made(g_q[k]);
    bool first = true;
    for (u32 j = 0; j < n; ++j) {
        u32 w[12];
        std::memcpy(w, data + static_cast<std::size_t>(j) * 48, 48);
        GpuVertex &g = cv[qn];
        from[qn++] = static_cast<int>(j);
        g.x = (static_cast<float>(static_cast<s32>(w[8] & 0xFFFFu)) - ofx) / 16.0f, g.y = (static_cast<float>(static_cast<s32>(w[9] & 0xFFFFu)) - ofy) / 16.0f;
        g.z = xyzf ? (w[10] >> 4) & 0xFFFFFFu : w[10];
        if (!tme) g.s = 0.0f, g.t = 0.0f, g.q = 1.0f;
        else if (fst) g.s = fu, g.t = fv, g.q = 1.0f;
        else {
            float s, t;
            std::memcpy(&s, &w[0], 4), std::memcpy(&t, &w[1], 4), std::memcpy(&g.q, &w[2], 4);
            g.s = s * tw, g.t = t * th;
        }
        g.rgba = (w[4] & 0xFFu) | ((w[5] & 0xFFu) << 8) | ((w[6] & 0xFFu) << 16) | ((w[7] & 0xFFu) << 24);
        g.fog = xyzf ? (w[11] >> 4) & 0xFFu : fog_now;
        if (qn < 3) continue;
        if (!(w[11] & 0x8000u)) {
            if (first || g_bv.size() >= 180000) [[unlikely]] {
                if (!g_bv.empty() && (g_bvpp != 3 || g_bsprite || g_bv.size() >= 180000)) flush_batch();
                g_bvpp = 3, g_bsprite = false, first = false;
            }
            if (const float area = (cv[1].x - cv[0].x) * (cv[2].y - cv[0].y) - (cv[2].x - cv[0].x) * (cv[1].y - cv[0].y); area != 0.0f) {
                GpuVertex *o = g_bv.grow(3);
                o[0] = cv[0], o[1] = cv[1], o[2] = cv[2];
                if (!iip) o[0].rgba = o[1].rgba = cv[2].rgba;
                put_area(o, area);
                g_bounds_done = false, g_vbounds_done = !tme;
                ++g_bprims;
            }
        }
        switch (prim) {
        case 4: cv[0] = cv[1], cv[1] = cv[2], from[0] = from[1], from[1] = from[2], qn = 2; break;
        case 5: cv[1] = cv[2], from[1] = from[2], qn = 2; break;
        default: qn = 0; break;
        }
    }
    // the registers and the vertex queue as the last loop leaves them
    const QueuedVertex old[3] = {g_q[0], g_q[1], g_q[2]};
    for (int k = 0; k < qn; ++k) g_q[k] = from[k] < 0 ? old[-1 - from[k]] : queued(data + static_cast<std::size_t>(from[k]) * 48);
    g_qn = qn;
    const QueuedVertex last = queued(data + static_cast<std::size_t>(n - 1) * 48);
    u32 qbits;
    std::memcpy(&qbits, &last.q, 4);
    std::memcpy(&R.st, data + static_cast<std::size_t>(n - 1) * 48, 8);
    std::memcpy(&R.q, &qbits, 4);
    R.rgbaq = last.rgba | (static_cast<u64>(qbits) << 32);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------- GIF packets
struct Path {
    bool active = false;
    u32 nloop = 0, loop = 0, nreg = 0, reg = 0, flg = 0;
    u64 regs = 0;
    bool eop = false;
} g_paths[4];

void gif_transfer(int path, const u8 *data, u32 qwc) {
    Path &p = g_paths[path & 3];
    for (u32 i = 0; i < qwc; ++i) {
        u64 d[2];
        std::memcpy(d, data + static_cast<std::size_t>(i) * 16, 16);
        if (!p.active) {
            p.nloop = static_cast<u32>(d[0]) & 0x7FFFu;
            p.eop = (d[0] >> 15) & 1u;
            p.flg = static_cast<u32>(d[0] >> 58) & 3u;
            p.nreg = static_cast<u32>(d[0] >> 60) & 0xFu;
            if (!p.nreg) p.nreg = 16;
            p.regs = d[1];
            p.loop = p.reg = 0;
            R.q = 1.0f;
            if (((d[0] >> 46) & 1u) && p.flg == 0) write_reg(0x00, (d[0] >> 47) & 0x7FFu);
            p.active = p.nloop != 0;
            continue;
        }
        switch (p.flg) {
        case 0:
            if (p.reg == 0 && p.nreg == 3 && ((p.regs & 0xFFFu) == 0x412u || (p.regs & 0xFFFu) == 0x512u)) {
                const u32 n = std::min((qwc - i) / 3, p.nloop - p.loop);
                if (packed_triangles(data + static_cast<std::size_t>(i) * 16, n, (p.regs & 0xF00u) == 0x400u)) {
                    p.loop += n;
                    i += n * 3 - 1;
                    if (p.loop >= p.nloop) p.active = false;
                    break;
                }
            }
            write_packed(static_cast<u32>(p.regs >> (p.reg * 4)) & 0xFu, d);
            if (++p.reg >= p.nreg) {
                p.reg = 0;
                if (++p.loop >= p.nloop) p.active = false;
            }
            break;
        case 1:
            for (int half = 0; half < 2 && p.active; ++half) {
                const u32 r = static_cast<u32>(p.regs >> (p.reg * 4)) & 0xFu;
                if (r != 0xE && r != 0xF) write_reg(r, d[half]);  // gs.cpp: REGLIST has no A+D
                if (++p.reg >= p.nreg) {
                    p.reg = 0;
                    if (++p.loop >= p.nloop) p.active = false;
                }
            }
            break;
        default: {
            const u32 run = std::min(qwc - i, p.nloop - p.loop);
            image_data(data + static_cast<std::size_t>(i) * 16, static_cast<std::size_t>(run) * 16);
            p.loop += run;
            i += run - 1;
            if (p.loop >= p.nloop) p.active = false;
            break;
        }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------- the picture
PrivRegs g_regs{};
bool g_have_regs = false;
u64 g_presented = 0;
double g_busy_ms = 0.0, g_xsync_ms = 0.0;
double g_busy_part[4] = {};  // GIF data, downloads, vertical blank, picture

struct Shown {
    bool ok = false;
    u32 fbp = 0, fbw = 0, psm = 0, dbx = 0, dby = 0, w = 0, h = 0;
    bool halved = false;
    s32 x = 0, y = 0;  // circuit 1: where its rectangle starts in the picture
    u32 alpha = 0;     // and how much of it is seen, of 255 (0: not at all)
};
// The first read circuit as PMODE (both on, MMOD: the fixed ALP, SLBG clear: over circuit 2) lays it over the second.
Shown shown_over() {
    Shown o;
    const PrivRegs &r = g_regs;
    if (!g_opt.merge || !g_have_regs || (r.pmode & 3u) != 3u || !(r.pmode & 0x20u) || (r.pmode & 0x80u) || (r.dispfb1 == r.dispfb2 && r.display1 == r.display2)) return o;
    const u32 magh1 = (static_cast<u32>(r.display1 >> 23) & 0xFu) + 1, magh2 = (static_cast<u32>(r.display2 >> 23) & 0xFu) + 1;
    const u32 magv1 = (static_cast<u32>(r.display1 >> 27) & 3u) + 1, magv2 = (static_cast<u32>(r.display2 >> 27) & 3u) + 1;
    if (magh1 != magh2 || magv1 != magv2) return o;  // (not seen in this game)
    o.x = (static_cast<s32>(r.display1 & 0xFFFu) - static_cast<s32>(r.display2 & 0xFFFu)) / static_cast<s32>(magh2);
    o.y = (static_cast<s32>((r.display1 >> 12) & 0x7FFu) - static_cast<s32>((r.display2 >> 12) & 0x7FFu)) / static_cast<s32>(magv2);
    if (g_opt.merge < 2 && r.dispfb1 == r.dispfb2 && std::abs(o.x) <= 1 && std::abs(o.y) <= 1) return o;
    const u64 fb = r.dispfb1;
    o.fbp = (static_cast<u32>(fb) & 0x1FFu) * 32, o.fbw = static_cast<u32>(fb >> 9) & 0x3Fu, o.psm = static_cast<u32>(fb >> 15) & 0x1Fu;
    o.dbx = static_cast<u32>(fb >> 32) & 0x7FFu, o.dby = static_cast<u32>(fb >> 43) & 0x7FFu;
    o.w = ((static_cast<u32>(r.display1 >> 32) & 0xFFFu) + 1) / magh1, o.h = picture_lines(r.display1 & ~(0x7FFull << 12), r.smode2);
    o.halved = (r.smode2 & 3u) == 3u;
    o.alpha = static_cast<u32>(r.pmode >> 8) & 0xFFu;
    o.ok = o.alpha && o.w && o.h && o.w <= 2048 && o.h <= 2048;
    return o;
}
Shown shown() {
    Shown s;
    const PrivRegs &r = g_regs;
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    if (g_opt.stats && g_have_regs) [[unlikely]] g_circuits[{r.pmode & 0xFFFFu, r.dispfb1, r.dispfb2, r.display1, r.display2}]++;
    if (circuit < 0 || !g_have_regs) return s;
    const u64 fb = circuit ? r.dispfb2 : r.dispfb1, disp = circuit ? r.display2 : r.display1;
    s.fbp = (static_cast<u32>(fb) & 0x1FFu) * 32, s.fbw = static_cast<u32>(fb >> 9) & 0x3Fu, s.psm = static_cast<u32>(fb >> 15) & 0x1Fu;
    s.dbx = static_cast<u32>(fb >> 32) & 0x7FFu, s.dby = static_cast<u32>(fb >> 43) & 0x7FFu;
    const u32 magh = (static_cast<u32>(disp >> 23) & 0xFu) + 1;
    s.w = ((static_cast<u32>(disp >> 32) & 0xFFFu) + 1) / magh;
    s.h = picture_lines(disp, r.smode2);
    s.halved = (r.smode2 & 3u) == 3u;
    s.ok = s.w && s.h && s.w <= 2048 && s.h <= 2048;
    return s;
}

// One read circuit's rectangle: from the card at its scale, or from graphics memory as gs.cpp's display() reads it.
bool circuit_picture(const Shown &s, std::vector<u32> &rgba, u32 &width, u32 &height) {
    const u32 rows = s.halved ? (s.h + 1) / 2 : s.h;
    if (g_s > 1 && g_opt.direct && scale_for(s.fbp, s.fbw) > 1) {
        // at a larger scale: the buffer's own pixels, straight from the card
        Target *t = find_target(false, s.fbp, s.fbw, color_layout(s.psm));
        if (t && s.dbx + s.w <= t->w && s.dby + rows <= t->h) {
            const s32 rh = static_cast<s32>(t->row_height());
            load_rows(*t, row_mask(static_cast<s32>(s.dby) / rh, static_cast<s32>(s.dby + rows - 1) / rh) & row_mask(0, static_cast<s32>(t->rows()) - 1));
            const u32 w = s.w * t->s, h = rows * t->s;
            if (!g_stage_big || g_stage_big_w < w || g_stage_big_h < h) {
                release(g_stage_big);
                g_stage_big_w = std::max(g_stage_big_w, w), g_stage_big_h = std::max(g_stage_big_h, h);
                g_stage_big = make_texture(g_stage_big_w, g_stage_big_h, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
            }
            D3D11_MAPPED_SUBRESOURCE m{};
            if (g_stage_big) {
                const D3D11_BOX box{s.dbx * t->s, s.dby * t->s, 0, s.dbx * t->s + w, s.dby * t->s + h, 1};
                for_copy()->CopySubresourceRegion(g_stage_big, 0, 0, 0, 0, t->tex, 0, &box);
                if (SUCCEEDED(g_ctx->Map(g_stage_big, 0, D3D11_MAP_READ, 0, &m))) {
                    width = w, height = s.h * t->s;
                    rgba.resize(static_cast<std::size_t>(width) * height);
                    for (u32 y = 0; y < height; ++y) {
                        const u32 *src = reinterpret_cast<const u32 *>(static_cast<const u8 *>(m.pData) + static_cast<std::size_t>(s.halved ? y / 2 : y) * m.RowPitch);
                        u32 *dst = rgba.data() + static_cast<std::size_t>(y) * width;
                        for (u32 x = 0; x < width; ++x) dst[x] = src[x] | 0xFF000000u;
                    }
                    g_ctx->Unmap(g_stage_big, 0);
                    return true;
                }
            }
        }
    }
    width = s.w, height = s.h;
    u32 a, b;
    rect_bytes(storage_psm(s.psm), s.fbp, s.fbw, s.dbx, s.dby, s.w, rows, a, b);
    sync_bytes(a, b);
    rgba.resize(static_cast<std::size_t>(width) * height);
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < width; ++x) {
            u32 c = read_pixel(s.psm, s.fbp, s.fbw, s.dbx + x, s.dby + (s.halved ? y / 2 : y));
            if (s.psm == PSMCT16 || s.psm == PSMCT16S) c = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9);
            rgba[static_cast<std::size_t>(y) * width + x] = c | 0xFF000000u;
        }
    return true;
}

bool picture(std::vector<u32> &rgba, u32 &width, u32 &height) {
    flush_batch();
    const Shown s = shown();
    if (!s.ok || !circuit_picture(s, rgba, width, height)) return false;
    const Shown o = shown_over();
    static std::vector<u32> over;
    u32 ow = 0, oh = 0;
    if (!o.ok || !circuit_picture(o, over, ow, oh)) return true;
    const s32 k = static_cast<s32>(height / s.h), ok = static_cast<s32>(oh / o.h);
    const s32 x0 = std::max(o.x * k, 0), x1 = std::min((o.x + static_cast<s32>(o.w)) * k, static_cast<s32>(width));
    const s32 y0 = std::max(o.y * k, 0), y1 = std::min((o.y + static_cast<s32>(o.h)) * k, static_cast<s32>(height));
    for (s32 y = y0; y < y1; ++y) {
        u32 *d = rgba.data() + static_cast<std::size_t>(y) * width;
        const u32 *from = over.data() + static_cast<std::size_t>((y - o.y * k) * ok / k) * ow;
        for (s32 x = x0; x < x1; ++x) {
            const u32 a = from[(x - o.x * k) * ok / k], b = d[x];
            u32 c = 0xFF000000u;
            for (int sh = 0; sh < 24; sh += 8) c |= ((((a >> sh) & 0xFFu) * o.alpha + ((b >> sh) & 0xFFu) * (255u - o.alpha) + 127u) / 255u) << sh;
            d[x] = c;
        }
    }
    return true;
}

// Is a read circuit's rectangle on the card? Its rows are brought there; uv: the rectangle in the buffer's own pixels.
ID3D11ShaderResourceView *circuit_on_card(const Shown &s, float (&uv)[4]) {
    Target *t = g_opt.direct ? find_target(false, s.fbp, s.fbw, color_layout(s.psm)) : nullptr;
    if (!t) return nullptr;
    const u32 src_rows = s.halved ? (s.h + 1) / 2 : s.h;
    const s32 rh = static_cast<s32>(t->row_height());
    load_rows(*t, row_mask(static_cast<s32>(s.dby) / rh, static_cast<s32>(s.dby + src_rows - 1) / rh) & row_mask(0, static_cast<s32>(t->rows()) - 1));
    const float k = static_cast<float>(t->s);
    uv[0] = static_cast<float>(s.dbx) * k, uv[1] = static_cast<float>(s.dby) * k, uv[2] = uv[0] + static_cast<float>(s.w) * k, uv[3] = uv[1] + static_cast<float>(src_rows) * k;
    return t->srv;
}

void present() {
    if (!g_swap || !g_back) return;
    Timed timed(kTimePresent);
    const Shown s = shown();
    static const bool test = !os::env("PS2_NATIVE_PRESENT_TEST").empty();  // a magenta window where the picture does not reach, and what is shown, once
    const float clear[4] = {test ? 1.0f : 0.0f, 0, test ? 1.0f : 0.0f, 1};
    flush_group();
    g_ctx->ClearRenderTargetView(g_back, clear);
    if (test && g_presented == 100)
        std::fprintf(stderr, "[native] present: ok %d fb %X bw %u psm %02X at %u,%u %ux%u halved %d window %ux%u target %p\n", s.ok, s.fbp, s.fbw, s.psm, s.dbx, s.dby, s.w, s.h, s.halved, g_win_w,
                     g_win_h, static_cast<void *>(find_target(false, s.fbp, s.fbw, color_layout(s.psm))));
    if (s.ok) {
        float uv[4] = {};
        const Shown o = shown_over();
        float ouv[4] = {};
        ID3D11ShaderResourceView *over = o.ok ? circuit_on_card(o, ouv) : nullptr;
        ID3D11ShaderResourceView *srv = !o.ok || over ? circuit_on_card(s, uv) : nullptr;
        if (!srv) {
            // (the two circuits are merged in it)
            over = nullptr;
            static std::vector<u32> pixels;
            u32 w = 0, h = 0;
            if (picture(pixels, w, h)) {
                if (!g_pic_tex || g_pic_w != w || g_pic_h != h) {
                    release(g_pic_srv), release(g_pic_tex);
                    g_pic_tex = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
                    if (g_pic_tex) g_dev->CreateShaderResourceView(g_pic_tex, nullptr, &g_pic_srv);
                    g_pic_w = w, g_pic_h = h;
                }
                if (g_pic_tex) for_copy()->UpdateSubresource(g_pic_tex, 0, nullptr, pixels.data(), w * 4, 0);
                srv = g_pic_srv;
                uv[0] = uv[1] = 0, uv[2] = static_cast<float>(w), uv[3] = static_cast<float>(h);
            }
        }
        if (srv) {
            // the picture in the window at 4:3 (16:9 when wide), bars around it
            const float aspect = g_wide ? 16.0f / 9.0f : 4.0f / 3.0f;
            float sx = 1.0f, sy = 1.0f;
            const float win = static_cast<float>(g_win_w) / static_cast<float>(std::max(g_win_h, 1u));
            if (win > aspect) sx = aspect / win;
            else sy = win / aspect;
            const QuadConst qc{{-sx, sy, sx, -sy}, {uv[0], uv[1], uv[2], uv[3]}};
            quad_pass(g_back, nullptr, g_win_w, g_win_h, g_ps_show, srv, qc, g_blend_off, g_ds_off);
            if (over) {
                // circuit 1's rectangle over it, cut to the picture
                const float x0 = static_cast<float>(std::max(o.x, 0)), y0 = static_cast<float>(std::max(o.y, 0));
                const float x1 = static_cast<float>(std::min<s32>(o.x + static_cast<s32>(o.w), static_cast<s32>(s.w))), y1 = static_cast<float>(std::min<s32>(o.y + static_cast<s32>(o.h), static_cast<s32>(s.h)));
                const float fx = 2.0f * sx / static_cast<float>(s.w), fy = 2.0f * sy / static_cast<float>(s.h);
                const float ku = (ouv[2] - ouv[0]) / static_cast<float>(o.w), kv = (ouv[3] - ouv[1]) / static_cast<float>(o.h);
                const QuadConst oc{{-sx + x0 * fx, sy - y0 * fy, -sx + x1 * fx, sy - y1 * fy},
                                   {ouv[0] + (x0 - static_cast<float>(o.x)) * ku, ouv[1] + (y0 - static_cast<float>(o.y)) * kv, ouv[0] + (x1 - static_cast<float>(o.x)) * ku, ouv[1] + (y1 - static_cast<float>(o.y)) * kv}};
                ID3D11BlendState *const mix = blend_state(true, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_OP_ADD, 7);
                if (x0 < x1 && y0 < y1) quad_pass(g_back, nullptr, g_win_w, g_win_h, g_ps_show, over, oc, mix, g_ds_off, nullptr, nullptr, static_cast<float>(o.alpha) / 255.0f);
            }
        }
    }
    if (g_overlay_srv) {
        const float l = -1.0f + 2.0f * static_cast<float>(g_overlay_x) / static_cast<float>(g_win_w), t = 1.0f - 2.0f * static_cast<float>(g_overlay_y) / static_cast<float>(g_win_h);
        const QuadConst qc{{l, t, l + 2.0f * static_cast<float>(g_overlay_w) / static_cast<float>(g_win_w), t - 2.0f * static_cast<float>(g_overlay_h) / static_cast<float>(g_win_h)},
                           {0, 0, static_cast<float>(g_overlay_w), static_cast<float>(g_overlay_h)}};
        quad_pass(g_back, nullptr, g_win_w, g_win_h, g_ps_overlay, g_overlay_srv, qc, g_blend_over, g_ds_off);
    }
    // a test: PS2_NATIVE_PRESENT_DUMP=<file.ppm>: the 100th picture as it goes to the window
    static const std::string keep = os::env("PS2_NATIVE_PRESENT_DUMP");
    if (!keep.empty() && g_presented == 100) {
        ID3D11Texture2D *from = nullptr, *to = make_texture(g_win_w, g_win_h, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (to && SUCCEEDED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&from)))) {
            g_ctx->CopyResource(to, from);
            if (SUCCEEDED(g_ctx->Map(to, 0, D3D11_MAP_READ, 0, &m))) {
                std::ofstream out(os::path(keep), std::ios::binary);
                out << "P6\n" << g_win_w << ' ' << g_win_h << "\n255\n";
                for (u32 y = 0; y < g_win_h; ++y)
                    for (u32 x = 0; x < g_win_w; ++x) out.write(static_cast<const char *>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch + x * 4, 3);
                g_ctx->Unmap(to, 0);
            }
        }
        release(from), release(to);
    }
    const HRESULT hr = g_swap->Present(0, 0);
    if (FAILED(hr) || (test && g_presented == 100)) {
        static int said = 0;
        RECT rc{};
        GetClientRect(g_hwnd, &rc);
        if (said++ < 4) std::fprintf(stderr, "[native] Present gave %08lX (device %08lX), window client %ldx%ld, visible %d\n", static_cast<unsigned long>(hr), static_cast<unsigned long>(g_dev->GetDeviceRemovedReason()), rc.right, rc.bottom, IsWindowVisible(g_hwnd));
    }
    ++g_presented;
}

// PS2_NATIVE_STATS: how long the card works on a frame, by its own clock (from the first call after a vertical blank to the next blank).
double g_card_ms = 0.0;
u64 g_card_frames = 0;
struct ClockSet {
    ID3D11Query *whole = nullptr, *from = nullptr, *to = nullptr;
    bool used = false;
} g_clock[8];
void card_clock() {
    ClockSet (&sets)[8] = g_clock;
    static u32 at = 0;
    ClockSet &now = sets[at % 8];
    if (now.used) g_ctx->End(now.to), g_ctx->End(now.whole);
    ClockSet &next = sets[++at % 8];
    if (next.used) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        u64 a = 0, b = 0;
        if (g_ctx->GetData(next.whole, &d, sizeof d, 0) == S_OK && !d.Disjoint && g_ctx->GetData(next.from, &a, 8, 0) == S_OK && g_ctx->GetData(next.to, &b, 8, 0) == S_OK)
            g_card_ms += static_cast<double>(b - a) * 1000.0 / static_cast<double>(d.Frequency), g_card_frames++;
    } else {
        const D3D11_QUERY_DESC w{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, t{D3D11_QUERY_TIMESTAMP, 0};
        g_dev->CreateQuery(&w, &next.whole), g_dev->CreateQuery(&t, &next.from), g_dev->CreateQuery(&t, &next.to);
        if (!next.whole || !next.from || !next.to) return;
        next.used = true;
    }
    g_ctx->Begin(next.whole), g_ctx->End(next.from);
}

void print_stats(const char *when) {
    if (g_kind_mode && g_ord) {
        std::size_t made = 0, waiting = 0;
        for (auto &k : g_kinds) made += k.second.ps.load() != nullptr, waiting += !k.second.ps.load();
        std::fprintf(stderr, "[native] shaders for one kind of batch: %zu made, %zu kinds without; %.1f%% of the pixels drawn with them\n", made, waiting, 100.0 * g_area_own / std::max(1.0, g_area_own + g_area_general));
    }
    const Counters &n = g_n;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    std::fprintf(stderr,
                 "[native] %s frame %llu: batches %llu draws %llu prims %llu | read back %llu (%llu px) loaded %llu (%llu px) dead rows %llu clears %llu | textures made %llu (%llu px) hits %llu "
                 "direct %llu self %llu | uploads %llu (%llu px) downloads %llu | shader-blend batches %llu (%llu not one by one) two-pass %llu factor over 1 %llu unsupported %llu shuffles %llu rows moved on the card %llu depth pages as colour %llu pages gone %llu rows made whole %llu | lines %llu points %llu | "
                 "targets %zu textures %zu\n",
                 when, u(g_frame), u(n.batches), u(n.draws), u(n.prims), u(n.readbacks), u(n.readback_pixels), u(n.loads), u(n.load_pixels), u(n.dead_rows), u(n.clears), u(n.decodes),
                 u(n.decode_pixels), u(n.tex_hits), u(n.direct), u(n.feedback), u(n.uploads), u(n.upload_pixels), u(n.downloads), u(n.sw_batches), u(n.sw_inexact), u(n.two_pass), u(n.over_batches), u(n.unsupported), u(n.shuffles), u(n.moved_rows), u(n.converted_pages), u(n.gone_pages), u(n.partial_rows),
                 u(g_lines), u(g_points), g_targets.size(), g_textures.size());
    if (g_pack_uploads)
        std::fprintf(stderr, "[textures] %llu pictures brought to the card, %.1f ms in all, the longest %.2f ms; %u MB there now, room for %u MB\n", static_cast<unsigned long long>(g_pack_uploads), g_pack_ms, g_pack_worst_ms,
                     g_pack_texels >> 18, (g_heap_texels - kHeapOwn) >> 18);
    std::fprintf(stderr, "[native]   ms a frame: all %.2f", g_busy_ms / static_cast<double>(std::max<u64>(g_frame, 1)));
    for (int i = 0; i < kTimes; ++i) std::fprintf(stderr, ", %s %.2f", kTimeNames[i], g_time[i] / static_cast<double>(std::max<u64>(g_frame, 1)));
    const double fr = static_cast<double>(std::max<u64>(g_frame, 1));
    std::fprintf(stderr, " (batches hold the read backs, loads and textures they start) | GIF data %.2f, downloads %.2f, vertical blank %.2f, picture %.2f, card after the frame %.2f | a frame: %.0f primitives in %.0f batches\n", g_busy_part[0] / fr, g_busy_part[1] / fr, g_busy_part[2] / fr, g_busy_part[3] / fr, g_xsync_ms / fr, static_cast<double>(g_seen_prims) / fr, static_cast<double>(g_seen_batches) / fr);
    std::fprintf(stderr, "[native]   the card, by its own clock: %.2f ms a frame (%llu frames)\n", g_card_ms / static_cast<double>(std::max<u64>(g_card_frames, 1)), u(g_card_frames));
    if (std::strcmp(when, "at")) {
        {
            int said = 0;
            for (const auto &[k, n] : g_circuits)
                if (said++ < 8)
                    std::fprintf(stderr, "[native]   read circuits: PMODE %04llX DISPFB1 %llX DISPFB2 %llX DISPLAY1 %llX DISPLAY2 %llX: %llu times%s\n", static_cast<unsigned long long>(k[0]), static_cast<unsigned long long>(k[1]),
                                 static_cast<unsigned long long>(k[2]), static_cast<unsigned long long>(k[3]), static_cast<unsigned long long>(k[4]), static_cast<unsigned long long>(n),
                                 (k[0] & 3u) == 3u && (k[1] != k[2] || k[3] != k[4]) ? " (both on and not the same: see PS2_NATIVE_MERGE)" : "");
        }
        {
            int said = 0;
            for (const auto &[k, n] : g_read_what)
                if (said++ < 8)
                    std::fprintf(stderr, "[native]   download: buffer %llX bw %llu psm %02llX, %llu x %llu: %llu times\n", static_cast<unsigned long long>(k[0] & 0x3FFFu), static_cast<unsigned long long>((k[0] >> 16) & 0x3Fu),
                                 static_cast<unsigned long long>((k[0] >> 24) & 0x3Fu), static_cast<unsigned long long>(k[1] & 0xFFFu), static_cast<unsigned long long>((k[1] >> 32) & 0xFFFu), static_cast<unsigned long long>(n));
        }
        if (g_opt.overlap)
            for (int k = 0; k < 2; ++k) {
                const Overlap &o = g_overlap[k];
                std::fprintf(stderr, "[native]   %s: %llu batches, %llu with primitives over each other (%llu pairs, at most %llu pixels in the boxes they share), %llu not looked at (%llu primitives)\n",
                     k ? "factor over 1 in three steps" : "destination alpha in two passes", static_cast<unsigned long long>(o.batches), static_cast<unsigned long long>(o.with),
                     static_cast<unsigned long long>(o.pairs), static_cast<unsigned long long>(o.px), static_cast<unsigned long long>(o.skipped), static_cast<unsigned long long>(o.skipped_prims));
            }
        for (const auto &e : g_sw_where)
            std::fprintf(stderr, "[native]   from a copy, %s: buffer %X bw %u: %llu batches, %llu pixels of bounding boxes\n", e.first >> 31 ? "one by one" : "whole batch", (e.first >> 8) & 0x3FFFu, e.first & 0xFFu,
                         u(e.second.first), u(e.second.second));
        std::vector<std::pair<u32, std::pair<u64, u64>>> use(g_blend_use.begin(), g_blend_use.end());
        std::sort(use.begin(), use.end(), [](const auto &x, const auto &y) { return x.second.second > y.second.second; });
        for (const auto &e : use) {
            const u32 k = e.first;
            if (k & 0x100u) std::fprintf(stderr, "[native]   no blend      ");
            else std::fprintf(stderr, "[native]   blend %u%u%u%u fix %02X", k & 3u, (k >> 2) & 3u, (k >> 4) & 3u, (k >> 6) & 3u, k >> 24);
            std::fprintf(stderr, " frame %s%s%s how %u: %llu batches, %llu primitives\n", ((k >> 16) & 3u) == 2 ? "16" : ((k >> 16) & 3u) == 1 ? "24" : "32", (k >> 20) & 1u ? " rgb-mask" : "",
                         (k >> 21) & 1u ? " a-mask" : "", (k >> 12) & 15u, u(e.second.first), u(e.second.second));
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------- the renderer's calls
struct Busy {
    LARGE_INTEGER t0;
    int part;
    explicit Busy(int p = 0) : part(p) { QueryPerformanceCounter(&t0); }
    ~Busy() {
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(g_freq.QuadPart);
        g_busy_ms += ms, g_busy_part[part] += ms;
    }
};

// Everything that belongs to the device, and the device. What only the card has is gone after it (b_save brings it to memory first).
void close_device() {
    close_kinds();
    if (g_ctx && g_vb_map) g_ctx->Unmap(g_vb, 0);
    if (g_ctx && g_batch_map) g_ctx->Unmap(g_batch_buf, 0);
    g_vb_map = nullptr, g_batch_map = nullptr, g_vb_at = 0, g_batch_at = 0;
    g_group = Group{}, g_group_colour = g_group_depth = nullptr;
    reset_batch();
    drop_targets();
    drop_textures();
    g_dl = Download{};
    if (g_ctx) g_ctx->ClearState();
    const auto all = [](auto &...one) { (release(one), ...); };
    all(g_back, g_swap, g_vs, g_vs_quad, g_vs_whole, g_ps_down, g_ps_up, g_ps_point_down, g_ps_number_as_colour, g_ps_pages, g_ps_measure, g_ps, g_ps_shuffle, g_ps_depth_as_colour, g_ps_depth_out, g_ps_depth_in, g_ps_show, g_ps_overlay);
    for (ID3D11PixelShader *&ps : g_ps_ways) release(ps);
    all(g_vb_srv, g_vb, g_cb_vs, g_cb_ps, g_cb_quad, g_rs, g_rs_plain, g_linear, g_blend_off, g_blend_none, g_blend_over, g_ds_off, g_ds_always, g_batch_srv, g_batch_buf, g_heap_srv, g_heap, g_entries, g_heads);
    all(g_stage_rgba, g_stage_u32, g_zscratch_rtv, g_zscratch_srv, g_zscratch, g_one_rtv, g_one_srv, g_one, g_stage_big, g_dstcopy_srv, g_selfcopy_srv, g_dstcopy, g_selfcopy, g_lut_srv, g_lut_tex, g_pic_srv, g_pic_tex, g_overlay_srv, g_overlay_tex);
    g_heads_w = g_heads_h = g_stage_big_w = g_stage_big_h = 0;
    for (auto &b : g_blends) release(b.second);
    g_blends.clear();
    for (auto &row : g_ds_states)
        for (ID3D11DepthStencilState *&d : row) release(d);
    for (ClockSet &c : g_clock) all(c.whole, c.from, c.to), c.used = false;
    if (g_ctx) g_ctx->Flush();  // the window's old swap chain goes now: it takes only one
    all(g_ctx, g_dev);
}

// The table for a depth page as colour: for each pixel of a 32-bit colour page, the pixel of a 32-bit depth page that lies at the same bytes
void make_page_table() {
    std::vector<u8> where(8192 / 4 * 2), lut(64 * 32 * 2);
    for (u32 y = 0; y < 32; ++y)
        for (u32 x = 0; x < 64; ++x) where[g_off[kZ32][y * 64 + x] / 4 * 2] = static_cast<u8>(x), where[g_off[kZ32][y * 64 + x] / 4 * 2 + 1] = static_cast<u8>(y);
    for (u32 y = 0; y < 32; ++y)
        for (u32 x = 0; x < 64; ++x) lut[(y * 64 + x) * 2] = where[g_off[kC32][y * 64 + x] / 4 * 2], lut[(y * 64 + x) * 2 + 1] = where[g_off[kC32][y * 64 + x] / 4 * 2 + 1];
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 64, d.Height = 32, d.MipLevels = 1, d.ArraySize = 1, d.Format = DXGI_FORMAT_R8G8_UINT, d.SampleDesc.Count = 1, d.Usage = D3D11_USAGE_IMMUTABLE, d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{lut.data(), 128, 0};
    if (SUCCEEDED(g_dev->CreateTexture2D(&d, &init, &g_lut_tex))) g_dev->CreateShaderResourceView(g_lut_tex, nullptr, &g_lut_srv);
}

// The device is lost (its driver was changed or crashed, the card was taken away): a new one, on which the buffers are made again from
// graphics memory. What only the card had is lost; the game draws nearly all of it anew in its next frame. When no card answers, the
// runner's own renderer takes over, and until it does Windows' software device stands in, so that nothing here is without one.
void (*g_tell_lost)(const char *why, void (*stays)(const char *why)) = nullptr;
bool g_only_warp = false;
void recover(HRESULT why, bool no_card = false) {
    std::fprintf(stderr, "[native] the graphics device is lost (%08lX)\n", static_cast<unsigned long>(why));
    bool made = false;
    for (int tries = 0; tries < 20 && !made && !no_card; ++tries) {
        close_device();
        if (tries) Sleep(250);  // a driver that starts again takes a moment
        made = open_device();
    }
    if (!made) {
        close_device();
        g_only_warp = true;
        made = open_device();
        g_only_warp = false;
        if (g_tell_lost) g_tell_lost("no graphics device answers", [](const char *text) { std::fprintf(stderr, "[native] %s\n", text); });
    }
    if (!made) {
        std::fprintf(stderr, "[native] and there is no other\n");
        close_device();
        std::abort();
    }
    make_page_table();
    reset_batch();
    std::fprintf(stderr, "[native] a new device draws on\n");
}

bool b_open(const BackendOptions &options) {
    read_options();
    g_s = std::clamp<u32>(static_cast<u32>(options.scale + 0.5f), 1u, kMaxScale);
    QueryPerformanceFrequency(&g_freq);
    build_tables();
    g_cache = options.cache_folder, g_tell_lost = options.lost;
    if (!open_device()) return false;
    make_page_table();
    reset_batch();
    std::fprintf(stderr, "[native] Splashdown's Direct3D 11 renderer, %ux%s\n", g_s, g_swap ? ", in the window" : "");
    return true;
}

void b_transfer(int path, const u8 *data, u32 qwc) {
    Busy busy;
    gif_transfer(path, data, qwc);
}
void b_end_packet(int path) { g_paths[path & 3] = Path{}; }
void b_gif_reset() {
    for (Path &p : g_paths) p = Path{};
}

void b_reset(bool power_on) {
    flush_batch();
    if (power_on) {
        for (auto &t : g_targets) t->have = t->dirty = 0, t->stamp = ++g_stamp, std::memset(t->gone, 0, sizeof t->gone);
        std::memset(g_mem, 0, kMemorySize);
        touch_bytes(0, kMemorySize);
        R = Regs{};
        std::memset(g_clut, 0, sizeof g_clut);
        g_clut_cbp[0] = g_clut_cbp[1] = ~0u;
        g_clut_hash = 0;
        g_clut_key = ClutKey{};
        g_xfer = Transfer{};
    } else {
        // through CSR: the drawing environment too (gs.cpp, soft_reset)
        std::memset(static_cast<void *>(&R), 0, sizeof R);
    }
    g_qn = 0;
}

void b_vsync(const PrivRegs &regs) {
    Busy busy(2);
    if (const HRESULT why = g_dev->GetDeviceRemovedReason(); FAILED(why)) recover(why);
    // a test: PS2_NATIVE_LOSE=n acts as if the device were lost at frame n; "n,all": and no card answered
    static const std::string lose = os::env("PS2_NATIVE_LOSE");
    if (!lose.empty() && g_frame == static_cast<u64>(std::atoll(lose.c_str()))) recover(S_OK, lose.find("all") != std::string::npos);
    flush_batch();
    flush_group();
    g_regs = regs, g_have_regs = true;
    present();
    if (g_opt.stats && g_dev) card_clock();
    g_ctx->Flush();  // the card starts on the frame now, not at the next read back
    static const bool xsync = !os::env("PS2_NATIVE_XSYNC").empty();  // measurement: how long the card still needs for the frame
    if (xsync) {
        static ID3D11Query *q = nullptr;  // (a measurement: it does not survive a new device)
        if (!q) {
            const D3D11_QUERY_DESC d{D3D11_QUERY_EVENT, 0};
            g_dev->CreateQuery(&d, &q);
        }
        if (q) {
            LARGE_INTEGER a, b2;
            QueryPerformanceCounter(&a);
            g_ctx->End(q);
            BOOL done = FALSE;
            while (g_ctx->GetData(q, &done, sizeof done, 0) != S_OK || !done) {}
            QueryPerformanceCounter(&b2);
            g_xsync_ms += static_cast<double>(b2.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(g_freq.QuadPart);
        }
    }
    ++g_frame;
    g_pack_sent = 0;
    age_textures();
    // a buffer nothing drew into for a while gives its memory back
    if (g_frame % 64 == 0)
        for (std::size_t i = 0; i < g_targets.size();) {
            Target &t = *g_targets[i];
            if (g_frame - t.used > 300) {
                flush_rows(t, t.dirty);
                free_target(t);
                g_targets.erase(g_targets.begin() + static_cast<std::ptrdiff_t>(i));
                g_bound.valid = false;
            } else ++i;
        }
    if (g_opt.stats && g_frame % 600 == 0) print_stats("at");
}

void b_read_image(u8 *data, u32 qwords) {
    Busy busy(1);
    read_image(data, qwords);
}

bool b_trip_save(u32, u64, u64, u64, u32) { return false; }
bool b_trip_restore(u32, int, u32) { return false; }
bool b_trip_read(u32, u8 *, u32) { return false; }
void b_transfer_registers(u64 &buf, u64 &pos, u64 &reg) { buf = R.bitbltbuf, pos = R.trxpos, reg = R.trxreg; }

bool b_picture(std::vector<u32> &rgba, u32 &width, u32 &height) {
    Busy busy(3);
    return picture(rgba, width, height);
}

bool b_set_window(int kind, void *, u64, void *surface, u32 width, u32 height) {
    if (kind != 3 || !surface) return false;
    g_hwnd = static_cast<HWND>(surface);
    g_win_w = std::max(width, 1u), g_win_h = std::max(height, 1u);
    return true;
}

void b_resize_window(u32 width, u32 height) {
    if (!g_swap || !width || !height || (width == g_win_w && height == g_win_h)) return;
    g_bound.valid = false;
    ID3D11RenderTargetView *none = nullptr;
    g_ctx->OMSetRenderTargets(1, &none, nullptr);
    release(g_back);
    const HRESULT hr = g_swap->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) std::fprintf(stderr, "[native] the window's buffers did not take %ux%u: %08lX\n", width, height, static_cast<unsigned long>(hr));  // (a lost device: b_vsync)
    g_win_w = width, g_win_h = height;
    make_back();
}

void b_present_again() { present(); }

void b_overlay(const u32 *rgba, u32 width, u32 height, u32 x, u32 y) {
    if (!g_dev) return;
    if (!rgba || !width || !height) {
        release(g_overlay_srv), release(g_overlay_tex);
        return;
    }
    if (!g_overlay_tex || g_overlay_w != width || g_overlay_h != height) {
        release(g_overlay_srv), release(g_overlay_tex);
        g_overlay_tex = make_texture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (g_overlay_tex) g_dev->CreateShaderResourceView(g_overlay_tex, nullptr, &g_overlay_srv);
        g_overlay_w = width, g_overlay_h = height;
    }
    if (g_overlay_tex) for_copy()->UpdateSubresource(g_overlay_tex, 0, nullptr, rgba, width * 4, 0);
    g_overlay_x = x, g_overlay_y = y;
}

// PS2_SCALE=auto: the largest internal resolution at which the card should hold 60 pictures a second, from how long it takes over a known piece
// of work. A few milliseconds, the fastest of some tries (a card that slept needs a moment to get up to speed).
u32 fitting_scale() {
    constexpr u32 side = 1024;
    ID3D11Query *q[3] = {};
    const D3D11_QUERY_DESC stamp{D3D11_QUERY_TIMESTAMP, 0}, steady{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    g_dev->CreateQuery(&stamp, &q[0]), g_dev->CreateQuery(&stamp, &q[1]), g_dev->CreateQuery(&steady, &q[2]);
    double best = 1e9;
    const auto start = std::chrono::steady_clock::now();
    const auto spent = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); };
    for (int k = 0; k < 12 && q[0] && q[1] && q[2] && spent() < 40.0; ++k) {
        const QuadConst qc{{-1.0f, 1.0f, 1.0f, -1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}};
        g_ctx->Begin(q[2]), g_ctx->End(q[0]);
        for (int n = 0; n < 4; ++n) quad_pass(g_one_rtv, nullptr, side, side, g_ps_measure, g_one_srv, qc, g_blend_off, g_ds_off);
        g_ctx->End(q[1]), g_ctx->End(q[2]);
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT rate{};
        u64 t0 = 0, t1 = 0;
        const auto get = [&](ID3D11Query *one, void *to, UINT bytes) {
            HRESULT hr;
            while ((hr = g_ctx->GetData(one, to, bytes, 0)) == S_FALSE && spent() < 500.0) Sleep(0);
            return hr == S_OK;
        };
        if (!get(q[2], &rate, sizeof rate) || !get(q[0], &t0, sizeof t0) || !get(q[1], &t1, sizeof t1)) break;
        if (!rate.Disjoint && rate.Frequency && t1 > t0) best = std::min(best, static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(rate.Frequency));
    }
    for (ID3D11Query *one : q)
        if (one) one->Release();
    // What a picture of a heavy race then costs, fitted to two cards at 1x to 4x (a small integrated one: 5.42 ms here, 14 34 63 99 ms a picture;
    // a large one: 0.06 and 1.4 2.4 5.9 8.7): the sums of the pixels, and what grows with the size of the buffers. Two thirds of a
    // refresh may go to it, for the card also waits for the game now and then.
    constexpr double sums[kMaxScale] = {1.0, 2.3, 4.4, 6.9, 10.2, 14.0};  // (5x and 6x carried on from these)
    // no more than the display can show (448 lines each), but up to 4x on any: that much still smooths the edges
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    const HMONITOR screen = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    const u32 lines = GetMonitorInfoW(screen, &mi) ? static_cast<u32>(mi.rcMonitor.bottom - mi.rcMonitor.top) : 1080u, most = std::clamp((lines + 447) / 448, 4u, kMaxScale);
    u32 fits = 1;
    for (u32 s = 2; s <= most; ++s)
        if (best * 2.64 * sums[s - 1] + 0.9 + 0.5 * s * s <= 11.0) fits = s;
    std::fprintf(stderr, "[native] the card takes %.2f ms over the measure: internal resolution %ux (%.0f ms spent)\n", best, fits, spent());
    return fits;
}

// The internal resolution: what the card holds goes back to graphics memory (one to one) and is taken up again at the new size.
u32 b_set_scale(u32 scale) {
    if (!scale && g_dev) scale = fitting_scale();
    scale = std::clamp<u32>(scale, 1u, kMaxScale);
    if (scale == g_s || !g_dev) return g_s;
    flush_batch();
    sync_all();
    drop_targets();
    g_s = scale;
    make_copies(1024);
    g_bound.valid = false;
    g_dl = Download{};
    std::fprintf(stderr, "[native] internal resolution %ux\n", g_s);
    return g_s;
}
void b_set_widescreen(bool wide) { g_wide = wide; }
void b_wait_idle() {
    flush_batch();
    if (g_ctx) flush_group(), g_ctx->Flush();
}

void b_load(const State &state, const u8 *mem, const Extras &extras) {
    reset_batch();
    for (auto &t : g_targets) t->have = t->dirty = 0, t->stamp = ++g_stamp, std::memset(t->gone, 0, sizeof t->gone);
    if (mem != g_mem) std::memcpy(g_mem, mem, kMemorySize);
    touch_bytes(0, kMemorySize);
    R.prim = state.prim, R.prmode = state.prmode, R.prmodecont = state.prmodecont, R.rgbaq = state.rgbaq, R.st = state.st, R.uv = state.uv, R.fog = state.fog;
    R.texclut = state.texclut, R.scanmsk = state.scanmsk, R.texa = state.texa, R.fogcol = state.fogcol, R.dimx = state.dimx, R.dthe = state.dthe, R.colclamp = state.colclamp;
    R.pabe = state.pabe, R.bitbltbuf = state.bitbltbuf, R.trxpos = state.trxpos, R.trxreg = state.trxreg, R.trxdir = state.trxdir;
    R.ctx[0] = state.ctx[0], R.ctx[1] = state.ctx[1];
    R.q = state.q;
    g_qn = std::clamp(state.count, 0, 3);
    for (int i = 0; i < g_qn; ++i) {
        const Vertex &v = state.queue[i];
        g_q[i] = QueuedVertex{static_cast<s32>(v.x), static_cast<s32>(v.y), v.z, static_cast<u32>(v.r) | (static_cast<u32>(v.g) << 8) | (static_cast<u32>(v.b) << 16) | (static_cast<u32>(v.a) << 24),
                              v.s, v.t, v.q, v.u, v.v, v.f};
    }
    g_clut_key = ClutKey{};
    g_clut_cbp[0] = extras.clut_cbp[0], g_clut_cbp[1] = extras.clut_cbp[1];
    if (extras.clut) {
        std::memcpy(g_clut, state.clut, sizeof g_clut);
        g_clut_hash = hash_bytes(reinterpret_cast<const u8 *>(g_clut), sizeof g_clut, 0xC1);
    } else {
        // the colours the chip had are not in the state: those the last TEX0 names, read again
        const u32 cbp[2] = {g_clut_cbp[0], g_clut_cbp[1]};
        const u64 tex0 = R.ctx[(eff_prim() >> 9) & 1u].tex0;
        load_clut((tex0 & ~(7ull << 61)) | (1ull << 61));
        g_clut_cbp[0] = cbp[0], g_clut_cbp[1] = cbp[1];
    }
    g_xfer = Transfer{};
    g_xfer.active = extras.transfer;
    g_xfer.x = extras.x, g_xfer.y = extras.y, g_xfer.part_bytes = extras.part_bytes;
    std::memcpy(g_xfer.part, extras.part, 4);
}

bool b_save(State &state, u8 *mem, Extras &extras) {
    flush_batch();
    sync_all();
    if (mem != g_mem) std::memcpy(mem, g_mem, kMemorySize);
    state.prim = R.prim, state.prmode = R.prmode, state.prmodecont = R.prmodecont, state.rgbaq = R.rgbaq, state.st = R.st, state.uv = R.uv, state.fog = R.fog;
    state.texclut = R.texclut, state.scanmsk = R.scanmsk, state.texa = R.texa, state.fogcol = R.fogcol, state.dimx = R.dimx, state.dthe = R.dthe, state.colclamp = R.colclamp;
    state.pabe = R.pabe, state.bitbltbuf = R.bitbltbuf, state.trxpos = R.trxpos, state.trxreg = R.trxreg, state.trxdir = R.trxdir;
    state.ctx[0] = R.ctx[0], state.ctx[1] = R.ctx[1];
    state.q = R.q;
    state.count = g_qn;
    for (int i = 0; i < g_qn; ++i) {
        const QueuedVertex &q = g_q[i];
        Vertex &v = state.queue[i];
        v.x = static_cast<u32>(q.x), v.y = static_cast<u32>(q.y), v.z = q.z;
        v.r = static_cast<u8>(q.rgba), v.g = static_cast<u8>(q.rgba >> 8), v.b = static_cast<u8>(q.rgba >> 16), v.a = static_cast<u8>(q.rgba >> 24);
        v.q = q.q, v.s = q.s, v.t = q.t, v.u = q.u, v.v = q.v, v.f = q.f;
    }
    std::memcpy(state.clut, g_clut, sizeof g_clut);
    extras = Extras{};
    extras.clut = true;
    extras.clut_cbp[0] = g_clut_cbp[0], extras.clut_cbp[1] = g_clut_cbp[1];
    extras.transfer = g_xfer.active;
    extras.x = g_xfer.x, extras.y = g_xfer.y, extras.part_bytes = g_xfer.part_bytes;
    std::memcpy(extras.part, g_xfer.part, 4);
    return true;
}

void b_load_paths(const PathState (&paths)[4]) {
    for (int i = 0; i < 4; ++i) {
        Path &p = g_paths[i];
        p = Path{};
        const u64 tag = paths[i].tag[0];
        const u32 left = static_cast<u32>(tag) & 0x7FFFu;
        if (!left) continue;
        p.active = true;
        p.nloop = left, p.loop = 0;
        p.eop = (tag >> 15) & 1u;
        p.flg = static_cast<u32>(tag >> 58) & 3u;
        p.nreg = static_cast<u32>(tag >> 60) & 0xFu;
        if (!p.nreg) p.nreg = 16;
        p.regs = paths[i].tag[1];
        p.reg = paths[i].reg;
    }
}

BackendStats b_stats() {
    BackendStats s;
    static double last = 0.0;
    s.chip_ms = g_busy_ms - last;
    last = g_busy_ms;
    s.draws = g_n.draws, s.reads = g_n.downloads;
    return s;
}
double b_busy_ms() { return g_busy_ms; }

void b_close() {
    if (!g_dev) return;
    if (g_opt.stats) print_stats("end,");
    if (g_pack_uploads)
        std::fprintf(stderr, "[textures] %llu pictures brought to the card, %.1f ms in all, the longest %.2f ms; %u MB there at the end, room for %u MB\n", static_cast<unsigned long long>(g_pack_uploads), g_pack_ms, g_pack_worst_ms,
                     g_pack_texels >> 18, (g_heap_texels - kHeapOwn) >> 18);
    close_device();
    pack::close();
}

const Backend kBackend = {
    "native",       b_open,       b_transfer,      b_end_packet,     b_gif_reset, b_reset,     b_vsync,          b_read_image, b_trip_save, b_trip_restore, b_trip_read, b_transfer_registers,
    b_picture,      b_set_window, b_resize_window, b_present_again,  b_overlay,   kMaxScale,   b_set_scale,      b_set_widescreen, b_wait_idle, b_load,     b_save,      b_load_paths,
    b_stats,        b_busy_ms,    b_close,
};

}

const Backend &backend() { return kBackend; }
Counters counters() { return counters_now(); }

}

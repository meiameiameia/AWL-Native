// Tests of the GX core with hand-assembled command streams. Every expectation is derived from the public formats, not from the
// implementation: command and register layouts (YAGCD chapter 5, libogc gx.c), the projection and viewport formulas
// (YAGCD XF registers), the tile layouts of the texture formats (YAGCD chapter 15), and arithmetic done by hand in the
// comments. The face-culling sign is the one expectation that comes from observation: the game's logo quads (clockwise on
// screen) survive the cull-back state.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gx/gx_core.h"
#include "gx/gx_record.h"

using namespace awl::gx;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
bool near(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }

// ---- Fixtures --------------------------------------------------------------------------------------------------
struct Mem : GuestMemory {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(1 << 20, 0);
    const uint8_t* read(uint32_t a, uint32_t n) const override { return (uint64_t(a) + n <= bytes.size()) ? bytes.data() + a : nullptr; }
    void put32(uint32_t a, uint32_t v) { for (int i = 0; i < 4; ++i) bytes[a + i] = uint8_t(v >> (24 - 8 * i)); }
    void putf(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); put32(a, v); }
    void put16(uint32_t a, uint16_t v) { bytes[a] = uint8_t(v >> 8); bytes[a + 1] = uint8_t(v); }
};

struct Rec : Backend {
    struct Draw { std::vector<Vertex> v; std::vector<uint16_t> idx; PipelineState state; Primitive prim; uint32_t stateId; };
    std::vector<Draw> draws;
    std::vector<EfbCopyCommand> copies;
    std::vector<std::string> order;
    std::vector<uint32_t> frames;
    void draw(const DrawCommand& d) override {
        draws.push_back({std::vector<Vertex>(d.vertices, d.vertices + d.vertexCount), std::vector<uint16_t>(d.indices, d.indices + d.indexCount), *d.state, d.primitive, d.stateId});
        order.push_back("draw");
    }
    void efbCopy(const EfbCopyCommand& c) override { copies.push_back(c); order.push_back("copy"); }
    void frameBoundary(uint32_t r) override { frames.push_back(r); }
};

struct Host : CoreHost {
    int finishes = 0, tokens = 0, ints = 0, copiesSeen = 0;
    uint16_t lastToken = 0;
    std::vector<std::string> logs;
    void drawDone() override { ++finishes; }
    void token(uint16_t v, bool i) override { ++tokens; ints += i; lastToken = v; }
    void efbCopyIssued(CopyTarget) override { ++copiesSeen; }
    void log(const char* m) override { logs.push_back(m); }
};

struct Stream {
    std::vector<uint8_t> b;
    Stream& u8(uint32_t v) { b.push_back(uint8_t(v)); return *this; }
    Stream& u16(uint32_t v) { u8(v >> 8); return u8(v); }
    Stream& u32(uint32_t v) { u16(v >> 16); return u16(v & 0xFFFF); }
    Stream& f32(float f) { uint32_t v; std::memcpy(&v, &f, 4); return u32(v); }
    Stream& cp(uint32_t reg, uint32_t val) { u8(0x08); u8(reg); return u32(val); }
    Stream& bp(uint32_t reg, uint32_t val) { u8(0x61); return u32(reg << 24 | (val & 0xFFFFFF)); }
    Stream& xf(uint32_t addr, const std::vector<uint32_t>& w) { u8(0x10); u32((uint32_t(w.size()) - 1) << 16 | addr); for (uint32_t x : w) u32(x); return *this; }
    Stream& xff(uint32_t addr, const std::vector<float>& f) {
        std::vector<uint32_t> w;
        for (float x : f) { uint32_t v; std::memcpy(&v, &x, 4); w.push_back(v); }
        return xf(addr, w);
    }
    Stream& drawHdr(uint32_t op, uint32_t count) { u8(op); return u16(count); }
};

struct Rig {
    Mem mem;
    Rec rec;
    Host host;
    Core core{mem, rec, host};
    void feed(const Stream& s) { core.feed(s.b.data(), s.b.size()); }
    bool feedFails(const Stream& s, std::string* msg = nullptr, uint64_t* off = nullptr) {
        try { feed(s); } catch (const GxError& e) { if (msg) *msg = e.what(); if (off) *off = e.streamOffset; return true; }
        return false;
    }
};

// The state the SDK establishes for a 640x480 2D pass: orthographic projection x' = 2x/640 - 1, y' = 1 - 2y/480, z' = z/1000 - 1,
// viewport 640x480 at the origin, identity position matrix 0, one color channel taking the vertex color, no texgens,
// no culling, one TEV stage passing the rasterized color.
Stream base2d() {
    Stream s;
    s.xff(0x1020, {2.0f / 640, -1.0f, -2.0f / 480, 1.0f, 0.001f, -1.0f});
    s.xf(0x1026, {1});
    s.xff(0x101A, {320.0f, -240.0f, 16777215.0f, 320.0f + 342.0f, 240.0f + 342.0f, 16777215.0f});
    s.xff(0x0000, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    s.xf(0x1009, {1}).xf(0x100E, {1}).xf(0x1010, {1}).xf(0x103F, {0});
    s.xf(0x1018, {0}).xf(0x1019, {0});
    s.bp(0x00, 1u << 4);                              // GEN_MODE: 0 texgens, 1 color channel, 1 TEV stage, no culling (tests that need it set it)
    s.bp(0x20, (342 << 12) | 342).bp(0x21, ((342 + 639) << 12) | (342 + 479));
    s.bp(0x59, (171u << 10) | 171u);                  // scissor box offset 0: libogc stores (offset + 342) >> 1
    return s;
}

// ---- Tests ----------------------------------------------------------------------------------------------------
void testOrthoQuad() {
    Rig r;
    Stream s = base2d();
    s.bp(0x00, 1u << 14 | 1u << 4);                   // cull hardware value 1 (back faces)
    // Vertex: position direct 2 x s16 (VAT0 A: cnt 0 = xy, fmt 3 = s16 -> 3 << 1 = 6), color direct RGBA8888 (VCD 3 << 13 would be indexed; direct = 1)
    s.cp(0x50, (1u << 9) | (1u << 13)).cp(0x60, 0).cp(0x70, (3u << 1) | (5u << 14));
    s.drawHdr(0x80, 4);
    const int16_t xy[4][2] = {{0, 0}, {640, 0}, {640, 480}, {0, 480}};   // top-left, top-right, bottom-right, bottom-left
    for (int i = 0; i < 4; ++i) { s.u16(uint16_t(xy[i][0])).u16(uint16_t(xy[i][1])).u32(0x11223344 + i); }
    r.feed(s);
    check(r.rec.draws.size() == 1, "quad: one draw");
    if (r.rec.draws.size() != 1) return;
    const auto& d = r.rec.draws[0];
    // x' = 2x/640 - 1 -> -1, 1, 1, -1;   y' = 1 - 2y/480 -> 1, 1, -1, -1;   z' = 0/1000 - 1 = -1;   w' = 1 (YAGCD orthographic)
    const float ex[4] = {-1, 1, 1, -1}, ey[4] = {1, 1, -1, -1};
    for (int i = 0; i < 4; ++i) {
        check(near(d.v[i].pos[0], ex[i]) && near(d.v[i].pos[1], ey[i]) && near(d.v[i].pos[2], -1.0f) && near(d.v[i].pos[3], 1.0f), "quad: clip position");
    }
    check(d.v[1].color[0][0] == 0x11 && d.v[1].color[0][1] == 0x22 && d.v[1].color[0][2] == 0x33 && d.v[1].color[0][3] == 0x45, "quad: RGBA8888 color of vertex 1");
    check(d.idx == std::vector<uint16_t>({0, 1, 2, 0, 2, 3}), "quad: two triangles sharing the 0-2 diagonal");
    check(d.prim == Primitive::Triangles, "quad: triangle list");
    // Viewport from libogc GX_SetViewport: scale (w/2, -h/2), offset (x0 + w/2 + 342, y0 + h/2 + 342)
    check(near(d.state.viewport.x, 0) && near(d.state.viewport.y, 0) && near(d.state.viewport.width, 640) && near(d.state.viewport.height, 480), "viewport rectangle");
    check(near(d.state.viewport.nearZ, 0) && near(d.state.viewport.farZ, 1.0f, 1e-6f), "viewport depth range");
    check(d.state.scissor.x0 == 0 && d.state.scissor.y0 == 0 && d.state.scissor.x1 == 639 && d.state.scissor.y1 == 479, "scissor rectangle (342 removed)");
    check(r.core.stats().culledTriangles == 0, "clockwise quad survives cull-back (observed in the game's logo quads)");
    // Counter-clockwise: dropped by cull-back, kept with cull none.
    Stream s2;
    s2.drawHdr(0x90, 3);
    const int16_t ccw[3][2] = {{0, 0}, {0, 480}, {640, 480}};
    for (auto& p : ccw) s2.u16(uint16_t(p[0])).u16(uint16_t(p[1])).u32(0xFFFFFFFF);
    r.feed(s2);
    check(r.rec.draws.size() == 1 && r.core.stats().culledTriangles == 1, "counter-clockwise triangle culled by cull-back");
    Stream s3;
    s3.bp(0x00, 1u << 4);       // cull none
    s3.drawHdr(0x90, 3);
    for (auto& p : ccw) s3.u16(uint16_t(p[0])).u16(uint16_t(p[1])).u32(0xFFFFFFFF);
    r.feed(s3);
    check(r.rec.draws.size() == 2, "cull none keeps the triangle");
    Stream s4;
    s4.bp(0x00, (2u << 14) | (1u << 4));   // hardware value 2: cull front faces
    s4.drawHdr(0x90, 3);
    for (auto& p : ccw) s4.u16(uint16_t(p[0])).u16(uint16_t(p[1])).u32(0xFFFFFFFF);
    r.feed(s4);
    check(r.rec.draws.size() == 3, "cull-front keeps a back-facing triangle");
}

void testPerspectiveDepthRange() {
    Rig r;
    Stream s = base2d();
    // Perspective with near 1, far 3 (libogc guPerspective form): z' = E z + F with E = -n/(f-n) = -0.5, F = -f n/(f-n) = -1.5; w' = -z.
    s.xff(0x1020, {2.0f, 0.0f, 2.0f, 0.0f, -0.5f, -1.5f});
    s.xf(0x1026, {0});
    s.bp(0x00, 1u << 4);
    s.cp(0x50, 1u << 9).cp(0x70, (1u) | (4u << 1));       // position direct xyz float
    s.drawHdr(0x90, 3);
    const float p[3][3] = {{0, 0, -1}, {0, 0, -3}, {1, 1, -2}};
    for (auto& v : p) s.f32(v[0]).f32(v[1]).f32(v[2]);
    r.feed(s);
    if (r.rec.draws.size() != 1) { check(false, "perspective: draw"); return; }
    const auto& v = r.rec.draws[0].v;
    // near plane: z' = 0.5 - 1.5 = -1 with w' = 1 -> z/w = -1; far plane: z' = 1.5 - 1.5 = 0, w' = 3 -> 0. Clip volume -w <= z <= 0.
    check(near(v[0].pos[2], -1.0f) && near(v[0].pos[3], 1.0f), "near plane maps to z = -w");
    check(near(v[1].pos[2], 0.0f) && near(v[1].pos[3], 3.0f), "far plane maps to z = 0");
    check(near(v[2].pos[0], 2.0f) && near(v[2].pos[1], 2.0f) && near(v[2].pos[3], 2.0f), "perspective x' = A x, y' = C y, w' = -z");
}

void testPrimitives() {
    Rig r;
    Stream s = base2d();
    s.bp(0x00, 1u << 4);
    s.cp(0x50, 1u << 9).cp(0x70, 3u << 1);       // xy s16
    auto verts = [&](Stream& st, int n) { for (int i = 0; i < n; ++i) st.u16(uint16_t(i * 8)).u16(uint16_t(i * 4)); };
    s.drawHdr(0x98, 5); verts(s, 5);             // strip
    s.drawHdr(0xA0, 5); verts(s, 5);             // fan
    s.drawHdr(0x80, 8); verts(s, 8);             // two quads
    s.drawHdr(0xA8, 4); verts(s, 4);             // lines
    s.drawHdr(0xB0, 4); verts(s, 4);             // line strip
    s.drawHdr(0xB8, 3); verts(s, 3);             // points
    s.drawHdr(0x90, 7); verts(s, 7);             // triangles with a leftover vertex
    r.feed(s);
    if (r.rec.draws.size() != 7) { check(false, "primitives: seven draws"); return; }
    // Strip: triangle k uses (k, k+1, k+2); every second one swaps the first two so the winding is constant (YAGCD primitive rules)
    check(r.rec.draws[0].idx == std::vector<uint16_t>({0, 1, 2, 2, 1, 3, 2, 3, 4}), "triangle strip");
    check(r.rec.draws[1].idx == std::vector<uint16_t>({0, 1, 2, 0, 2, 3, 0, 3, 4}), "triangle fan");
    check(r.rec.draws[2].idx == std::vector<uint16_t>({0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7}), "two quads");
    check(r.rec.draws[3].prim == Primitive::Lines && r.rec.draws[3].idx == std::vector<uint16_t>({0, 1, 2, 3}), "line list");
    check(r.rec.draws[4].prim == Primitive::Lines && r.rec.draws[4].idx == std::vector<uint16_t>({0, 1, 1, 2, 2, 3}), "line strip");
    check(r.rec.draws[5].prim == Primitive::Points && r.rec.draws[5].idx == std::vector<uint16_t>({0, 1, 2}), "points");
    check(r.rec.draws[6].idx == std::vector<uint16_t>({0, 1, 2, 3, 4, 5}), "triangle list ignores a leftover vertex");
}

void testVertexFormats() {
    Rig r;
    Mem& m = r.mem;
    Stream s = base2d();
    s.bp(0x00, 1u << 4);
    // Position: indexed 8-bit from array 0 at 0x1000, stride 8, 3 x s16 with shift 4 (VAT A: cnt 1, fmt 3, shift 4).
    // Normal: none. Color 0: direct RGB565. Color 1: direct RGBA4444. Tex0: direct 2 x u8 shift 2 (VAT A: cnt 1, fmt 0, shift 2).
    m.put16(0x1000 + 0, uint16_t(int16_t(32))); m.put16(0x1002, uint16_t(int16_t(-48))); m.put16(0x1004, 16);          // entry 0: (2, -3, 1)
    m.put16(0x1008 + 0, 64); m.put16(0x100A, 0); m.put16(0x100C, 0);                                                    // entry 1: (4, 0, 0)
    s.cp(0xA0, 0x1000).cp(0xB0, 8);
    s.cp(0x50, (2u << 9) | (1u << 13) | (1u << 15)).cp(0x60, 1u);
    const uint32_t vatA = 1u | (3u << 1) | (4u << 4) | (0u << 13) | (0u << 14) | (1u << 17) | (3u << 18) | (1u << 21) | (0u << 22) | (2u << 25);
    s.cp(0x70, vatA);
    s.xf(0x1009, {2}).xf(0x100F, {1}).xf(0x1011, {1});
    s.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) {
        s.u8(i == 2 ? 1 : 0);                                 // index (entry 0, entry 0, entry 1)
        s.u16(0xF800);                                        // color0 RGB565: red
        s.u16(0x8421);                                        // color1 RGBA4444: r=8,g=4,b=2,a=1
        s.u8(8).u8(4);                                        // tex0 (u8 shift 2): 2.0, 1.0
    }
    r.feed(s);
    if (r.rec.draws.size() != 1) { check(false, "formats: one draw"); return; }
    const Vertex& v0 = r.rec.draws[0].v[0];
    const Vertex& v2 = r.rec.draws[0].v[2];
    // Ortho: x' = 2x/640 - 1 -> x=2: -0.99375; y=-3: 1 + 6/480 = 1.0125; indexed entry 1 has x=4
    check(near(v0.pos[0], 2.0f * 2 / 640 - 1) && near(v0.pos[1], 1.0f - 2.0f * -3 / 480), "indexed s16 position with shift 4");
    check(near(v2.pos[0], 2.0f * 4 / 640 - 1), "second array entry");
    check(v0.color[0][0] == 255 && v0.color[0][1] == 0 && v0.color[0][2] == 0 && v0.color[0][3] == 255, "RGB565 red -> (255,0,0,255)");
    // RGBA4444 0x8421: nibbles r=8 -> 136, g=4 -> 68, b=2 -> 34, a=1 -> 17 (n * 17)
    check(v0.color[1][0] == 136 && v0.color[1][1] == 68 && v0.color[1][2] == 34 && v0.color[1][3] == 17, "RGBA4444 expansion n*17");
    // Without texgens the stream's tex coordinates are not forwarded; load one texgen to check the u8-with-shift decode
    Stream t;
    t.xf(0x103F, {1});
    t.xf(0x1040, {5u << 7});             // texgen 0: regular, ST, source tex0
    t.xff(0x00F0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    t.xf(0x1018, {60u << 6});            // tex0 matrix index 60 = identity
    t.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) { t.u8(0); t.u16(0xF800).u16(0x8421).u8(8).u8(4); }
    r.feed(t);
    check(r.rec.draws.size() == 2 && near(r.rec.draws[1].v[0].tex[0][0], 2.0f) && near(r.rec.draws[1].v[0].tex[0][1], 1.0f) && near(r.rec.draws[1].v[0].tex[0][2], 1.0f), "u8 texcoords with shift 2 through identity texgen (s,t,q) = (2,1,1)");
}

void testTexGenAndLighting() {
    Rig r;
    Stream s = base2d();
    s.bp(0x00, 1u << 4);
    // pos xyz f32, normal xyz f32, tex0 st f32, all direct
    s.cp(0x50, (1u << 9) | (1u << 11)).cp(0x60, 1u).cp(0x70, 1u | (4u << 1) | (4u << 10) | (1u << 21) | (4u << 22));
    // Texgen 0: regular ST from tex0 through a texture matrix (index 30) that scales by 2; dual transform off.
    s.xf(0x103F, {1}).xf(0x1040, {5u << 7}).xf(0x1012, {0});
    s.xff(0x0078, {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0});
    s.xf(0x1018, {30u << 6});
    // Lighting on color 0: material from register 0xFF8040FF, ambient register black, light 0, diffuse clamp, no attenuation.
    s.xf(0x1009, {1}).xf(0x100C, {0xFF8040FFu}).xf(0x100A, {0x000000FFu});
    s.xf(0x100E, {(1u << 1) | (1u << 2) | (2u << 7)}).xf(0x1010, {0});
    s.xff(0x0400, {1, 0, 0, 0, 1, 0, 0, 0, 1});            // normal matrix 0 = identity
    std::vector<uint32_t> light(16, 0);
    light[3] = 0xFFFFFFFFu;
    float lp[3] = {0, 0, 1.0e6f};                          // a far light along +z: direction toward the light is (0,0,1)
    for (int i = 0; i < 3; ++i) std::memcpy(&light[10 + i], &lp[i], 4);
    s.xf(0x0600, light);
    s.drawHdr(0x90, 3);
    const float nrm[3][3] = {{0, 0, 1}, {0, 0.6f, 0.8f}, {0, 0, -1}};
    for (int i = 0; i < 3; ++i) s.f32(float(i)).f32(0).f32(0).f32(nrm[i][0]).f32(nrm[i][1]).f32(nrm[i][2]).f32(0.25f * float(i + 1)).f32(0.5f);
    r.feed(s);
    if (r.rec.draws.size() != 1) { check(false, "lighting: one draw"); return; }
    const auto& v = r.rec.draws[0].v;
    // N.L = 1: lacc = 0 + 255 -> (mat * (255 + 1)) >> 8 = mat. Alpha channel is unlit: the material register alpha 0xFF.
    check(v[0].color[0][0] == 255 && v[0].color[0][1] == 0x80 && v[0].color[0][2] == 0x40 && v[0].color[0][3] == 255, "fully lit vertex returns the material color");
    // N.L = 0.8: lacc = round(204) = 204; out = mat * 205 >> 8 -> R 255*205>>8 = 204, G 128*205>>8 = 102, B 64*205>>8 = 51 (~ mat * 0.8)
    check(v[1].color[0][0] == 204 && v[1].color[0][1] == 102 && v[1].color[0][2] == 51, "diffuse N.L = 0.8 scales the material by 0.8");
    // N.L = -1 with the clamped diffuse function: no light, ambient (0) only
    check(v[2].color[0][0] == 0 && v[2].color[0][1] == 0 && v[2].color[0][2] == 0, "clamped diffuse gives black for a back-facing normal");
    // Texgen: s = 2u, t = 2v, q = 1 for the ST form
    check(near(v[1].tex[0][0], 1.0f) && near(v[1].tex[0][1], 1.0f) && near(v[1].tex[0][2], 1.0f), "texture matrix scale 2 applied to (0.5, 0.5): (1, 1, 1)");
}

void testBlendAndTev() {
    Rig r;
    Stream s = base2d();
    s.cp(0x50, 1u << 9).cp(0x70, 3u << 1);
    // TEV stage 0: color (a,b,c,d) = (ZERO, TEXC, RASC, ZERO): fields d bits 0-3, c 4-7, b 8-11, a 12-15 -> 0xF8AF? a=F b=8 c=A d=F
    s.bp(0xC0, (0xFu << 12) | (0x8u << 8) | (0xAu << 4) | 0xF);
    // alpha env: d bits 4-6, c 7-9, b 10-12, a 13-15: (a,b,c,d) = (ZERO 7, TEXA 4, RASA 5, ZERO 7), dest prev, clamp bit 19
    s.bp(0xC1, (7u << 13) | (4u << 10) | (5u << 7) | (7u << 4) | (1u << 19));
    // TREF0: map 0, coord 0, enable (bit 6), color channel 0
    s.bp(0x28, 0x40);
    s.bp(0x41, 1u | (1u << 2) | (1u << 3) | (1u << 4) | (4u << 8) | (5u << 5));       // blend, dither, color+alpha update, src = srcalpha(4), dst = 1-srcalpha(5)
    s.bp(0x40, 1u | (3u << 1) | (1u << 4));                                            // z test lequal, write
    s.bp(0xF3, 0 | (7u << 16) | (7u << 19) | (0u << 22));                              // alpha compare: always AND always
    s.bp(0x43, 0);                                                                     // RGB8_Z24
    s.bp(0xF6, 0);
    // Texture 0: 1x1 RGBA8 at 0x2000 (tile of 64 bytes: AR pair then GB pair)
    r.mem.bytes[0x2000] = 0x80; r.mem.bytes[0x2001] = 0xFF; r.mem.bytes[0x2020] = 0x40; r.mem.bytes[0x2021] = 0x20;     // A=0x80 R=0xFF, G=0x40 B=0x20
    s.bp(0x88, 0 | (0u << 10) | (6u << 20)).bp(0x94, 0x2000 >> 5).bp(0x80, 0).bp(0x84, 0);
    s.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0);
    r.feed(s);
    if (r.rec.draws.size() != 1) { check(false, "tev: one draw"); return; }
    const PipelineState& p = r.rec.draws[0].state;
    const TevStage& t = p.tev.stages[0];
    check(t.color.in[0] == uint8_t(TevColorIn::Zero) && t.color.in[1] == uint8_t(TevColorIn::TexC) && t.color.in[2] == uint8_t(TevColorIn::RasC) && t.color.in[3] == uint8_t(TevColorIn::Zero), "TEV color inputs (ZERO, TEXC, RASC, ZERO)");
    check(t.alpha.in[1] == uint8_t(TevAlphaIn::TexA) && t.alpha.in[2] == uint8_t(TevAlphaIn::RasA) && t.alpha.clamp, "TEV alpha inputs and clamp");
    check(t.texMap == 0 && t.texCoord == 0 && p.tev.numStages == 1, "TEV stage texture selection");
    check(p.blend.mode == BlendMode::Blend && p.blend.src == BlendFactor::SrcAlpha && p.blend.dst == BlendFactor::InvSrcAlpha && p.blend.dither && p.blend.colorUpdate && p.blend.alphaUpdate, "blend state");
    check(p.depth.test && p.depth.func == CompareFunc::LEqual && p.depth.write, "z mode");
    check(p.alphaCompare.comp0 == CompareFunc::Always && p.alphaCompare.comp1 == CompareFunc::Always, "alpha compare");
    check(p.maps[0].valid && p.maps[0].image && p.maps[0].image->width == 1, "bound texture");
    if (p.maps[0].image) check(p.maps[0].image->rgba[0] == (0xFFu | 0x40u << 8 | 0x20u << 16 | 0x80u << 24), "RGBA8 tile decodes AR then GB planes");
}

// Fog constants. Perspective: ze = A / (B - z) and libogc stores A divided by 2^shift (b_expn) with B reduced by the same
// power, so A comes back as A_reg * 2^shift. Orthographic: ze = A * z with A as stored; the shift belongs to B_SHF, which the
// orthographic formula does not use. The game's GXSetFog leaves FOG_PARAM_1/2 untouched for orthographic fog, so the light map
// of the hero's house is drawn with shift 1 and b magnitude 0x40000F left over from a perspective "no fog" call.
void testFogConstants() {
    Rig r;
    // GX_SetFog(linear, start 20, end 60, near 0, far 100) on an orthographic projection: A = (100-0)/(60-20) = 2.5 (0x40200000),
    // C = (20-0)/(60-20) = 0.5 (0x3F000000); FOG_PARAM_0/3 hold the top 20 bits of the floats.
    auto fogOf = [&](bool orthographic) {
        Stream s = base2d();
        s.bp(0xEE, 0x40200).bp(0xEF, 0x40000F).bp(0xF0, 1).bp(0xF1, 0x3F000u | (orthographic ? 1u << 20 : 0u) | 2u << 21).bp(0xF2, 0x808080);
        s.cp(0x50, 1u << 9).cp(0x70, 3u << 1);
        s.drawHdr(0x90, 3);
        for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0);
        r.feed(s);
        return r.rec.draws.back().state.fog;
    };
    const FogState o = fogOf(true);
    check(o.type == FogType::Linear && o.orthographic && near(o.a, 2.5f) && near(o.c, 0.5f), "orthographic fog: A is not scaled by the left-over exponent shift");
    const FogState p = fogOf(false);
    check(!p.orthographic && near(p.a, 5.0f) && near(p.c, 0.5f), "perspective fog: A is scaled by the exponent shift");
}

void testTextureFormats() {
    Rig r;
    Mem& m = r.mem;
    auto bind = [&](uint32_t fmt, uint32_t w, uint32_t h, uint32_t addr, uint32_t tlutReg = 0, uint32_t mode0 = 0, uint32_t mode1 = 0) {
        Stream s = base2d();
        s.bp(0x28, 0x40).bp(0x88, (w - 1) | (h - 1) << 10 | fmt << 20).bp(0x94, addr >> 5).bp(0x80, mode0).bp(0x84, mode1).bp(0x98, tlutReg);
        s.cp(0x50, 1u << 9).cp(0x70, 3u << 1);
        s.drawHdr(0x90, 3);
        for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0);
        r.feed(s);
        return r.rec.draws.back().state.maps[0].image;
    };
    // I4, 8x8 tile of 32 bytes: row y has 4 bytes, high nibble first. Texel (x=1,y=0) = low nibble of byte 0; (x=0,y=1) = high nibble of byte 4.
    m.bytes[0x3000] = 0x1F; m.bytes[0x3004] = 0x70;
    auto t = bind(0, 8, 8, 0x3000);
    check(t && t->rgba[0] == 0x11111111u && t->rgba[1] == 0xFFFFFFFFu && t->rgba[8] == 0x77777777u, "I4: nibbles, replicated into RGBA (n*17)");
    // I8 8x4 tile: byte y*8+x
    m.bytes[0x3100] = 0x40; m.bytes[0x3100 + 9] = 0xA0;
    t = bind(1, 8, 4, 0x3100);
    check(t && t->rgba[0] == 0x40404040u && t->rgba[8 + 1] == 0xA0A0A0A0u, "I8: intensity into all four channels");
    // IA8 4x4 tile: 2 bytes per texel, first byte alpha, second intensity
    m.bytes[0x3200] = 0x80; m.bytes[0x3201] = 0x20;
    t = bind(3, 4, 4, 0x3200);
    check(t && t->rgba[0] == (0x20u | 0x20u << 8 | 0x20u << 16 | 0x80u << 24), "IA8: alpha first, then intensity");
    // IA4 8x4 tile: byte y*8+x, high nibble alpha, low nibble intensity
    m.bytes[0x3300] = 0x8F;
    t = bind(2, 8, 4, 0x3300);
    check(t && t->rgba[0] == (255u | 255u << 8 | 255u << 16 | (8u * 17) << 24), "IA4: alpha nibble then intensity nibble");
    // RGB565 4x4 tile: 0xF800 red, 0x07E0 green at texel 1, 0x001F blue at texel 2
    m.put16(0x3400, 0xF800); m.put16(0x3402, 0x07E0); m.put16(0x3404, 0x001F);
    t = bind(4, 4, 4, 0x3400);
    check(t && t->rgba[0] == 0xFF0000FFu && t->rgba[1] == 0xFF00FF00u && t->rgba[2] == 0xFFFF0000u, "RGB565 red, green, blue");
    // RGB5A3: bit 15 set -> RGB555 opaque; clear -> A3 R4 G4 B4. 0xFC00 = red; 0x7F00 = alpha 7 (255), red 15, rest 0
    m.put16(0x3500, 0xFC00); m.put16(0x3502, 0x7F00); m.put16(0x3504, 0x2F00);
    t = bind(5, 4, 4, 0x3500);
    check(t && t->rgba[0] == 0xFF0000FFu && t->rgba[1] == 0xFF0000FFu && t->rgba[2] == ((255u) | (((2u << 5) | (2u << 2) | (2u >> 1))) << 24), "RGB5A3 both encodings");
    // CMPR: one 8x8 block = four 4x4 sub-blocks of (c0, c1, 4 rows of 2-bit selectors). c0 = 0xF800 (red) > c1 = 0x001F (blue):
    // palette 0 red, 1 blue, 2 = (5 red + 3 blue)/8, 3 = (3 red + 5 blue)/8. Row 0 selectors 0,1,2,3 -> 0b00011011 = 0x1B.
    uint32_t a = 0x3600;
    m.put16(a, 0xF800); m.put16(a + 2, 0x001F); m.bytes[a + 4] = 0x1B;
    t = bind(14, 8, 8, 0x3600);
    check(t && t->rgba[0] == 0xFF0000FFu && t->rgba[1] == 0xFFFF0000u, "CMPR endpoints");
    check(t && ((t->rgba[2] & 0xFF) == (255u * 5 / 8)) && (((t->rgba[2] >> 16) & 0xFF) == (255u * 3 / 8)), "CMPR 5/8-3/8 interpolation (red 159, blue 95)");
    // Color index with a TLUT: C8 8x4 tile, palette RGB565 at offset 0 with entries 0 = red, 1 = green.
    m.put16(0x3800, 0xF800); m.put16(0x3802, 0x07E0);
    m.bytes[0x3700] = 1;
    Stream l;
    l.bp(0x64, 0x3800 >> 5).bp(0x65, 0 | (1u << 10));             // 1 x 16 entries from 0x3800 to palette offset 0
    r.feed(l);
    t = bind(9, 8, 4, 0x3700, (1u << 10) | 0);                     // TX_SETTLUT: RGB565 palette at offset 0
    check(t && t->rgba[0] == 0xFF00FF00u && t->rgba[1] == 0xFF0000FFu, "C8 through an RGB565 TLUT");
    // Mip chain: LIN_MIP_LIN (hardware 6) with max LOD 2.0 on a 4x4 RGB565 texture -> levels 4x4, 2x2, 1x1
    t = bind(4, 4, 4, 0x3400, 0, 6u << 5, 32u << 8);
    check(t && t->levelCount == 3 && t->levels[1].width == 2 && t->levels[2].width == 1, "mip levels follow the filter and max LOD");
    // Cache: the same bytes bound again decode once
    const uint64_t decodes = r.core.stats().textureDecodes;
    bind(4, 4, 4, 0x3400);
    bind(4, 4, 4, 0x3400);
    check(r.core.stats().textureDecodes == decodes, "identical texture content hits the decode cache");
}

// GXPreLoadEntireTexture (BP 0x60-0x63) copies the texture into texture memory; a map set to the "preloaded" image type (bit 21 of
// TX_SETIMAGE1, bits 0-14 = TMEM line offset) samples TMEM, so overwriting the RAM copy afterwards (the game frees its font arc after
// preloading) must not change the texture. A map of the cached type reads RAM as before.
void testTexturePreload() {
    Rig r;
    Mem& m = r.mem;
    auto bindWith = [&](uint32_t fmt, uint32_t w, uint32_t h, uint32_t ramAddr, uint32_t img1, uint32_t img2) {
        Stream s = base2d();
        s.bp(0x28, 0x40).bp(0x88, (w - 1) | (h - 1) << 10 | fmt << 20).bp(0x94, ramAddr >> 5).bp(0x8C, img1).bp(0x90, img2).bp(0x80, 0).bp(0x84, 0).bp(0x98, 0);
        s.cp(0x50, 1u << 9).cp(0x70, 3u << 1);
        s.drawHdr(0x90, 3);
        for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0);
        r.feed(s);
        return r.rec.draws.back().state.maps[0].image;
    };
    // I4 8x8 (one 32-byte tile, tile type 1 in the preload registers): texel (0,0) = high nibble 1, texel (1,0) = low nibble F.
    m.bytes[0x4000] = 0x1F;
    Stream pre;
    pre.bp(0x60, 0x4000 >> 5).bp(0x61, 0x40).bp(0x62, 0).bp(0x63, 1u | 1u << 15);   // RAM 0x4000, even bank at line 0x40, 1 line
    r.feed(pre);
    m.bytes[0x4000] = 0xA5;                                                         // the RAM copy changes after the preload
    auto t = bindWith(0, 8, 8, 0x4000, 0x200000 | 0x40, 0);
    check(t && t->rgba[0] == 0x11111111u && t->rgba[1] == 0xFFFFFFFFu, "preloaded I4 is sampled from TMEM, not from the changed RAM");
    t = bindWith(0, 8, 8, 0x4000, 0x40, 0);
    check(t && t->rgba[0] == 0xAAAAAAAAu && t->rgba[1] == 0x55555555u, "the same map with the cached image type reads RAM");
    // RGBA8 4x4 (tile type 3): RAM tile = 32 bytes of (A,R) pairs, then 32 bytes of (G,B) pairs. Texel 0: A 0x80 R 0x10 G 0x20 B 0x30.
    m.bytes[0x5000] = 0x80; m.bytes[0x5001] = 0x10; m.bytes[0x5020] = 0x20; m.bytes[0x5021] = 0x30;
    Stream pre8;
    pre8.bp(0x60, 0x5000 >> 5).bp(0x61, 0x10).bp(0x62, 0x20).bp(0x63, 1u | 3u << 15);   // AR line to even bank line 0x10, GB line to odd bank line 0x20
    r.feed(pre8);
    m.bytes[0x5000] = 0; m.bytes[0x5001] = 0; m.bytes[0x5020] = 0; m.bytes[0x5021] = 0;
    t = bindWith(6, 4, 4, 0x5000, 0x200000 | 0x10, 0x20);
    check(t && t->rgba[0] == (0x10u | 0x20u << 8 | 0x30u << 16 | 0x80u << 24), "preloaded RGBA8 is gathered from the even and odd banks");
    // With max LOD 0 a mip filter needs only the base level.
    t = nullptr;
    Stream one = base2d();
    one.bp(0x28, 0x40).bp(0x88, 7u | 7u << 10).bp(0x94, 0x4000 >> 5).bp(0x8C, 0x200000 | 0x40).bp(0x90, 0).bp(0x80, 6u << 5).bp(0x84, 0).bp(0x98, 0);
    one.cp(0x50, 1u << 9).cp(0x70, 3u << 1);
    one.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) one.u16(uint16_t(i)).u16(0);
    check(!r.feedFails(one) && r.rec.draws.back().state.maps[0].image && r.rec.draws.back().state.maps[0].image->levelCount == 1, "a preloaded map with max LOD 0 binds its single level");
}

// Preloaded mip chains. Layout evidence (the BP 0x60-0x63 writes of the game's lit windows, mapwindow.tpl image 0, a 256x128 CMPR
// texture bound with even line 0x5123 and odd line 0x33DE): one load per level, BP 0x61 (the destination) / 0x62 =
// 0x5123/0x33DE, 0x33DE/0x5323, 0x5323/0x345E, 0x345E/0x5343 for levels 0-3 of 512, 128, 32 and 8 lines. So levels 0 and 2 lie
// one after the other from the even offset (0x5123 + 512 = 0x5323) and levels 1 and 3 from the odd one (0x33DE + 128 = 0x345E).
// The tests repeat that with 16x16 textures: levels of 16x16, 8x8, 4x4 and 2x2 take 4, 1, 1 and 1 lines in I4 and in CMPR.
constexpr uint32_t kMipRam = 0x4000;
constexpr uint32_t kMipLines[4] = {4, 1, 1, 1};

// One load per level as traced: the destination of level l goes to 0x61 and the other offset's next free line to 0x62.
Stream preloadChain(uint32_t ram, uint32_t evenLine, uint32_t oddLine, uint32_t tileType) {
    Stream s;
    uint32_t next[2] = {evenLine, oddLine};
    for (int l = 0; l < 4; ++l) {
        s.bp(0x60, ram >> 5).bp(0x61, next[l & 1]).bp(0x62, next[(l & 1) ^ 1]).bp(0x63, kMipLines[l] | tileType << 15);
        next[l & 1] += kMipLines[l];
        ram += kMipLines[l] * 32;
    }
    return s;
}
// A triangle with map 0 = a preloaded 16x16 texture, filter lin_mip_lin (hardware 6), max LOD 3.
Stream bindMipMap(uint32_t fmt, uint32_t evenLine, uint32_t oddLine) {
    Stream s = base2d();
    s.bp(0x28, 0x40).bp(0x88, 15u | 15u << 10 | fmt << 20).bp(0x94, kMipRam >> 5).bp(0x8C, 0x200000 | evenLine).bp(0x90, oddLine).bp(0x80, 6u << 5).bp(0x84, 48u << 8).bp(0x98, 0);
    s.cp(0x50, 1u << 9).cp(0x70, 3u << 1);
    s.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0);
    return s;
}
// First texel of each level.
bool levelsAre(const std::shared_ptr<const Texture>& t, const uint32_t (&want)[4]) {
    if (!t || t->levelCount != 4) return false;
    for (int l = 0; l < 4; ++l)
        if (t->rgba[t->levels[l].offsetTexels] != want[l]) return false;
    return true;
}

void testPreloadedMips() {
    {   // I4: a byte 0x11 is two texels of value 1 (expanded 0x11 in all four channels).
        Rig r;
        uint8_t* ram = r.mem.bytes.data() + kMipRam;
        const uint8_t level0Tiles[4] = {0x11, 0x55, 0x66, 0x77};                // the four 8x8 tiles of level 0, row by row
        for (int i = 0; i < 4; ++i) std::memset(ram + i * 32, level0Tiles[i], 32);
        std::memset(ram + 128, 0x22, 32);                                       // level 1
        std::memset(ram + 160, 0x33, 32);                                       // level 2
        std::memset(ram + 192, 0x44, 32);                                       // level 3
        r.feed(preloadChain(kMipRam, 0x100, 0x4000, 1));
        std::memset(r.mem.bytes.data() + 0x8000, 0x99, 32);                     // a second level 1, loaded at another odd line
        Stream other;
        other.bp(0x60, 0x8000 >> 5).bp(0x61, 0x6000).bp(0x62, 0x100).bp(0x63, 1u | 1u << 15);
        r.feed(other);
        std::memset(ram, 0xFF, 7 * 32);                                         // the RAM copy changes after the preload
        r.feed(bindMipMap(0, 0x100, 0x4000));
        auto t = r.rec.draws.back().state.maps[0].image;
        check(levelsAre(t, {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u}), "preloaded I4 mips: even levels from the even offset, odd levels from the odd offset, not from RAM");
        check(t && t->rgba[8] == 0x55555555u && t->rgba[8 * 16] == 0x66666666u && t->rgba[8 * 16 + 8] == 0x77777777u, "preloaded I4 mips: the four tiles of level 0 follow each other");
        // Same even offset, other odd offset (level 3 then comes from line 0x6001, never loaded: 0): a different image.
        r.feed(bindMipMap(0, 0x100, 0x6000));
        auto u = r.rec.draws.back().state.maps[0].image;
        check(t && u && u->key != t->key && levelsAre(u, {0x11111111u, 0x99999999u, 0x33333333u, 0u}), "the odd offset is part of a preloaded texture's identity");
    }
    {   // CMPR: every sub-block has colour 0 = c, colour 1 = 0 and all indices 0, so the level is solid c (RGB565).
        Rig r;
        uint8_t* ram = r.mem.bytes.data() + kMipRam;
        auto solid = [&](uint32_t at, uint32_t lines, uint16_t c) {
            for (uint32_t b = 0; b < lines * 4; ++b) r.mem.put16(at + b * 8, c);
        };
        solid(kMipRam, 4, 0xF800);                                              // level 0 red
        solid(kMipRam + 128, 1, 0x07E0);                                        // level 1 green
        solid(kMipRam + 160, 1, 0x001F);                                        // level 2 blue
        solid(kMipRam + 192, 1, 0xFFFF);                                        // level 3 white
        r.feed(preloadChain(kMipRam, 0x5123, 0x33DE, 0));
        std::memset(ram, 0, 7 * 32);
        r.feed(bindMipMap(14, 0x5123, 0x33DE));
        check(levelsAre(r.rec.draws.back().state.maps[0].image, {0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u, 0xFFFFFFFFu}), "preloaded CMPR mips are gathered from both offsets");
    }
    // A level beyond the 1 MiB (0x8000 lines) texture memory fails loudly, for either offset: level 2 after a level 0 that ends at
    // the last line, level 3 after a level 1 on the last line. The levels that fit are loaded first.
    const uint32_t beyond[2][2] = {{0x7FFC, 0x100}, {0x100, 0x7FFF}};
    for (const auto& at : beyond) {
        Rig r;
        Stream pre;
        pre.bp(0x60, kMipRam >> 5).bp(0x61, at[0]).bp(0x62, at[1]).bp(0x63, 4u | 1u << 15);
        pre.bp(0x60, kMipRam >> 5).bp(0x61, at[1]).bp(0x62, at[0]).bp(0x63, 1u | 1u << 15);
        r.feed(pre);
        std::string msg;
        check(r.feedFails(bindMipMap(0, at[0], at[1]), &msg) && msg.find("beyond texture memory") != std::string::npos, "a preloaded mip level beyond texture memory fails loudly");
    }
    {   // RGBA8 with mips: the layout is not modelled.
        Rig r;
        std::string msg;
        check(r.feedFails(bindMipMap(6, 0x100, 0x4000), &msg) && msg.find("preloaded RGBA8 texture with a mip chain") != std::string::npos, "a preloaded RGBA8 mip chain fails loudly");
    }
}

void testEfbCopies() {
    Rig r;
    Stream s = base2d();
    // XFB copy with clear: source (0,0) 640x480, destination 0x10000, clear color A=0xFF R=0x10, G=0x20 B=0x30, z 0xFFFFFF.
    s.bp(0x49, 0).bp(0x4A, (479u << 10) | 639u).bp(0x4B, 0x10000 >> 5).bp(0x4D, 640 >> 4);
    s.bp(0x4F, 0xFF10).bp(0x50, 0x2030).bp(0x51, 0xFFFFFF);
    s.bp(0x41, (1u << 3) | (1u << 4)).bp(0x40, (1u) | (7u << 1) | (1u << 4));      // color and alpha update, z update
    s.bp(0x4E, 256);
    s.bp(0x53, 0x30A208).bp(0x54, 0x00820A);
    s.bp(0x52, (1u << 14) | (1u << 11) | 0x3);
    r.feed(s);
    if (r.rec.copies.size() != 1) { check(false, "xfb copy delivered"); return; }
    const EfbCopyCommand& c = r.rec.copies[0];
    check(c.target == CopyTarget::Xfb && c.srcWidth == 640 && c.srcHeight == 480 && c.destAddr == 0x10000 && c.destWidth == 640 && c.destHeight == 480, "XFB copy geometry");
    check(c.clear.color && c.clear.alpha && c.clear.z && c.clear.rgba[0] == 0x10 && c.clear.rgba[1] == 0x20 && c.clear.rgba[2] == 0x30 && c.clear.rgba[3] == 0xFF && c.clear.z24 == 0xFFFFFF, "clear colors");
    check(c.clampTop && c.clampBottom, "copy clamp bits");
    check(c.vfilter[0] == 8 && c.vfilter[1] == 8 && c.vfilter[2] == 10 && c.vfilter[3] == 12 && c.vfilter[4] == 10 && c.vfilter[5] == 8 && c.vfilter[6] == 8, "vertical filter taps (6 bits each, regs 0x53/0x54)");
    check(near(c.yScale, 1.0f), "y scale 256/256");
    check(r.host.copiesSeen == 1, "host sees the copy");
    // finish and token services
    Stream t;
    t.bp(0x45, 2).bp(0x48, 0x1234).bp(0x47, 0x4321);
    r.feed(t);
    check(r.host.finishes == 1 && r.host.tokens == 2 && r.host.ints == 1 && r.host.lastToken == 0x4321, "finish and token services reach the host");
    // Copy to texture: RGB565 format 4 (lfmt 4 -> bits 4-6), 64x64 to 0x20000; then a texture bound there aliases the copy.
    Rig q;
    Stream u = base2d();
    u.bp(0x49, 0).bp(0x4A, (63u << 10) | 63u).bp(0x4B, 0x20000 >> 5).bp(0x43, 0);
    u.bp(0x52, (4u << 4) | (1u << 16));            // not XFB, no clear, format RGB565 (class bit 15 clear)
    u.cp(0x50, 1u << 9).cp(0x70, 3u << 1);
    u.bp(0x28, 0x40).bp(0x88, 63u | (63u << 10) | (4u << 20)).bp(0x94, 0x20000 >> 5);
    u.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) u.u16(uint16_t(i)).u16(0);
    q.feed(u);
    check(q.rec.copies.size() == 1 && q.rec.copies[0].target == CopyTarget::Texture && q.rec.copies[0].texFormat == 4 && q.rec.copies[0].destWidth == 64, "copy to texture (RGB565)");
    check(q.rec.draws.size() == 1 && q.rec.draws[0].state.maps[0].efbCopyId == q.rec.copies[0].id && !q.rec.draws[0].state.maps[0].image, "texture bound at a copy destination references the copy");
    check(q.rec.order.size() == 2 && q.rec.order[0] == "copy", "copy precedes the draw that samples it");
    // CPU rewrites the destination: the next bind reads RAM and logs once
    q.mem.bytes[0x20000] = 0x55;
    Stream v;
    v.bp(0x66, 0);                                      // texture cache invalidate
    v.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) v.u16(uint16_t(i)).u16(0);
    q.feed(v);
    check(q.rec.draws.size() == 2 && q.rec.draws[1].state.maps[0].efbCopyId == 0 && q.rec.draws[1].state.maps[0].image, "changed destination memory falls back to RAM");
    check(q.host.logs.size() == 1, "the fallback is logged once");
    q.feed(v);
    check(q.host.logs.size() == 1, "and not again");
}

// The specialised loaders and the 4-wide batch XF must give bit-identical vertices to the generic scalar path (AWL_GX_SCALAR=1),
// for draws whose size is not a multiple of four, with lighting, two texgens and both post-matrix forms.
void testBatchPathEqualsScalar() {
    auto build = [](Mem& m, Stream& s) {
        // arrays: pos s16 xyz (shift 8) stride 6 at 0x1000, nrm f32 stride 12 at 0x2000, col RGB565 stride 2 at 0x3000, tex s16 st (shift 10) stride 4 at 0x4000
        for (uint32_t i = 0; i < 64; ++i) {
            m.put16(0x1000 + 6 * i, uint16_t(int16_t(int(i * 37) % 1500 - 700)));
            m.put16(0x1002 + 6 * i, uint16_t(int16_t(int(i * 91) % 1200 - 500)));
            m.put16(0x1004 + 6 * i, uint16_t(int16_t(-300 - int(i * 53) % 900)));
            const float n[3] = {float(int(i * 7) % 13 - 6), float(int(i * 5) % 11 - 5), float(int(i * 3) % 9 + 1)};
            const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            for (int k = 0; k < 3; ++k) m.putf(0x2000 + 12 * i + 4 * k, n[k] / len);
            m.put16(0x3000 + 2 * i, uint16_t(i * 1021));
            m.put16(0x4000 + 4 * i, uint16_t(int16_t(int(i * 211) % 2000 - 300)));
            m.put16(0x4002 + 4 * i, uint16_t(int16_t(int(i * 97) % 1800)));
        }
        s.xff(0x1020, {2.0f, 0.0f, 2.5f, 0.0f, -0.5f, -1.5f});          // perspective, near 1 far 3
        s.xf(0x1026, {0});
        s.xff(0x0000, {0.9f, 0.1f, 0.0f, 0.5f, -0.1f, 0.9f, 0.2f, -0.25f, 0.0f, -0.2f, 0.95f, 0.125f});   // position matrix 0
        s.xff(0x0400, {0.9f, 0.1f, 0.0f, -0.1f, 0.9f, 0.2f, 0.0f, -0.2f, 0.95f});                        // normal matrix 0
        s.xff(0x0078, {0.5f, 0.0f, 0.0f, 0.25f, 0.0f, 0.5f, 0.0f, 0.125f, 0.0f, 0.0f, 1.0f, 0.0f});     // texture matrix 30
        s.xff(0x00F0, {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f});        // matrix 60: identity
        s.xff(0x0500 + 4 * 61, {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f});   // post matrix 61: identity
        s.xff(0x0500 + 4 * 5, {0.5f, 0.25f, 0.0f, 0.1f, 0.0f, 0.75f, 0.5f, 0.2f, 0.0f, 0.0f, 1.0f, 0.3f});   // post matrix 5
        s.xf(0x1018, {(30u << 6) | (60u << 12)});                       // tex0 -> matrix 30, tex1 -> 60
        std::vector<uint32_t> light(16, 0);
        light[3] = 0xE0C0A0FFu;
        const float lp[3] = {3.0f, 4.0f, 5.0f}, la[3] = {1.0f, 0, 0}, lk[3] = {2.0f, 0, 0};
        for (int i = 0; i < 3; ++i) { std::memcpy(&light[10 + i], &lp[i], 4); std::memcpy(&light[4 + i], &la[i], 4); std::memcpy(&light[7 + i], &lk[i], 4); }
        s.xf(0x0600, light);
        s.xf(0x1009, {1}).xf(0x100A, {0x20304050u}).xf(0x100C, {0x80604020u});
        s.xf(0x100E, {(1u << 0) | (1u << 1) | (1u << 2) | (2u << 7) | (1u << 9) | (1u << 10)});   // vertex material, light 0, diffuse clamp, spot attenuation
        s.xf(0x1010, {0});
        s.xf(0x103F, {2}).xf(0x1040, {(5u << 7)}).xf(0x1041, {(1u << 1) | (1u << 2) | (0u << 7)}).xf(0x1012, {1});
        s.xf(0x1050, {61u}).xf(0x1051, {5u});
        s.bp(0x00, 1u << 4);
        s.cp(0x50, (2u << 9) | (2u << 11) | (2u << 13)).cp(0x60, 2u);
        s.cp(0x70, 1u | (3u << 1) | (8u << 4) | (4u << 10) | (0u << 14) | (1u << 21) | (3u << 22) | (10u << 25));
        s.cp(0xA0, 0x1000).cp(0xB0, 6).cp(0xA1, 0x2000).cp(0xB1, 12).cp(0xA2, 0x3000).cp(0xB2, 2).cp(0xA4, 0x4000).cp(0xB4, 4);
    };
    uint64_t batched = 0;
    auto run = [&](bool scalar) {
        Mem mem;
        Stream s;
        build(mem, s);
        for (uint32_t count : {1u, 3u, 4u, 5u, 7u, 11u, 8u}) {
            s.drawHdr(count % 2 ? 0x98 : 0x90, count);      // odd counts as strips (a single vertex makes no triangle), even counts as triangle lists
            for (uint32_t i = 0; i < count; ++i) { s.u8((i * 5 + count) % 64); s.u8((i * 3 + 2 * count) % 64); s.u8((i * 11 + 7) % 64); s.u8((i * 13 + 3 * count) % 64); }
        }
        if (scalar) _putenv_s("AWL_GX_SCALAR", "1");
        Rec rec;
        Host host;
        Core core{mem, rec, host};
        _putenv_s("AWL_GX_SCALAR", "");
        core.feed(s.b.data(), s.b.size());
        batched = core.stats().batchedDraws;
        return rec.draws;
    };
    uint64_t batchedScalar = 0;
    const auto batch = run(false);
    const uint64_t batchedFast = batched;
    const auto scalar = run(true);
    batchedScalar = batched;
    check(batchedFast == 7 && batchedScalar == 0, "the 4-wide path runs for the indexed draws and is off in scalar mode");
    check(batch.size() == scalar.size() && batch.size() == 6, "batch and scalar paths deliver the same draws");
    bool same = batch.size() == scalar.size();
    for (size_t d = 0; same && d < batch.size(); ++d) {
        same = batch[d].idx == scalar[d].idx && batch[d].v.size() == scalar[d].v.size();
        for (size_t i = 0; same && i < batch[d].v.size(); ++i) {
            const Vertex &a = batch[d].v[i], &b = scalar[d].v[i];
            // compare the defined contents bit for bit: clip position, both colors, the two texgen outputs
            same = std::memcmp(a.pos, b.pos, sizeof a.pos) == 0 && std::memcmp(a.color, b.color, sizeof a.color) == 0 && std::memcmp(a.tex, b.tex, sizeof a.tex) == 0;
        }
    }
    check(same, "specialised loaders + 4-wide XF are bit-identical to the scalar path (11 vertices = 3 batches, lighting, 2 texgens)");
    // Hand check of one vertex of the first draw (index 5): the first draw has one vertex only, so no triangle; use the last draw instead.
    check(!batch.empty() && !batch.back().v.empty() && std::isfinite(batch.back().v[0].pos[0]) && batch.back().v[0].pos[3] > 0.0f, "perspective w = -z is positive for points in front of the camera");
}

// A perspective object as the title scene draws it: indexed s16 positions (shift 14), a rotation + translation model-view matrix,
// the game's projection shape (near 0.3, far 1024), and a light behind the camera whose diffuse term is negative for an upward
// normal, so only the ambient term remains. Expected values are computed here in double precision from the formulas (YAGCD XF
// projection, libogc lighting API), not from the implementation.
void testPerspectiveObjectAndDarkLight() {
    Rig r;
    Mem& m = r.mem;
    // array 0 (pos): three vertices as s16 / 2^14: (-0.75, 0.25, -0.5), (0.5, 0.25, -0.25), (0, 0.5, 0.5)
    const int16_t pos[3][3] = {{-12288, 4096, -8192}, {8192, 4096, -4096}, {0, 8192, 8192}};
    for (int v = 0; v < 3; ++v)
        for (int c = 0; c < 3; ++c) m.put16(0x1000 + 6 * v + 2 * c, uint16_t(pos[v][c]));
    // normal array: the same unit normal for all (indexed, f32): (0.28, 0.93, -0.24) normalised
    double n[3] = {0.28, 0.93, -0.24};
    const double nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    for (double& x : n) x /= nl;
    for (int c = 0; c < 3; ++c) m.putf(0x2000 + 4 * c, float(n[c]));
    // color array: RGBA4444 0x8880 (r=g=b=8, a=0), one entry
    m.put16(0x3000, 0x8880);
    Stream s;
    // model-view: rotation by 25 degrees about the y axis and by 10 degrees about x, translation (-20, -11, -93)
    const double ay = 25.0 * 3.14159265358979 / 180.0, ax = 10.0 * 3.14159265358979 / 180.0;
    const double cy = std::cos(ay), sy = std::sin(ay), cx = std::cos(ax), sx = std::sin(ax);
    const double R[3][3] = {{cy, 0, sy}, {sx * sy, cx, -sx * cy}, {-cx * sy, sx, cx * cy}};
    const double T[3] = {-20.0, -11.0, -93.0};
    std::vector<float> mv;
    for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) mv.push_back(float(R[i][j])); mv.push_back(float(T[i])); }
    s.xff(0x0000, mv);
    std::vector<float> nm;
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) nm.push_back(float(R[i][j]));
    s.xff(0x0400, nm);
    // projection: x' = A x + B z, y' = C y + D z, z' = E z + F, w' = -z (near 0.3, far 1024: E = -n/(f-n), F = -f n/(f-n))
    const double A = 2.78, C = 3.7, E = -0.3 / (1024.0 - 0.3), F = -1024.0 * 0.3 / (1024.0 - 0.3);
    s.xff(0x1020, {float(A), 0.0f, float(C), 0.0f, float(E), float(F)});
    s.xf(0x1026, {0});
    s.xf(0x1018, {0}).xf(0x1019, {0});
    // lighting channel 0: material from the vertex color, ambient register (76, 82, 87), light 0 at the title's position, clamped diffuse, spot attenuation flag
    s.xf(0x1009, {1}).xf(0x100A, {0x4C525700u});
    s.xf(0x100E, {(1u << 0) | (1u << 1) | (1u << 2) | (2u << 7) | (1u << 9) | (1u << 10)}).xf(0x1010, {1});
    std::vector<uint32_t> light(16, 0);
    light[3] = 0x6E7DFFFFu;
    const float lp[3] = {1715.85f, -1920.4f, 9662.79f}, la[3] = {1, 0, 0}, lk[3] = {1, 0, 0};
    for (int i = 0; i < 3; ++i) { std::memcpy(&light[10 + i], &lp[i], 4); std::memcpy(&light[4 + i], &la[i], 4); std::memcpy(&light[7 + i], &lk[i], 4); }
    s.xf(0x0600, light);
    s.xf(0x103F, {0});
    s.bp(0x00, 1u << 4);
    // vertex: pos idx8 (s16 xyz, shift 14), normal idx8 (f32), color0 idx8 (RGBA4444)
    s.cp(0x50, (2u << 9) | (2u << 11) | (2u << 13)).cp(0x60, 0);
    s.cp(0x70, 1u | (3u << 1) | (14u << 4) | (4u << 10) | (3u << 14) | (1u << 13));
    s.cp(0xA0, 0x1000).cp(0xB0, 6).cp(0xA1, 0x2000).cp(0xB1, 12).cp(0xA2, 0x3000).cp(0xB2, 2);
    s.drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) s.u8(i).u8(0).u8(0);
    r.feed(s);
    if (r.rec.draws.size() != 1) { check(false, "perspective object: one draw"); return; }
    const auto& v = r.rec.draws[0].v;
    check(r.core.stats().batchedDraws == 1, "the indexed draw runs on the 4-wide path");
    for (int i = 0; i < 3; ++i) {
        double p[3];
        for (int c = 0; c < 3; ++c) p[c] = pos[i][c] / 16384.0;
        double vp[3];
        for (int k = 0; k < 3; ++k) vp[k] = float(R[k][0]) * p[0] + float(R[k][1]) * p[1] + float(R[k][2]) * p[2] + float(T[k]);
        const double ex = float(A) * vp[0], ey = float(C) * vp[1], ez = float(E) * vp[2] + float(F), ew = -vp[2];
        check(std::fabs(v[i].pos[0] - ex) < 1e-3 * std::fabs(ex) + 1e-4 && std::fabs(v[i].pos[1] - ey) < 1e-3 * std::fabs(ey) + 1e-4 && std::fabs(v[i].pos[2] - ez) < 1e-5 && std::fabs(v[i].pos[3] - ew) < 1e-4,
              "perspective clip position (x', y', z' = E z + F, w' = -z) of an indexed s16 vertex");
        check(v[i].pos[3] > 80.0f && v[i].pos[3] < 105.0f && std::fabs(v[i].pos[0] / v[i].pos[3]) < 1.0f && std::fabs(v[i].pos[1] / v[i].pos[3]) < 1.0f && v[i].pos[2] / v[i].pos[3] < 0.0f && v[i].pos[2] / v[i].pos[3] > -1.0f,
              "the object lies inside the clip volume (-w <= x,y <= w, -w <= z <= 0)");
        // lighting: view-space normal N = R n, direction to the light L = normalize(lightpos - vp); N.L < 0 -> clamped to 0 -> ambient only
        double nv[3], L[3], len = 0, dot = 0;
        for (int k = 0; k < 3; ++k) nv[k] = R[k][0] * n[0] + R[k][1] * n[1] + R[k][2] * n[2];
        for (int k = 0; k < 3; ++k) { L[k] = double(lp[k]) - vp[k]; len += L[k] * L[k]; }
        len = std::sqrt(len);
        for (int k = 0; k < 3; ++k) dot += nv[k] * L[k] / len;
        check(dot < 0.0, "the title's light is behind an upward surface: N.L < 0 (hand calculation)");
        // colors: material 0x88 from the vertex, lacc = ambient only: (mat * (l + (l >> 7))) >> 8 = 40, 43, 46; alpha channel from the vertex = 0
        check(v[i].color[0][0] == 40 && v[i].color[0][1] == 43 && v[i].color[0][2] == 46 && v[i].color[0][3] == 0, "ambient-only lit color: 0x88 * (76, 82, 87) / 255 = (40, 43, 46), alpha 0");
    }
}
void testStreamHandling() {
    Rig r;
    // Commands split over feed() calls
    Stream s;
    s.cp(0x30, 0x1234).bp(0x20, 0x123456);
    r.core.feed(s.b.data(), 3);
    r.core.feed(s.b.data() + 3, s.b.size() - 3);
    check(r.core.cp().matIdxA == 0x1234 && r.core.bp(0x20) == 0x123456, "commands split across feed() calls");
    // BP mask applies to the next write only
    Stream m;
    m.bp(0xFE, 0x00FF00).bp(0x20, 0xAAAAAA).bp(0x20, 0x111111);
    r.feed(m);
    check(r.core.bp(0x20) == 0x111111, "BP mask resets after one write");
    Stream m2;
    m2.bp(0x21, 0xFFFFFF).bp(0xFE, 0x00FF00).bp(0x21, 0x000000);
    r.feed(m2);
    check(r.core.bp(0x21) == 0xFF00FF, "masked BP write keeps the bits outside the mask");
    // Indexed XF load: array C-style index through CP array 12 (pos matrices)
    r.mem.putf(0x5000, 3.0f); r.mem.putf(0x5004, 4.0f);
    Stream x;
    x.cp(0xAC, 0x5000).cp(0xBC, 8);
    x.u8(0x20).u32((1u << 16) | (1u << 12) | 0x0010);             // index 1, 2 words, to XF address 0x10
    r.mem.putf(0x5008, 7.0f); r.mem.putf(0x500C, 8.0f);
    r.feed(x);
    check(r.core.xf().mem[0x10] == 0x40E00000u && r.core.xf().mem[0x11] == 0x41000000u, "indexed XF load reads array base + stride * index");
    // Display list with a BP load; nested list
    r.mem.bytes[0x6000] = 0x61; r.mem.put32(0x6001, 0x22 << 24 | 0x000042);
    Stream dl;
    dl.u8(0x40).u32(0x80006000).u32(5);
    r.feed(dl);
    check(r.core.bp(0x22) == 0x000042, "display list executes its commands");
    // NOP padding and invalidate
    Stream n;
    n.u8(0).u8(0x48).u8(0);
    r.feed(n);
    // Frame boundary
    r.core.setRetrace(7);
    r.feed(n);
    check(!r.rec.frames.empty() && r.rec.frames.back() == 7, "backend receives the frame boundary");
}

void testFailures() {
    std::string msg;
    uint64_t off = 0;
    {
        Rig r;
        Stream s;
        s.u8(0x00).u8(0x00).u8(0x55);
        check(r.feedFails(s, &msg, &off) && off == 2, "unknown opcode stops at its stream offset");
    }
    {
        Rig r;
        Stream s;
        s.bp(0x6B, 0);
        check(r.feedFails(s, &msg), "undocumented BP register stops");
    }
    {
        Rig r;
        Stream s;
        s.cp(0x10, 0);
        check(r.feedFails(s, &msg), "unknown CP register stops");
    }
    {
        Rig r;
        Stream s = base2d();
        s.bp(0xF5, 1u << 2);
        s.cp(0x50, 1u << 9).cp(0x70, 3u << 1).drawHdr(0x90, 3);
        for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0);
        check(r.feedFails(s, &msg), "z-texture is rejected");
    }
    {
        Rig r;
        Stream s = base2d();
        s.bp(0x43, 4);
        s.cp(0x50, 1u << 9).cp(0x70, 3u << 1).drawHdr(0x90, 3);
        for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0);
        check(r.feedFails(s, &msg), "Y8 EFB format is rejected");
    }
    {
        Rig r;
        Stream s = base2d();
        s.xf(0x103F, {1}).xf(0x1040, {(1u << 4) | (5u << 7)});      // emboss texgen
        s.cp(0x50, 1u << 9).cp(0x60, 1u).cp(0x70, 3u << 1 | (1u << 21) | (4u << 22)).drawHdr(0x90, 3);
        for (int i = 0; i < 3; ++i) s.u16(uint16_t(i)).u16(0).f32(0).f32(0);
        check(r.feedFails(s, &msg), "emboss texgen is rejected");
    }
    {
        Rig r;
        Stream s = base2d();
        s.u8(0x40).u32(0x80700000).u32(16);                         // display list outside the test memory
        check(r.feedFails(s, &msg), "display list outside memory stops");
    }
}

void testRecorderText() {
    Rig r;
    Stream s = base2d();
    s.cp(0x50, 1u << 9).cp(0x70, 3u << 1).drawHdr(0x90, 3);
    for (int i = 0; i < 3; ++i) s.u16(uint16_t(i * 100)).u16(uint16_t(i * 10));
    r.feed(s);
    if (r.rec.draws.empty()) { check(false, "recorder: draw"); return; }
    // The text of one draw is deterministic and independent of pointers
    DrawCommand dc{0, 1, &r.rec.draws[0].state, Primitive::Triangles, r.rec.draws[0].v.data(), 3, r.rec.draws[0].idx.data(), 3};
    const std::string a = describeDraw(dc, 8), b = describeDraw(dc, 8);
    check(a == b && a.find("draw seq=0 state=1 triangles vertices=3 indices=3") == 0, "draw description header");
}

}  // namespace

int main() {
    testOrthoQuad();
    testPerspectiveDepthRange();
    testPrimitives();
    testVertexFormats();
    testTexGenAndLighting();
    testBlendAndTev();
    testFogConstants();
    testTextureFormats();
    testTexturePreload();
    testPreloadedMips();
    testEfbCopies();
    testBatchPathEqualsScalar();
    testPerspectiveObjectAndDarkLight();
    testStreamHandling();
    testFailures();
    testRecorderText();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("gx_core_tests: all checks passed\n");
    return 0;
}

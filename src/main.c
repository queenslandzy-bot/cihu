// PNG 3D Editor v3
// Mode Rakit : susun bentuk 3D (bidang, poligon, balok) dengan garis sketsa otomatis, simpan jadi .bin
// Mode Dunia : taruh rakitan .bin dari pustaka ke dunia
// Mode Main  : jalan-jalan di dunia dengan sudut pandang orang ketiga
// raylib 5.5 + raygui 4.0
#include "raylib.h"
#include "rlgl.h"
#define RAYGUI_IMPLEMENTATION
#include "raygui.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#endif

#define MAX_PARTS 128
#define UNDO_MAX 40
#define MAX_LIB 48
#define MAX_PROTO 48
#define MAX_INST 1024
#define MAX_EDGES 4096
#define BIN_MAGIC 0x42443350u
#define WORLD_MAGIC 0x42443357u
#define WORK_ID "kerja"
#define WORLD_ID "dunia"
#define LIB_KEY "png3d_lib2"
#define SCRIBBLE_ENABLED 0   /* 1 = coretan di dalam bidang menyala lagi */

enum { P_RECT = 0, P_NGON = 1, P_BOX = 2, P_CYL = 3 };
enum { MODE_RAKIT = 0, MODE_DUNIA = 1, MODE_MAIN = 2 };

/* semua anggota 4 byte -> tidak ada padding, aman disimpan langsung ke .bin */
typedef struct {
    int type;
    Vector3 pos;
    float rx, ry, rz;
    float w, h, d;
    int sides;
    float radius;
    int gray;
    unsigned edgeOff;   /* bit tepi yang dimatikan manual */
    float lineW;
    int scribble;       /* jumlah coretan */
    int seed;
    int outline;
} Part;

/* satu rakitan yang ditaruh di dunia */
typedef struct {
    char name[32];
    float x, y, z, ry, s;
    int proto;          /* indeks pustaka (diisi ulang saat dimuat) */
} Inst;

#define BIN_MAX (12 + MAX_PARTS * (int)sizeof(Part))
#define WORLD_BIN_MAX (12 + MAX_INST * (int)sizeof(Inst))
#define BLOB_MAX WORLD_BIN_MAX

typedef struct { int count; Part p[MAX_PARTS]; } Snap;
typedef struct { float *v; unsigned char *c; int n, cap; } Baked;

/* rakitan yang sudah jadi mesh di GPU, siap digambar berkali-kali */
typedef struct {
    char name[32];
    Mesh mesh[3];       /* tiga variasi goyangan garis */
    Mesh hull[3];       /* kulit hitam untuk garis siluet silinder/kerucut */
    int hasHull;
    int ok;
    float minx, maxx, miny, maxy, minz, maxz;
    float radius;
    Vector3 center;
} Proto;

static int mode = MODE_RAKIT;

static Part parts[MAX_PARTS];
static int partCount = 0, selected = -1, editEdge = 0, listScroll = 0, tab = 0, stepIdx = 2;
static bool bakeDirty = true;
static float camYaw = 0.6f, camPitch = 0.45f, camDist = 6.0f;
static Vector3 camTarget = { 0, 0.8f, 0 };
static bool dragging = false;
static Vector2 prevM;
static char status[96] = "Siap";
static RenderTexture2D rt;
static float rowH = 30;

static Baked bk;
static Baked *bkT = &bk;
static Baked bkHull;
static Baked *bkHT = &bkHull;
static unsigned joinMask[MAX_PARTS];

static Snap undoSt[UNDO_MAX], redoSt[UNDO_MAX], last;
static int undoN = 0, redoN = 0;
static bool dirty = false;
static double lastChange = 0;

static char libNames[MAX_LIB][32];
static int libCount = 0, libSel = 0, libScroll = 0;
static unsigned char binBuf[BIN_MAX];
static unsigned char tmpBuf[BLOB_MAX];
static unsigned char worldBuf[WORLD_BIN_MAX];

static Proto protos[MAX_PROTO];
static int protoCount = 0, protoSel = 0, protoScroll = 0;
static Inst insts[MAX_INST];
static int instCount = 0, instSel = -1;
static bool worldDirty = false;
static double worldChange = 0;

static Proto playerProto;
static bool playerOk = false;
static Material matDef;
static int wobbleFrame = 0, wobbleOn = 1;
static Vector3 pl = { 0, 0, 3 };
static float plYaw = 0, plBob = 0;
static float pcYaw = 0, pcPitch = 0.35f, pcDist = 5.0f;
static int joyId = -1, lookId = -1;
static Vector2 joyAnchor, joyPos, lookPrev;

#if defined(__EMSCRIPTEN__)
static char hexBuf[BLOB_MAX * 2 + 2];
#endif

/* ======================= jembatan JavaScript (web) ======================= */
#if defined(__EMSCRIPTEN__)
EM_JS(int, js_save, (const char *key, const char *val), {
    try { localStorage.setItem(UTF8ToString(key), UTF8ToString(val)); return 1; }
    catch (e) { return 0; }
});

EM_JS(int, js_load, (const char *key, char *out, int cap), {
    try {
        var v = localStorage.getItem(UTF8ToString(key));
        if (v === null) return -1;
        stringToUTF8(v, out, cap);
        return lengthBytesUTF8(v);
    } catch (e) { return -1; }
});

EM_JS(int, js_prompt, (const char *msg, const char *def, char *out, int cap), {
    var r = window.prompt(UTF8ToString(msg), UTF8ToString(def));
    if (r === null) return -1;
    stringToUTF8(r, out, cap);
    return lengthBytesUTF8(r);
});

EM_JS(void, js_download, (const char *name, const char *hex), {
    var h = UTF8ToString(hex), n = h.length >> 1, a = new Uint8Array(n);
    for (var i = 0; i < n; i++) a[i] = parseInt(h.substr(i * 2, 2), 16);
    var blob = new Blob([a], { type: 'application/octet-stream' });
    var el = document.createElement('a');
    el.href = URL.createObjectURL(blob);
    el.download = UTF8ToString(name);
    document.body.appendChild(el);
    el.click();
    document.body.removeChild(el);
});

EM_JS(int, js_win_w, (), { return Math.floor(window.innerWidth); });
EM_JS(int, js_win_h, (), { return Math.floor(window.innerHeight); });

static void HexEnc(const unsigned char *d, int n, char *out)
{
    static const char *H = "0123456789abcdef";
    for (int i = 0; i < n; i++) { out[2 * i] = H[d[i] >> 4]; out[2 * i + 1] = H[d[i] & 15]; }
    out[2 * n] = 0;
}

static int HexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int HexDec(const char *s, unsigned char *out, int cap)
{
    int n = 0;
    while (s[0] && s[1] && n < cap) {
        int a = HexVal(s[0]), b = HexVal(s[1]);
        if (a < 0 || b < 0) break;
        out[n++] = (unsigned char)((a << 4) | b);
        s += 2;
    }
    return n;
}
#endif

/* ======================= matematika kecil ======================= */
static Vector3 vadd(Vector3 a, Vector3 b) { return (Vector3){ a.x + b.x, a.y + b.y, a.z + b.z }; }
static Vector3 vsub(Vector3 a, Vector3 b) { return (Vector3){ a.x - b.x, a.y - b.y, a.z - b.z }; }
static Vector3 vmul(Vector3 a, float s) { return (Vector3){ a.x * s, a.y * s, a.z * s }; }
static float vdot(Vector3 a, Vector3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static Vector3 vcross(Vector3 a, Vector3 b) { return (Vector3){ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static float vlen(Vector3 a) { return sqrtf(vdot(a, a)); }
static Vector3 vnorm(Vector3 a) { float l = vlen(a); return l > 1e-6f ? vmul(a, 1.0f / l) : a; }

static unsigned Hash3(unsigned a, unsigned b, unsigned c)
{
    unsigned h = a * 374761393u + b * 668265263u + c * 2246822519u + 1013904223u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}
static float Rnd(unsigned a, unsigned b, unsigned c) { return (Hash3(a, b, c) & 0xFFFFFFu) / 16777216.0f; }

/* rotasi: Z, lalu X, lalu Y */
static Vector3 Rot(const Part *p, Vector3 v)
{
    float cz = cosf(p->rz * DEG2RAD), sz = sinf(p->rz * DEG2RAD);
    float x = v.x * cz - v.y * sz, y = v.x * sz + v.y * cz, z = v.z;
    float cx = cosf(p->rx * DEG2RAD), sx = sinf(p->rx * DEG2RAD);
    float y2 = y * cx - z * sx, z2 = y * sx + z * cx;
    y = y2; z = z2;
    float cy = cosf(p->ry * DEG2RAD), sy = sinf(p->ry * DEG2RAD);
    float x2 = x * cy + z * sy, z3 = -x * sy + z * cy;
    return (Vector3){ x2, y, z3 };
}
static Vector3 Xf(const Part *p, Vector3 v) { return vadd(Rot(p, v), p->pos); }

/* ======================= bentuk ======================= */
static int PartPoly(const Part *p, Vector2 *pts, int *grp)
{
    float hx = p->w * 0.5f, hy = p->h * 0.5f;
    int n = 0;
    if (p->type == P_NGON) {
        n = p->sides; if (n < 3) n = 3; if (n > 24) n = 24;
        float off = (n == 4) ? PI / 4 : PI / 2;
        for (int i = 0; i < n; i++) {
            float a = off + 2 * PI * i / n;
            pts[i] = (Vector2){ cosf(a) * hx, sinf(a) * hy };
            grp[i] = i;
        }
        return n;
    }
    float r = p->radius, rmax = fminf(hx, hy);
    if (r > rmax) r = rmax;
    if (r < 0.01f) {
        pts[0] = (Vector2){ -hx, -hy }; pts[1] = (Vector2){ hx, -hy };
        pts[2] = (Vector2){ hx, hy };   pts[3] = (Vector2){ -hx, hy };
        for (int i = 0; i < 4; i++) grp[i] = i;
        return 4;
    }
    float cxs[4] = { hx - r, hx - r, -(hx - r), -(hx - r) };
    float cys[4] = { -(hy - r), hy - r, hy - r, -(hy - r) };
    for (int c = 0; c < 4; c++)
        for (int k = 0; k < 5; k++) {
            float a = (-90.0f + c * 90.0f + k * 22.5f) * DEG2RAD;
            pts[n] = (Vector2){ cxs[c] + cosf(a) * r, cys[c] + sinf(a) * r };
            grp[n] = (k < 4) ? 2 * c : 2 * c + 1;
            n++;
        }
    return n;
}

static int PartGroups(const Part *p)
{
    if (p->type == P_BOX) return 12;
    if (p->type == P_CYL) return 2; /* 0 = lingkaran atas, 1 = lingkaran bawah */
    if (p->type == P_NGON) { int n = p->sides; if (n < 3) n = 3; if (n > 24) n = 24; return n; }
    return (p->radius < 0.01f) ? 4 : 8;
}

static Vector3 BoxCorner(const Part *p, int i)
{
    float hx = p->w * 0.5f, hy = p->h * 0.5f, hz = p->d * 0.5f;
    return (Vector3){ (i & 1) ? hx : -hx, (i & 2) ? hy : -hy, (i & 4) ? hz : -hz };
}

static const int BF[6][4] = { { 0, 1, 3, 2 }, { 4, 5, 7, 6 }, { 0, 2, 6, 4 }, { 1, 3, 7, 5 }, { 0, 1, 5, 4 }, { 2, 3, 7, 6 } };
static const Vector3 BN[6] = { { 0, 0, -1 }, { 0, 0, 1 }, { -1, 0, 0 }, { 1, 0, 0 }, { 0, -1, 0 }, { 0, 1, 0 } };
static const int BE[12][2] = { { 0, 1 }, { 1, 3 }, { 3, 2 }, { 2, 0 }, { 4, 5 }, { 5, 7 }, { 7, 6 }, { 6, 4 }, { 0, 4 }, { 1, 5 }, { 3, 7 }, { 2, 6 } };

static int BoxEdgeId(int a, int b)
{
    for (int e = 0; e < 12; e++)
        if ((BE[e][0] == a && BE[e][1] == b) || (BE[e][0] == b && BE[e][1] == a)) return e;
    return -1;
}

static void Sanitize(Part *p)
{
    if (p->type < 0 || p->type > 3) p->type = P_RECT;
    if (p->sides < 3) p->sides = 3;
    if (p->sides > 24) p->sides = 24;
    if (p->w < 0.05f) p->w = 0.05f;
    if (p->h < 0.05f) p->h = 0.05f;
    if (p->d < 0.05f) p->d = 0.05f;
    if (p->radius < 0) p->radius = 0;
    if (p->gray < 0) p->gray = 0;
    if (p->gray > 255) p->gray = 255;
    if (p->lineW < 0.005f) p->lineW = 0.005f;
    if (p->lineW > 0.3f) p->lineW = 0.3f;
    if (p->scribble < 0) p->scribble = 0;
    if (p->scribble > 40) p->scribble = 40;
}

/* ======================= bake: bentuk -> segitiga berwarna ======================= */
static void BkPush(Vector3 p, Color col)
{
    Baked *b = bkT;
    if (b->n + 1 > b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8192;
        b->v = (float *)realloc(b->v, (size_t)b->cap * 3 * sizeof(float));
        b->c = (unsigned char *)realloc(b->c, (size_t)b->cap * 3);
    }
    b->v[b->n * 3] = p.x; b->v[b->n * 3 + 1] = p.y; b->v[b->n * 3 + 2] = p.z;
    b->c[b->n * 3] = col.r; b->c[b->n * 3 + 1] = col.g; b->c[b->n * 3 + 2] = col.b;
    b->n++;
}

static void Tri(const Part *pt, Vector3 a, Vector3 b, Vector3 c, Color col)
{
    BkPush(Xf(pt, a), col); BkPush(Xf(pt, b), col); BkPush(Xf(pt, c), col);
}

static void HullPush(Vector3 p)
{
    Baked *b = bkHT;
    if (b->n + 1 > b->cap) {
        b->cap = b->cap ? b->cap * 2 : 4096;
        b->v = (float *)realloc(b->v, (size_t)b->cap * 3 * sizeof(float));
        b->c = (unsigned char *)realloc(b->c, (size_t)b->cap * 3);
    }
    b->v[b->n * 3] = p.x; b->v[b->n * 3 + 1] = p.y; b->v[b->n * 3 + 2] = p.z;
    b->c[b->n * 3] = 20; b->c[b->n * 3 + 1] = 20; b->c[b->n * 3 + 2] = 20;
    b->n++;
}

/* segitiga yang sisi depannya (berlawanan arah jarum jam) selalu menghadap 'out' */
static void TriOut(const Part *pt, Vector3 a, Vector3 b, Vector3 c, Vector3 out, Color col, int hull)
{
    Vector3 n = vcross(vsub(b, a), vsub(c, a));
    if (vdot(n, out) < 0) { Vector3 t = b; b = c; c = t; }
    Vector3 A = Xf(pt, a), B = Xf(pt, b), C = Xf(pt, c);
    if (hull) { HullPush(A); HullPush(B); HullPush(C); }
    else { BkPush(A, col); BkPush(B, col); BkPush(C, col); }
}

static void Ribbon(const Part *pt, const Vector3 *P, const float *W, int m, Vector3 wdir, Vector3 off, Color col)
{
    for (int i = 0; i + 1 < m; i++) {
        Vector3 a0 = vadd(vadd(P[i], vmul(wdir, W[i] * 0.5f)), off);
        Vector3 a1 = vadd(vsub(P[i], vmul(wdir, W[i] * 0.5f)), off);
        Vector3 b0 = vadd(vadd(P[i + 1], vmul(wdir, W[i + 1] * 0.5f)), off);
        Vector3 b1 = vadd(vsub(P[i + 1], vmul(wdir, W[i + 1] * 0.5f)), off);
        Tri(pt, a0, a1, b0, col);
        Tri(pt, a1, b1, b0, col);
    }
}

/* satu goresan pena: sedikit bergoyang, ujung menipis. sharp = coretan lancip di kedua ujung */
static void Stroke(const Part *pt, Vector3 A, Vector3 B, Vector3 nrm, int both, float lw, int sharp, unsigned seed, unsigned tag)
{
    Vector3 d = vsub(B, A);
    float len = vlen(d);
    if (len < 1e-3f) return;
    d = vmul(d, 1.0f / len);
    if (!sharp) { A = vsub(A, vmul(d, 0.015f)); B = vadd(B, vmul(d, 0.015f)); len += 0.03f; }
    Vector3 wdir = vnorm(vcross(nrm, d));
    int segs = (int)ceilf(len / 0.3f);
    if (segs < 4) segs = 4;
    if (segs > 24) segs = 24;
    Vector3 P[26]; float W[26];
    float amp = fminf(0.03f, len * 0.06f);
    for (int i = 0; i <= segs; i++) {
        float t = (float)i / segs;
        float wob = (i == 0 || i == segs) ? 0.0f : (Rnd(seed, tag, (unsigned)i) - 0.5f) * 2.0f * amp;
        P[i] = vadd(vadd(A, vmul(d, len * t)), vmul(wdir, wob));
        float f = sinf(3.14159265f * t);
        W[i] = lw * (sharp ? f : 0.45f + 0.55f * f);
        if (W[i] < 0.0015f) W[i] = 0.0015f;
    }
    Color black = { 20, 20, 20, 255 };
    Ribbon(pt, P, W, segs + 1, wdir, vmul(nrm, 0.006f), black);
    if (both) Ribbon(pt, P, W, segs + 1, wdir, vmul(nrm, -0.006f), black);
}

/* garis tepi + coretan untuk satu muka datar */
static void DecorFace(const Part *p, const Vector3 *poly, int n, const unsigned char *on, Vector3 nrm, int both, unsigned tag0)
{
    unsigned seed = (unsigned)p->seed;
    float lw = p->lineW;
    int enabled[32], ne = 0;
    for (int e = 0; e < n; e++)
        if (on[e]) {
            enabled[ne++] = e;
            Stroke(p, poly[e], poly[(e + 1) % n], nrm, both, lw, 0, seed, tag0 + (unsigned)e);
        }
    if (!SCRIBBLE_ENABLED || ne == 0 || p->scribble <= 0) return;
    Vector3 c = { 0, 0, 0 };
    for (int i = 0; i < n; i++) c = vadd(c, poly[i]);
    c = vmul(c, 1.0f / n);
    for (int k = 0; k < p->scribble; k++) {
        int e = enabled[Hash3(seed, tag0 + 100 + (unsigned)k, 7) % (unsigned)ne];
        Vector3 A = poly[e], B = poly[(e + 1) % n];
        Vector3 ed = vsub(B, A);
        float el = vlen(ed);
        if (el < 0.05f) continue;
        Vector3 ud = vmul(ed, 1.0f / el);
        Vector3 inw = vnorm(vcross(nrm, ud));
        if (vdot(inw, vsub(c, A)) < 0) inw = vmul(inw, -1.0f);
        float t = 0.1f + 0.8f * Rnd(seed, tag0 + 200 + (unsigned)k, 1);
        Vector3 Q = vadd(A, vmul(ud, el * t));
        float inset = 0.03f + 0.07f * Rnd(seed, tag0 + 300 + (unsigned)k, 2);
        Vector3 S = vadd(Q, vmul(inw, inset));
        float lean = (Rnd(seed, tag0 + 400 + (unsigned)k, 3) - 0.5f) * 1.2f;
        Vector3 dir = vnorm(vadd(vmul(inw, 0.8f), vmul(ud, lean)));
        float L = 0.08f + 0.16f * Rnd(seed, tag0 + 500 + (unsigned)k, 4);
        Vector3 E = vadd(S, vmul(dir, L));
        Stroke(p, S, E, nrm, both, lw * 0.8f, 1, seed, tag0 + 600 + (unsigned)k);
    }
}

static Color FillColor(const Part *p, float up)
{
    float s = 0.82f + 0.18f * up;
    float g = p->gray * s;
    if (g < 0) g = 0;
    if (g > 255) g = 255;
    return (Color){ (unsigned char)g, (unsigned char)g, (unsigned char)g, 255 };
}

static void BakePlane(const Part *p, int idx)
{
    Vector2 pts[32]; int grp[32];
    int n = PartPoly(p, pts, grp);
    Vector3 poly[32]; unsigned char on[32];
    for (int i = 0; i < n; i++) {
        poly[i] = (Vector3){ pts[i].x, pts[i].y, 0 };
        on[i] = (unsigned char)(p->outline && !((p->edgeOff >> grp[i]) & 1u) && !((joinMask[idx] >> i) & 1u));
    }
    Vector3 wn = Rot(p, (Vector3){ 0, 0, 1 });
    Color fill = FillColor(p, fabsf(wn.y));
    for (int i = 0; i < n; i++) Tri(p, (Vector3){ 0, 0, 0 }, poly[i], poly[(i + 1) % n], fill);
    DecorFace(p, poly, n, on, (Vector3){ 0, 0, 1 }, 1, 0);
}

static void BakeBox(const Part *p)
{
    Vector3 C[8];
    for (int i = 0; i < 8; i++) C[i] = BoxCorner(p, i);
    for (int f = 0; f < 6; f++) {
        Vector3 poly[4]; unsigned char on[4];
        for (int k = 0; k < 4; k++) poly[k] = C[BF[f][k]];
        for (int k = 0; k < 4; k++) {
            int e = BoxEdgeId(BF[f][k], BF[f][(k + 1) % 4]);
            on[k] = (unsigned char)(p->outline && e >= 0 && !((p->edgeOff >> e) & 1u));
        }
        Vector3 wn = Rot(p, BN[f]);
        Color fill = FillColor(p, fmaxf(0.0f, wn.y));
        Tri(p, poly[0], poly[1], poly[2], fill);
        Tri(p, poly[0], poly[2], poly[3], fill);
        DecorFace(p, poly, 4, on, BN[f], 0, 1000 + (unsigned)f * 50);
    }
}

/* garis lingkaran yang menyambung (bukan potongan-potongan), sedikit bergoyang */
static void RingRibbon(const Part *pt, const Vector3 *V, int n, Vector3 off, float lw, unsigned seed, unsigned tag)
{
    Color black = { 20, 20, 20, 255 };
    for (int i = 0; i < n; i++) {
        int i2 = (i + 1) % n;
        Vector3 r0 = vnorm((Vector3){ V[i].x, 0, V[i].z }), r1 = vnorm((Vector3){ V[i2].x, 0, V[i2].z });
        float w0 = lw * (0.75f + 0.5f * Rnd(seed, tag, (unsigned)i));
        float w1 = lw * (0.75f + 0.5f * Rnd(seed, tag, (unsigned)i2));
        Vector3 p0 = vadd(V[i], vmul(r0, (Rnd(seed, tag + 50, (unsigned)i) - 0.5f) * 0.02f));
        Vector3 p1 = vadd(V[i2], vmul(r1, (Rnd(seed, tag + 50, (unsigned)i2) - 0.5f) * 0.02f));
        Vector3 a0 = vadd(vadd(p0, vmul(r0, w0 * 0.5f)), off), a1 = vadd(vsub(p0, vmul(r0, w0 * 0.5f)), off);
        Vector3 b0 = vadd(vadd(p1, vmul(r1, w1 * 0.5f)), off), b1 = vadd(vsub(p1, vmul(r1, w1 * 0.5f)), off);
        Tri(pt, a0, a1, b0, black);
        Tri(pt, a1, b1, b0, black);
    }
}

/* silinder / kerucut: sumbu tegak (Y). radius = rasio lingkaran atas (1 = silinder, 0 = kerucut) */
static void BakeCyl(const Part *p)
{
    int n = p->sides;
    if (n < 3) n = 3;
    if (n > 24) n = 24;
    float tr = p->radius;
    if (tr < 0) tr = 0;
    if (tr > 1) tr = 1;
    float rbx = p->w * 0.5f, rbz = p->d * 0.5f, rtx = rbx * tr, rtz = rbz * tr;
    float y0 = -p->h * 0.5f, y1 = p->h * 0.5f;
    Vector3 B[25], T[25];
    for (int i = 0; i <= n; i++) {
        float a = 2.0f * PI * (float)(i % n) / n;
        B[i] = (Vector3){ cosf(a) * rbx, y0, sinf(a) * rbz };
        T[i] = (Vector3){ cosf(a) * rtx, y1, sinf(a) * rtz };
    }
    Vector3 L = vnorm((Vector3){ 0.35f, 0.8f, 0.5f });
    float slope = ((rbx - rtx) + (rbz - rtz)) * 0.5f;
    for (int i = 0; i < n; i++) {
        float am = 2.0f * PI * ((float)i + 0.5f) / n;
        Vector3 nr = vnorm((Vector3){ cosf(am) * p->h, slope, sinf(am) * p->h });
        float lit = fmaxf(0.0f, vdot(Rot(p, nr), L));
        float g = p->gray * (0.80f + 0.20f * lit);
        if (g > 255) g = 255;
        Color col = { (unsigned char)g, (unsigned char)g, (unsigned char)g, 255 };
        TriOut(p, B[i], B[i + 1], T[i + 1], nr, col, 0);
        TriOut(p, B[i], T[i + 1], T[i], nr, col, 0);
    }
    Color capTop = FillColor(p, 1.0f), capBot = FillColor(p, 0.0f);
    int hasTop = tr > 0.02f;
    if (hasTop) for (int i = 0; i < n; i++) TriOut(p, (Vector3){ 0, y1, 0 }, T[i], T[i + 1], (Vector3){ 0, 1, 0 }, capTop, 0);
    for (int i = 0; i < n; i++) TriOut(p, (Vector3){ 0, y0, 0 }, B[i], B[i + 1], (Vector3){ 0, -1, 0 }, capBot, 0);
    if (!p->outline) return;

    unsigned seed = (unsigned)p->seed;
    float lw = p->lineW;
    /* garis lingkaran atas dan bawah */
    if (hasTop && !((p->edgeOff >> 0) & 1u)) {
        RingRibbon(p, T, n, (Vector3){ 0, 0.006f, 0 }, lw, seed, 3000);
        RingRibbon(p, T, n, (Vector3){ 0, -0.006f, 0 }, lw, seed, 3000);
    }
    if (!((p->edgeOff >> 1) & 1u)) {
        RingRibbon(p, B, n, (Vector3){ 0, 0.006f, 0 }, lw, seed, 3100);
        RingRibbon(p, B, n, (Vector3){ 0, -0.006f, 0 }, lw, seed, 3100);
    }
    /* garis siluet: silinder yang sedikit lebih besar, digambar hitam hanya sisi belakangnya,
       jadi garis hitamnya selalu mengikuti kamera dari sudut mana pun */
    float t = lw * 0.9f;
    float hy0 = y0 - t, hy1 = y1 + t;
    Vector3 HB[25], HT[25];
    for (int i = 0; i <= n; i++) {
        int k = i % n;
        float a = 2.0f * PI * (float)k / n;
        float jb = 0.6f + 0.8f * Rnd(seed, 4000, (unsigned)k);
        float jt = 0.6f + 0.8f * Rnd(seed, 4100, (unsigned)k);
        HB[i] = (Vector3){ cosf(a) * (rbx + t * jb), hy0, sinf(a) * (rbz + t * jb) };
        HT[i] = (Vector3){ cosf(a) * (rtx + t * jt), hy1, sinf(a) * (rtz + t * jt) };
    }
    Color unused = { 0, 0, 0, 255 };
    for (int i = 0; i < n; i++) {
        float am = 2.0f * PI * ((float)i + 0.5f) / n;
        Vector3 nr = vnorm((Vector3){ cosf(am) * p->h, slope, sinf(am) * p->h });
        TriOut(p, HB[i], HB[i + 1], HT[i + 1], nr, unused, 1);
        TriOut(p, HB[i], HT[i + 1], HT[i], nr, unused, 1);
        TriOut(p, (Vector3){ 0, hy1, 0 }, HT[i], HT[i + 1], (Vector3){ 0, 1, 0 }, unused, 1);
        TriOut(p, (Vector3){ 0, hy0, 0 }, HB[i], HB[i + 1], (Vector3){ 0, -1, 0 }, unused, 1);
    }
}

/* tepi dua bidang datar yang menempel dan sebidang -> tidak digaris */
typedef struct { Vector3 a, b, n; int part, edge; } EdgeRec;
static EdgeRec edgeRecs[MAX_EDGES];

static int Near(Vector3 a, Vector3 b) { Vector3 d = vsub(a, b); return vdot(d, d) < 0.0004f; }

static void ComputeJoins(const Part *arr, int cnt)
{
    memset(joinMask, 0, sizeof joinMask);
    int ne = 0;
    for (int i = 0; i < cnt; i++) {
        const Part *p = &arr[i];
        if (p->type == P_BOX || p->type == P_CYL) continue;
        Vector2 pts[32]; int grp[32];
        int n = PartPoly(p, pts, grp);
        Vector3 nw = Rot(p, (Vector3){ 0, 0, 1 });
        for (int e = 0; e < n && ne < MAX_EDGES; e++) {
            Vector2 a2 = pts[e], b2 = pts[(e + 1) % n];
            edgeRecs[ne].a = Xf(p, (Vector3){ a2.x, a2.y, 0 });
            edgeRecs[ne].b = Xf(p, (Vector3){ b2.x, b2.y, 0 });
            edgeRecs[ne].n = nw;
            edgeRecs[ne].part = i;
            edgeRecs[ne].edge = e;
            ne++;
        }
    }
    for (int i = 0; i < ne; i++)
        for (int j = i + 1; j < ne; j++) {
            if (edgeRecs[i].part == edgeRecs[j].part) continue;
            if (fabsf(vdot(edgeRecs[i].n, edgeRecs[j].n)) < 0.98f) continue;
            int same = (Near(edgeRecs[i].a, edgeRecs[j].a) && Near(edgeRecs[i].b, edgeRecs[j].b)) ||
                       (Near(edgeRecs[i].a, edgeRecs[j].b) && Near(edgeRecs[i].b, edgeRecs[j].a));
            if (same) {
                joinMask[edgeRecs[i].part] |= 1u << edgeRecs[i].edge;
                joinMask[edgeRecs[j].part] |= 1u << edgeRecs[j].edge;
            }
        }
}

/* bake sekumpulan bagian ke buffer tujuan */
static void BakeParts(const Part *arr, int cnt, Baked *out, Baked *hullOut)
{
    bkT = out;
    bkHT = hullOut;
    out->n = 0;
    hullOut->n = 0;
    ComputeJoins(arr, cnt);
    for (int i = 0; i < cnt; i++) {
        if (arr[i].type == P_BOX) BakeBox(&arr[i]);
        else if (arr[i].type == P_CYL) BakeCyl(&arr[i]);
        else BakePlane(&arr[i], i);
    }
    bkT = &bk;
    bkHT = &bkHull;
}

static void RebakeAll(void)
{
    BakeParts(parts, partCount, &bk, &bkHull);
    bakeDirty = false;
}

static void DrawBaked(void)
{
    rlBegin(RL_TRIANGLES);
    for (int i = 0; i < bk.n; i++) {
        rlColor4ub(bk.c[i * 3], bk.c[i * 3 + 1], bk.c[i * 3 + 2], 255);
        rlVertex3f(bk.v[i * 3], bk.v[i * 3 + 1], bk.v[i * 3 + 2]);
    }
    rlEnd();
}

/* kulit hitam silinder/kerucut: hanya sisi belakang yang digambar */
static void DrawHullBaked(void)
{
    if (bkHull.n < 3) return;
    rlSetCullFace(RL_CULL_FACE_FRONT);
    rlEnableBackfaceCulling();
    rlBegin(RL_TRIANGLES);
    rlColor4ub(20, 20, 20, 255);
    for (int i = 0; i < bkHull.n; i++) rlVertex3f(bkHull.v[i * 3], bkHull.v[i * 3 + 1], bkHull.v[i * 3 + 2]);
    rlEnd();
    rlDrawRenderBatchActive();
    rlSetCullFace(RL_CULL_FACE_BACK);
    rlDisableBackfaceCulling();
}

/* kerangka bagian terpilih (oranye), tepi yang sedang diedit (magenta) */
static void DrawSel(const Part *p)
{
    Color sel = ORANGE, ed = MAGENTA;
    if (p->type == P_CYL) {
        int n = p->sides;
        if (n < 3) n = 3;
        if (n > 24) n = 24;
        float tr = p->radius;
        if (tr < 0) tr = 0;
        if (tr > 1) tr = 1;
        float rbx = p->w * 0.5f, rbz = p->d * 0.5f, rtx = rbx * tr, rtz = rbz * tr;
        float y0 = -p->h * 0.5f, y1 = p->h * 0.5f;
        for (int i = 0; i < n; i++) {
            float a0 = 2.0f * PI * i / n, a1 = 2.0f * PI * (i + 1) / n;
            Vector3 b0 = { cosf(a0) * rbx, y0, sinf(a0) * rbz }, b1 = { cosf(a1) * rbx, y0, sinf(a1) * rbz };
            Vector3 t0 = { cosf(a0) * rtx, y1, sinf(a0) * rtz }, t1 = { cosf(a1) * rtx, y1, sinf(a1) * rtz };
            DrawLine3D(Xf(p, t0), Xf(p, t1), editEdge == 0 ? ed : sel);
            DrawLine3D(Xf(p, b0), Xf(p, b1), editEdge == 1 ? ed : sel);
            if (i % 4 == 0) DrawLine3D(Xf(p, b0), Xf(p, t0), sel);
        }
        return;
    }
    if (p->type == P_BOX) {
        for (int e = 0; e < 12; e++)
            DrawLine3D(Xf(p, BoxCorner(p, BE[e][0])), Xf(p, BoxCorner(p, BE[e][1])), e == editEdge ? ed : sel);
    } else {
        Vector2 pts[32]; int grp[32];
        int n = PartPoly(p, pts, grp);
        for (int e = 0; e < n; e++) {
            Vector2 a = pts[e], b = pts[(e + 1) % n];
            DrawLine3D(Xf(p, (Vector3){ a.x, a.y, 0 }), Xf(p, (Vector3){ b.x, b.y, 0 }), grp[e] == editEdge ? ed : sel);
        }
    }
}

/* ======================= bagian: tambah / hapus ======================= */
static void AddPart(int type)
{
    if (partCount >= MAX_PARTS) { snprintf(status, sizeof status, "Penuh (%d bagian)", MAX_PARTS); return; }
    Part p = { 0 };
    p.type = type;
    p.w = 1; p.h = 1; p.d = 1;
    p.sides = (type == P_NGON) ? 6 : (type == P_CYL ? 16 : 4);
    if (type == P_CYL) { p.h = 1.5f; p.radius = 1.0f; }
    p.gray = 250;
    p.lineW = 0.035f;
    p.scribble = 0;
    p.seed = GetRandomValue(1, 99999);
    p.outline = 1;
    p.pos = (Vector3){ 0, p.h * 0.5f, 0 };
    parts[partCount] = p;
    selected = partCount++;
    editEdge = 0;
}

static void AddCone(void)
{
    int before = partCount;
    AddPart(P_CYL);
    if (partCount > before) parts[selected].radius = 0.0f;
}

static void DuplicateSelected(void)
{
    if (selected < 0 || partCount >= MAX_PARTS) return;
    Part p = parts[selected];
    p.pos.x += 0.3f;
    p.seed = GetRandomValue(1, 99999);
    parts[partCount] = p;
    selected = partCount++;
}

static void DeleteSelected(void)
{
    if (selected < 0) return;
    for (int i = selected; i < partCount - 1; i++) parts[i] = parts[i + 1];
    partCount--;
    if (selected >= partCount) selected = partCount - 1;
}

/* ======================= simpan / muat (.bin) ======================= */
static int Serialize(void)
{
    unsigned hdr[3] = { BIN_MAGIC, 1u, (unsigned)partCount };
    memcpy(binBuf, hdr, 12);
    memcpy(binBuf + 12, parts, (size_t)partCount * sizeof(Part));
    return 12 + partCount * (int)sizeof(Part);
}

static bool ParseBin(const unsigned char *d, int len, Part *out, int *outCount)
{
    if (len < 12) return false;
    unsigned hdr[3];
    memcpy(hdr, d, 12);
    if (hdr[0] != BIN_MAGIC || hdr[1] != 1u || hdr[2] > MAX_PARTS) return false;
    if (len < 12 + (int)(hdr[2] * sizeof(Part))) return false;
    int n = (int)hdr[2];
    memcpy(out, d + 12, (size_t)n * sizeof(Part));
    for (int i = 0; i < n; i++) Sanitize(&out[i]);
    *outCount = n;
    return true;
}

static bool Deserialize(const unsigned char *d, int len)
{
    int n = 0;
    if (!ParseBin(d, len, parts, &n)) return false;
    partCount = n;
    selected = -1;
    bakeDirty = true;
    return true;
}

static bool BlobSave(const char *id, const unsigned char *d, int len)
{
#if defined(__EMSCRIPTEN__)
    HexEnc(d, len, hexBuf);
    return js_save(TextFormat("png3d_bin_%s", id), hexBuf) != 0;
#else
    return SaveFileData(TextFormat("%s.bin", id), (void *)d, len);
#endif
}

static int BlobLoad(const char *id, unsigned char *out, int cap)
{
#if defined(__EMSCRIPTEN__)
    int n = js_load(TextFormat("png3d_bin_%s", id), hexBuf, (int)sizeof hexBuf);
    if (n < 0) return -1;
    hexBuf[sizeof hexBuf - 1] = 0;
    return HexDec(hexBuf, out, cap);
#else
    int n = 0;
    unsigned char *f = LoadFileData(TextFormat("%s.bin", id), &n);
    if (!f) return -1;
    if (n > cap) n = cap;
    memcpy(out, f, (size_t)n);
    UnloadFileData(f);
    return n;
#endif
}

static void SaveWork(bool quiet)
{
    int len = Serialize();
    bool ok = BlobSave(WORK_ID, binBuf, len);
    if (ok) snprintf(status, sizeof status, quiet ? "Tersimpan otomatis" : "Tersimpan");
    else snprintf(status, sizeof status, "Gagal simpan");
}

static void LoadWork(void)
{
    int n = BlobLoad(WORK_ID, tmpBuf, BIN_MAX);
    if (n > 0 && Deserialize(tmpBuf, n)) snprintf(status, sizeof status, "Dimuat: %d bagian", partCount);
}

static int IsReserved(const char *name)
{
    return strcmp(name, WORK_ID) == 0 || strcmp(name, WORLD_ID) == 0;
}

static void CleanName(const char *in, char *out, int cap)
{
    int n = 0;
    for (; *in && n < cap - 1; in++) {
        char c = *in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') out[n++] = c;
        else if (c == ' ') out[n++] = '_';
    }
    out[n] = 0;
    if (n == 0) strcpy(out, "rakitan");
    if (IsReserved(out)) strcpy(out, "rakitan_baru");
}

/* ---- pustaka rakitan ---- */
static void LibRefresh(void)
{
    libCount = 0;
#if defined(__EMSCRIPTEN__)
    static char idx[MAX_LIB * 34 + 2];
    int n = js_load(LIB_KEY, idx, (int)sizeof idx);
    if (n > 0) {
        idx[sizeof idx - 1] = 0;
        char *s = idx;
        while (*s && libCount < MAX_LIB) {
            char *nl = strchr(s, '\n');
            if (nl) *nl = 0;
            if (*s) { strncpy(libNames[libCount], s, 31); libNames[libCount][31] = 0; libCount++; }
            if (!nl) break;
            s = nl + 1;
        }
    }
#else
    FilePathList fl = LoadDirectoryFilesEx(".", ".bin", false);
    for (unsigned i = 0; i < fl.count && libCount < MAX_LIB; i++) {
        const char *nm = GetFileNameWithoutExt(fl.paths[i]);
        if (IsReserved(nm)) continue;
        strncpy(libNames[libCount], nm, 31);
        libNames[libCount][31] = 0;
        libCount++;
    }
    UnloadDirectoryFiles(fl);
#endif
    if (libSel >= libCount) libSel = libCount - 1;
    if (libSel < 0) libSel = 0;
}

#if defined(__EMSCRIPTEN__)
static void LibWriteIndex(void)
{
    static char idx[MAX_LIB * 34 + 2];
    idx[0] = 0;
    for (int i = 0; i < libCount; i++) { strcat(idx, libNames[i]); strcat(idx, "\n"); }
    js_save(LIB_KEY, idx);
}
#endif

static void LibSaveAs(const char *rawName)
{
    char name[32];
    CleanName(rawName, name, (int)sizeof name);
    int len = Serialize();
    if (!BlobSave(name, binBuf, len)) { snprintf(status, sizeof status, "Gagal simpan %s", name); return; }
#if defined(__EMSCRIPTEN__)
    int found = 0;
    for (int i = 0; i < libCount; i++) if (strcmp(libNames[i], name) == 0) found = 1;
    if (!found && libCount < MAX_LIB) { strcpy(libNames[libCount++], name); LibWriteIndex(); }
#endif
    LibRefresh();
    for (int i = 0; i < libCount; i++) if (strcmp(libNames[i], name) == 0) libSel = i;
    snprintf(status, sizeof status, "Disimpan: %s.bin (%d bagian)", name, partCount);
}

static void LibSavePrompt(void)
{
#if defined(__EMSCRIPTEN__)
    char nm[48];
    int n = js_prompt("Nama rakitan (huruf/angka, tanpa spasi):", "kursi", nm, (int)sizeof nm);
    if (n < 0) return;
    LibSaveAs(nm);
#else
    LibSaveAs(TextFormat("rakitan%d", libCount + 1));
#endif
}

static void LibOpenSel(void)
{
    if (libCount == 0) { snprintf(status, sizeof status, "Pustaka masih kosong"); return; }
    int n = BlobLoad(libNames[libSel], tmpBuf, BIN_MAX);
    if (n > 0 && Deserialize(tmpBuf, n)) snprintf(status, sizeof status, "Dibuka: %s", libNames[libSel]);
    else snprintf(status, sizeof status, "Gagal membuka %s", libNames[libSel]);
}

static void LibExportSel(void)
{
    if (libCount == 0) { snprintf(status, sizeof status, "Pustaka masih kosong"); return; }
#if defined(__EMSCRIPTEN__)
    int n = BlobLoad(libNames[libSel], tmpBuf, BIN_MAX);
    if (n <= 0) { snprintf(status, sizeof status, "Gagal ekspor"); return; }
    HexEnc(tmpBuf, n, hexBuf);
    js_download(TextFormat("%s.bin", libNames[libSel]), hexBuf);
    snprintf(status, sizeof status, "Mengunduh %s.bin", libNames[libSel]);
#else
    snprintf(status, sizeof status, "Berkas: %s.bin (di folder game)", libNames[libSel]);
#endif
}

/* ======================= rakitan jadi mesh GPU ======================= */
static Mesh MeshFromBaked(const Baked *t, float *mn, float *mx)
{
    int n = t->n - t->n % 3;
    Mesh m = { 0 };
    m.vertexCount = n;
    m.triangleCount = n / 3;
    m.vertices = (float *)MemAlloc((unsigned)n * 3 * sizeof(float));
    m.colors = (unsigned char *)MemAlloc((unsigned)n * 4);
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 3; k++) {
            float v = t->v[i * 3 + k];
            m.vertices[i * 3 + k] = v;
            if (mn && v < mn[k]) mn[k] = v;
            if (mx && v > mx[k]) mx[k] = v;
            m.colors[i * 4 + k] = t->c[i * 3 + k];
        }
        m.colors[i * 4 + 3] = 255;
    }
    UploadMesh(&m, false);
    return m;
}

static void MakeProto(Proto *pr, const char *name, const Part *arr, int cnt)
{
    memset(pr, 0, sizeof *pr);
    strncpy(pr->name, name, 31);
    static Part varParts[MAX_PARTS];
    for (int var = 0; var < 3; var++) {
        /* tiga variasi: benih garis digeser supaya goyangannya berbeda */
        for (int i = 0; i < cnt; i++) { varParts[i] = arr[i]; varParts[i].seed += var * 7919; }
        Baked tmp = { 0 }, th = { 0 };
        BakeParts(varParts, cnt, &tmp, &th);
        if (tmp.n < 3) {
            free(tmp.v); free(tmp.c); free(th.v); free(th.c);
            for (int k = 0; k < var; k++) {
                UnloadMesh(pr->mesh[k]);
                if (pr->hasHull) UnloadMesh(pr->hull[k]);
            }
            pr->ok = 0;
            pr->hasHull = 0;
            return;
        }
        float mn[3] = { 1e9f, 1e9f, 1e9f }, mx[3] = { -1e9f, -1e9f, -1e9f };
        pr->mesh[var] = MeshFromBaked(&tmp, mn, mx);
        if (th.n >= 3) { pr->hull[var] = MeshFromBaked(&th, NULL, NULL); pr->hasHull = 1; }
        if (var == 0) {
            pr->minx = mn[0]; pr->maxx = mx[0];
            pr->miny = mn[1]; pr->maxy = mx[1];
            pr->minz = mn[2]; pr->maxz = mx[2];
            pr->center = (Vector3){ (mn[0] + mx[0]) * 0.5f, (mn[1] + mx[1]) * 0.5f, (mn[2] + mx[2]) * 0.5f };
            float ex = (mx[0] - mn[0]) * 0.5f, ey = (mx[1] - mn[1]) * 0.5f, ez = (mx[2] - mn[2]) * 0.5f;
            pr->radius = sqrtf(ex * ex + ey * ey + ez * ez);
        }
        free(tmp.v); free(tmp.c); free(th.v); free(th.c);
    }
    pr->ok = 1;
}

static int FindProto(const char *name)
{
    for (int i = 0; i < protoCount; i++) if (strcmp(protos[i].name, name) == 0) return i;
    return -1;
}

static void ResolveInsts(void)
{
    for (int i = 0; i < instCount; i++) insts[i].proto = FindProto(insts[i].name);
}

static void ReloadProtos(void)
{
    for (int i = 0; i < protoCount; i++) if (protos[i].ok) for (int k = 0; k < 3; k++) { UnloadMesh(protos[i].mesh[k]); if (protos[i].hasHull) UnloadMesh(protos[i].hull[k]); }
    protoCount = 0;
    static Part tmpParts[MAX_PARTS];
    for (int i = 0; i < libCount && protoCount < MAX_PROTO; i++) {
        int n = BlobLoad(libNames[i], tmpBuf, BIN_MAX);
        int cnt = 0;
        if (n > 0 && ParseBin(tmpBuf, n, tmpParts, &cnt)) {
            MakeProto(&protos[protoCount], libNames[i], tmpParts, cnt);
            if (protos[protoCount].ok) protoCount++;
        }
    }
    if (protoSel >= protoCount) protoSel = protoCount - 1;
    if (protoSel < 0) protoSel = 0;
    ResolveInsts();
}

static Part MkBox(float x, float y, float z, float w, float h, float d, int gray, int seed)
{
    Part p = { 0 };
    p.type = P_BOX;
    p.pos = (Vector3){ x, y, z };
    p.w = w; p.h = h; p.d = d;
    p.sides = 4;
    p.gray = gray;
    p.lineW = 0.03f;
    p.scribble = 0;
    p.seed = seed;
    p.outline = 1;
    return p;
}

static void MakePlayer(void)
{
    Part a[8];
    a[0] = MkBox(0, 0.85f, 0, 0.5f, 0.7f, 0.28f, 235, 11);      /* badan */
    a[1] = MkBox(0, 1.45f, 0, 0.38f, 0.38f, 0.34f, 255, 12);    /* kepala */
    a[2] = MkBox(0, 1.42f, 0.2f, 0.08f, 0.08f, 0.1f, 255, 13);  /* hidung (depan) */
    a[3] = MkBox(-0.13f, 0.25f, 0, 0.2f, 0.5f, 0.22f, 220, 14); /* kaki */
    a[4] = MkBox(0.13f, 0.25f, 0, 0.2f, 0.5f, 0.22f, 220, 15);
    a[5] = MkBox(-0.36f, 0.85f, 0, 0.14f, 0.6f, 0.16f, 245, 16); /* lengan */
    a[6] = MkBox(0.36f, 0.85f, 0, 0.14f, 0.6f, 0.16f, 245, 17);
    MakeProto(&playerProto, "pemain", a, 7);
    playerOk = playerProto.ok != 0;
}

static Matrix MakeM(float x, float y, float z, float yawRad, float s)
{
    float c = cosf(yawRad) * s, sn = sinf(yawRad) * s;
    Matrix m = { 0 };
    m.m0 = c;   m.m1 = 0; m.m2 = -sn; m.m3 = 0;
    m.m4 = 0;   m.m5 = s; m.m6 = 0;   m.m7 = 0;
    m.m8 = sn;  m.m9 = 0; m.m10 = c;  m.m11 = 0;
    m.m12 = x;  m.m13 = y; m.m14 = z; m.m15 = 1;
    return m;
}

static void DrawProto(const Proto *pr, float x, float y, float z, float yawRad, float s)
{
    DrawMesh(pr->mesh[wobbleFrame], matDef, MakeM(x, y, z, yawRad, s));
}

static void DrawProtoHull(const Proto *pr, float x, float y, float z, float yawRad, float s)
{
    if (pr->hasHull) DrawMesh(pr->hull[wobbleFrame], matDef, MakeM(x, y, z, yawRad, s));
}

static void DrawInstancesNear(Vector3 center, float maxd)
{
    for (int i = 0; i < instCount; i++) {
        const Inst *in = &insts[i];
        if (in->proto < 0) continue;
        float dx = in->x - center.x, dz = in->z - center.z;
        if (dx * dx + dz * dz > maxd * maxd) continue;
        DrawProto(&protos[in->proto], in->x, in->y, in->z, in->ry * DEG2RAD, in->s);
    }
    /* putaran kedua: kulit hitam silinder/kerucut, hanya sisi belakang */
    rlSetCullFace(RL_CULL_FACE_FRONT);
    rlEnableBackfaceCulling();
    for (int i = 0; i < instCount; i++) {
        const Inst *in = &insts[i];
        if (in->proto < 0) continue;
        float dx = in->x - center.x, dz = in->z - center.z;
        if (dx * dx + dz * dz > maxd * maxd) continue;
        DrawProtoHull(&protos[in->proto], in->x, in->y, in->z, in->ry * DEG2RAD, in->s);
    }
    rlSetCullFace(RL_CULL_FACE_BACK);
    rlDisableBackfaceCulling();
}

static void DrawInstBox(const Inst *in)
{
    if (in->proto < 0) return;
    const Proto *pr = &protos[in->proto];
    float a = in->ry * DEG2RAD, c = cosf(a), s = sinf(a);
    Vector3 w[8];
    for (int i = 0; i < 8; i++) {
        float lx = (i & 1) ? pr->maxx : pr->minx;
        float ly = (i & 2) ? pr->maxy : pr->miny;
        float lz = (i & 4) ? pr->maxz : pr->minz;
        w[i] = (Vector3){ in->x + (lx * c + lz * s) * in->s, in->y + ly * in->s, in->z + (-lx * s + lz * c) * in->s };
    }
    for (int e = 0; e < 12; e++) DrawLine3D(w[BE[e][0]], w[BE[e][1]], ORANGE);
}

/* ======================= dunia ======================= */
static void PlaceInst(void)
{
    if (protoCount == 0) { snprintf(status, sizeof status, "Simpan rakitan dulu di mode Rakit"); return; }
    if (instCount >= MAX_INST) { snprintf(status, sizeof status, "Dunia penuh (%d)", MAX_INST); return; }
    Inst in = { 0 };
    strncpy(in.name, protos[protoSel].name, 31);
    in.x = roundf(camTarget.x * 2.0f) / 2.0f;
    in.z = roundf(camTarget.z * 2.0f) / 2.0f;
    in.y = 0; in.ry = 0; in.s = 1.0f;
    in.proto = protoSel;
    insts[instCount] = in;
    instSel = instCount++;
    worldDirty = true; worldChange = GetTime();
}

static void DuplicateInst(void)
{
    if (instSel < 0 || instSel >= instCount || instCount >= MAX_INST) return;
    Inst in = insts[instSel];
    in.x += 1.0f;
    insts[instCount] = in;
    instSel = instCount++;
    worldDirty = true; worldChange = GetTime();
}

static void DeleteInst(void)
{
    if (instSel < 0 || instSel >= instCount) return;
    for (int i = instSel; i < instCount - 1; i++) insts[i] = insts[i + 1];
    instCount--;
    if (instSel >= instCount) instSel = instCount - 1;
    worldDirty = true; worldChange = GetTime();
}

static void SaveWorld(bool quiet)
{
    unsigned hdr[3] = { WORLD_MAGIC, 1u, (unsigned)instCount };
    memcpy(worldBuf, hdr, 12);
    memcpy(worldBuf + 12, insts, (size_t)instCount * sizeof(Inst));
    bool ok = BlobSave(WORLD_ID, worldBuf, 12 + instCount * (int)sizeof(Inst));
    if (ok) snprintf(status, sizeof status, quiet ? "Dunia tersimpan otomatis" : "Dunia tersimpan");
    else snprintf(status, sizeof status, "Gagal simpan dunia");
}

static void LoadWorld(bool quiet)
{
    int n = BlobLoad(WORLD_ID, tmpBuf, BLOB_MAX);
    if (n < 12) { if (!quiet) snprintf(status, sizeof status, "Belum ada dunia tersimpan"); return; }
    unsigned hdr[3];
    memcpy(hdr, tmpBuf, 12);
    if (hdr[0] != WORLD_MAGIC || hdr[1] != 1u || hdr[2] > MAX_INST) return;
    if (n < 12 + (int)(hdr[2] * sizeof(Inst))) return;
    instCount = (int)hdr[2];
    memcpy(insts, tmpBuf + 12, (size_t)instCount * sizeof(Inst));
    for (int i = 0; i < instCount; i++) {
        insts[i].name[31] = 0;
        if (insts[i].s < 0.1f) insts[i].s = 0.1f;
    }
    instSel = -1;
    ResolveInsts();
    snprintf(status, sizeof status, "Dunia dimuat: %d objek", instCount);
}

/* ketuk objek di viewport: sinar dari kamera vs bola pembatas tiap objek */
static int PickInstance(Vector2 m, Rectangle vp, Vector3 pos, Vector3 target)
{
    Vector3 f = vnorm(vsub(target, pos));
    Vector3 right = vnorm(vcross(f, (Vector3){ 0, 1, 0 }));
    Vector3 up = vcross(right, f);
    float ndcx = ((m.x - vp.x) / vp.width) * 2.0f - 1.0f;
    float ndcy = 1.0f - ((m.y - vp.y) / vp.height) * 2.0f;
    float ty = tanf(45.0f * 0.5f * DEG2RAD), asp = vp.width / vp.height;
    Vector3 dir = vnorm(vadd(f, vadd(vmul(right, ndcx * ty * asp), vmul(up, ndcy * ty))));
    int best = -1;
    float bt = 1e9f;
    for (int i = 0; i < instCount; i++) {
        const Inst *in = &insts[i];
        if (in->proto < 0) continue;
        const Proto *pr = &protos[in->proto];
        float a = in->ry * DEG2RAD, c = cosf(a), s = sinf(a);
        Vector3 cl = pr->center;
        Vector3 C = { in->x + (cl.x * c + cl.z * s) * in->s, in->y + cl.y * in->s, in->z + (-cl.x * s + cl.z * c) * in->s };
        float R = pr->radius * in->s;
        Vector3 oc = vsub(C, pos);
        float t = vdot(oc, dir);
        if (t < 0) continue;
        float d2 = vdot(oc, oc) - t * t;
        if (d2 > R * R) continue;
        if (t < bt) { bt = t; best = i; }
    }
    return best;
}

/* pemain (lingkaran) vs kotak pembatas rakitan; yang rendah (jalan, lantai) tidak menghalangi */
static void CollidePlayer(void)
{
    const float R = 0.3f;
    for (int i = 0; i < instCount; i++) {
        const Inst *in = &insts[i];
        if (in->proto < 0) continue;
        const Proto *pr = &protos[in->proto];
        float top = in->y + pr->maxy * in->s, bot = in->y + pr->miny * in->s;
        if (top < 0.35f || bot > 1.4f) continue;
        float a = in->ry * DEG2RAD, c = cosf(a), s = sinf(a);
        float dx = pl.x - in->x, dz = pl.z - in->z;
        float lx = (dx * c - dz * s) / in->s, lz = (dx * s + dz * c) / in->s;
        float r = R / in->s;
        float x0 = pr->minx - r, x1 = pr->maxx + r, z0 = pr->minz - r, z1 = pr->maxz + r;
        if (lx < x0 || lx > x1 || lz < z0 || lz > z1) continue;
        float pxl = lx - x0, pxr = x1 - lx, pzl = lz - z0, pzr = z1 - lz;
        float mn = fminf(fminf(pxl, pxr), fminf(pzl, pzr));
        if (mn == pxl) lx = x0; else if (mn == pxr) lx = x1; else if (mn == pzl) lz = z0; else lz = z1;
        lx *= in->s; lz *= in->s;
        pl.x = in->x + lx * c + lz * s;
        pl.z = in->z - lx * s + lz * c;
    }
}

/* ======================= undo / redo (mode Rakit) ======================= */
static void TakeSnap(Snap *s)
{
    s->count = partCount;
    memcpy(s->p, parts, (size_t)partCount * sizeof(Part));
}

static void ApplySnap(const Snap *s)
{
    partCount = s->count;
    memcpy(parts, s->p, (size_t)partCount * sizeof(Part));
    if (selected >= partCount) selected = partCount - 1;
    bakeDirty = true;
}

static bool SameAsLast(void)
{
    return last.count == partCount && memcmp(last.p, parts, (size_t)partCount * sizeof(Part)) == 0;
}

static void PushSnap(Snap *st, int *n, const Snap *s)
{
    if (*n == UNDO_MAX) { memmove(&st[0], &st[1], (UNDO_MAX - 1) * sizeof(Snap)); (*n)--; }
    st[(*n)++] = *s;
}

static void TrackChanges(void)
{
    if (SameAsLast()) return;
    PushSnap(undoSt, &undoN, &last);
    redoN = 0;
    TakeSnap(&last);
    bakeDirty = true;
    dirty = true; lastChange = GetTime();
}

static void DoUndo(void)
{
    if (undoN == 0) return;
    PushSnap(redoSt, &redoN, &last);
    ApplySnap(&undoSt[--undoN]);
    TakeSnap(&last);
    dirty = true; lastChange = GetTime();
}

static void DoRedo(void)
{
    if (redoN == 0) return;
    PushSnap(undoSt, &undoN, &last);
    ApplySnap(&redoSt[--redoN]);
    TakeSnap(&last);
    dirty = true; lastChange = GetTime();
}

/* ======================= UI ======================= */
/* baris:  label [-] nilai [+] */
static void Row(float x, float y, float w, const char *label, float *v, float step, float mn, float mx)
{
    GuiLabel((Rectangle){ x, y, 58, rowH }, label);
    if (GuiButton((Rectangle){ x + 58, y, 34, rowH }, "-")) *v -= step;
    GuiLabel((Rectangle){ x + 98, y, w - 98 - 38, rowH }, TextFormat("%.2f", *v));
    if (GuiButton((Rectangle){ x + w - 34, y, 34, rowH }, "+")) *v += step;
    if (*v < mn) *v = mn;
    if (*v > mx) *v = mx;
}

static void RowInt(float x, float y, float w, const char *label, int *v, int step, int mn, int mx)
{
    float t = (float)*v;
    Row(x, y, w, label, &t, (float)step, (float)mn, (float)mx);
    *v = (int)lroundf(t);
}

/* tombol geser kamera: tahan untuk terus bergerak */
static void PanButtons(float x, float y)
{
    static const char *lab[4] = { "<", ">", "^", "v" };
    Vector2 m = GetMousePosition();
    for (int i = 0; i < 4; i++) {
        Rectangle r = { x + i * 40, y, 34, 30 };
        GuiButton(r, lab[i]);
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(m, r)) {
            float stp = camDist * 0.02f;
            Vector3 f = { -sinf(camYaw), 0, -cosf(camYaw) };
            Vector3 rg = { cosf(camYaw), 0, -sinf(camYaw) };
            if (i == 0) camTarget = vsub(camTarget, vmul(rg, stp));
            if (i == 1) camTarget = vadd(camTarget, vmul(rg, stp));
            if (i == 2) camTarget = vadd(camTarget, vmul(f, stp));
            if (i == 3) camTarget = vsub(camTarget, vmul(f, stp));
        }
    }
}

static void SwitchMode(int nm)
{
    if (nm == mode) return;
    if (mode == MODE_RAKIT) { LibRefresh(); ReloadProtos(); }
    if (nm == MODE_MAIN) {
        if (!playerOk) { snprintf(status, sizeof status, "Pemain gagal dibuat"); return; }
        pl = (Vector3){ camTarget.x, 0, camTarget.z };
        pcYaw = camYaw;
        joyId = -1; lookId = -1;
    }
    mode = nm;
}

static const char *typeName[4] = { "Bidang", "Poligon", "Balok", "Silinder" };
static const char *PartName(const Part *p)
{
    if (p->type == P_CYL && p->radius < 0.05f) return "Kerucut";
    return typeName[p->type];
}
static const Color PAPER = { 236, 233, 224, 255 };

/* ======================= Mode Main ======================= */
static void UpdatePlay(float dt, int W, int H, Rectangle exitR)
{
    float jx = 0, jy = 0;
    int tc = GetTouchPointCount();
    if (tc > 0) {
        int joyFound = 0, lookFound = 0;
        for (int i = 0; i < tc && i < 5; i++) {
            Vector2 tp = GetTouchPosition(i);
            int id = GetTouchPointId(i);
            if (CheckCollisionPointRec(tp, exitR)) continue;
            if (id == joyId) { joyPos = tp; joyFound = 1; }
            else if (id == lookId) {
                pcYaw -= (tp.x - lookPrev.x) * 0.008f;
                pcPitch += (tp.y - lookPrev.y) * 0.008f;
                lookPrev = tp; lookFound = 1;
            } else if (tp.x < W * 0.5f && joyId < 0) {
                joyId = id; joyAnchor = tp; joyPos = tp; joyFound = 1;
            } else if (lookId < 0) {
                lookId = id; lookPrev = tp; lookFound = 1;
            }
        }
        if (!joyFound) joyId = -1;
        if (!lookFound) lookId = -1;
        if (joyId >= 0) {
            jx = (joyPos.x - joyAnchor.x) / 60.0f;
            jy = (joyPos.y - joyAnchor.y) / 60.0f;
        }
    } else {
        joyId = -1; lookId = -1;
        if (IsKeyDown(KEY_A) || IsKeyDown(KEY_LEFT)) jx -= 1;
        if (IsKeyDown(KEY_D) || IsKeyDown(KEY_RIGHT)) jx += 1;
        if (IsKeyDown(KEY_W) || IsKeyDown(KEY_UP)) jy -= 1;
        if (IsKeyDown(KEY_S) || IsKeyDown(KEY_DOWN)) jy += 1;
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT) && !CheckCollisionPointRec(GetMousePosition(), exitR)) {
            Vector2 d = GetMouseDelta();
            pcYaw -= d.x * 0.006f;
            pcPitch += d.y * 0.006f;
        }
    }
    float jl = sqrtf(jx * jx + jy * jy);
    if (jl > 1.0f) { jx /= jl; jy /= jl; jl = 1.0f; }
    if (jl < 0.15f) { jx = 0; jy = 0; jl = 0; }
    if (pcPitch < 0.05f) pcPitch = 0.05f;
    if (pcPitch > 1.2f) pcPitch = 1.2f;

    Vector3 f = { -sinf(pcYaw), 0, -cosf(pcYaw) };
    Vector3 rg = { cosf(pcYaw), 0, -sinf(pcYaw) };
    float mx = f.x * (-jy) + rg.x * jx, mz = f.z * (-jy) + rg.z * jx;
    float speed = 3.2f;
    pl.x += mx * speed * dt;
    pl.z += mz * speed * dt;
    CollidePlayer();
    if (jl > 0) {
        float target = atan2f(mx, mz);
        float dlt = target - plYaw;
        while (dlt > PI) dlt -= 2 * PI;
        while (dlt < -PI) dlt += 2 * PI;
        plYaw += dlt * fminf(1.0f, dt * 10.0f);
        plBob += dt * 10.0f * jl;
    }
}

static void FramePlay(int W, int H)
{
    float dt = GetFrameTime();
    if (dt > 0.05f) dt = 0.05f;
    Rectangle exitR = { 8, 8, 90, 36 };
    UpdatePlay(dt, W, H, exitR);

    Vector3 tgt = { pl.x, pl.y + 1.0f, pl.z };
    Camera3D cam = { 0 };
    cam.target = tgt;
    cam.up = (Vector3){ 0, 1, 0 };
    cam.fovy = 50;
    cam.projection = CAMERA_PERSPECTIVE;
    cam.position = (Vector3){ tgt.x + pcDist * cosf(pcPitch) * sinf(pcYaw),
                              tgt.y + pcDist * sinf(pcPitch),
                              tgt.z + pcDist * cosf(pcPitch) * cosf(pcYaw) };

    BeginDrawing();
    ClearBackground(PAPER);
    BeginMode3D(cam);
    rlPushMatrix();
    rlTranslatef(roundf(pl.x), 0, roundf(pl.z));
    DrawGrid(40, 1.0f);
    rlPopMatrix();
    rlDisableBackfaceCulling();
    DrawInstancesNear(pl, 50.0f);
    float hop = fabsf(sinf(plBob)) * 0.05f;
    DrawProto(&playerProto, pl.x, pl.y + hop, pl.z, plYaw, 1.0f);
    rlDrawRenderBatchActive();
    rlEnableBackfaceCulling();
    EndMode3D();

    /* joystick layar */
    if (joyId >= 0) {
        Vector2 d = { joyPos.x - joyAnchor.x, joyPos.y - joyAnchor.y };
        float l = sqrtf(d.x * d.x + d.y * d.y);
        if (l > 60) { d.x = d.x / l * 60; d.y = d.y / l * 60; }
        DrawCircleV(joyAnchor, 60, Fade(BLACK, 0.08f));
        DrawCircleLines((int)joyAnchor.x, (int)joyAnchor.y, 60, Fade(BLACK, 0.5f));
        DrawCircleV((Vector2){ joyAnchor.x + d.x, joyAnchor.y + d.y }, 24, Fade(BLACK, 0.45f));
    } else {
        DrawText("Geser di kiri: jalan | geser di kanan: putar kamera", 110, 18, 16, DARKGRAY);
    }
    if (GuiButton(exitR, "Keluar")) { mode = MODE_DUNIA; joyId = -1; lookId = -1; }
    EndDrawing();
}

/* ======================= Mode Rakit & Dunia ======================= */
static void FrameEditor(int W, int H)
{
    const int TH = 40, LW = 200, RW = 240, BH = 130;
    Rectangle vp = { LW, TH, W - LW - RW, H - TH - BH };
    if (vp.width < 16) vp.width = 16;
    if (vp.height < 16) vp.height = 16;
    Vector2 m = GetMousePosition();

    if ((int)vp.width != rt.texture.width || (int)vp.height != rt.texture.height) {
        UnloadRenderTexture(rt);
        rt = LoadRenderTexture((int)vp.width, (int)vp.height);
    }

    if (mode == MODE_RAKIT && (IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL))) {
        if (IsKeyPressed(KEY_Z)) DoUndo();
        if (IsKeyPressed(KEY_Y)) DoRedo();
    }

    /* kamera orbit: seret di viewport (gerakan dihitung dari titik sentuh baru) */
    static bool tapActive = false;
    static float tapDist = 0;
    bool doPick = false;
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(m, vp)) {
        dragging = true; prevM = m; tapActive = true; tapDist = 0;
    }
    if (dragging) {
        Vector2 d = { m.x - prevM.x, m.y - prevM.y };
        prevM = m;
        tapDist += fabsf(d.x) + fabsf(d.y);
        if (d.x > 50) d.x = 50;
        if (d.x < -50) d.x = -50;
        if (d.y > 50) d.y = 50;
        if (d.y < -50) d.y = -50;
        camYaw -= d.x * 0.01f;
        camPitch += d.y * 0.01f;
        if (camPitch > 1.5f) camPitch = 1.5f;
        if (camPitch < -1.5f) camPitch = -1.5f;
    }
    if (IsMouseButtonReleased(MOUSE_BUTTON_LEFT)) {
        if (dragging && tapActive && tapDist < 10.0f && mode == MODE_DUNIA) doPick = true;
        dragging = false;
        tapActive = false;
    }
    if (CheckCollisionPointRec(m, vp)) camDist -= GetMouseWheelMove() * 0.6f;
    if (camDist < 1.0f) camDist = 1.0f;
    if (camDist > 60) camDist = 60;

    Camera3D cam = { 0 };
    cam.target = camTarget;
    cam.up = (Vector3){ 0, 1, 0 };
    cam.fovy = 45;
    cam.projection = CAMERA_PERSPECTIVE;
    cam.position = (Vector3){ camTarget.x + camDist * cosf(camPitch) * sinf(camYaw),
                              camTarget.y + camDist * sinf(camPitch),
                              camTarget.z + camDist * cosf(camPitch) * cosf(camYaw) };

    if (doPick) instSel = PickInstance(m, vp, cam.position, cam.target);
    if (mode == MODE_RAKIT && bakeDirty) RebakeAll();

    BeginTextureMode(rt);
    ClearBackground(PAPER);
    BeginMode3D(cam);
    rlPushMatrix();
    rlTranslatef(roundf(camTarget.x), 0, roundf(camTarget.z));
    DrawGrid(40, 1.0f);
    rlPopMatrix();
    rlDisableBackfaceCulling();
    if (mode == MODE_RAKIT) { DrawBaked(); rlDrawRenderBatchActive(); DrawHullBaked(); }
    else DrawInstancesNear(camTarget, 60.0f);
    rlDrawRenderBatchActive();
    rlEnableBackfaceCulling();
    rlDisableDepthTest();
    if (mode == MODE_RAKIT && selected >= 0 && selected < partCount) DrawSel(&parts[selected]);
    if (mode == MODE_DUNIA && instSel >= 0 && instSel < instCount) DrawInstBox(&insts[instSel]);
    rlDrawRenderBatchActive();
    rlEnableDepthTest();
    EndMode3D();
    EndTextureMode();

    BeginDrawing();
    ClearBackground((Color){ 32, 34, 40, 255 });
    DrawTextureRec(rt.texture, (Rectangle){ 0, 0, vp.width, -vp.height }, (Vector2){ vp.x, vp.y }, WHITE);
    DrawText(status, (int)vp.x + 8, (int)(vp.y + vp.height) - 22, 16, DARKGRAY);
    if (mode == MODE_RAKIT && partCount == 0)
        DrawText("Tekan Bidang / Poligon / Balok di kiri", (int)vp.x + 16, (int)vp.y + 16, 18, GRAY);
    if (mode == MODE_DUNIA && protoCount == 0)
        DrawText("Pustaka kosong: simpan rakitan di mode Rakit dulu", (int)vp.x + 16, (int)vp.y + 16, 18, GRAY);

    /* ===== bar atas ===== */
    DrawRectangle(0, 0, W, TH, (Color){ 50, 54, 62, 255 });
    DrawText("PNG 3D Editor", 10, 11, 20, RAYWHITE);
    int nm = mode;
    GuiToggleGroup((Rectangle){ 200, 5, 60, 30 }, "Rakit;Dunia;Main", &nm);
    if (mode != MODE_RAKIT) GuiSetState(STATE_DISABLED);
    else if (undoN == 0) GuiSetState(STATE_DISABLED);
    if (GuiButton((Rectangle){ 392, 5, 60, 30 }, "Undo") && mode == MODE_RAKIT) DoUndo();
    GuiSetState(STATE_NORMAL);
    if (mode != MODE_RAKIT) GuiSetState(STATE_DISABLED);
    else if (redoN == 0) GuiSetState(STATE_DISABLED);
    if (GuiButton((Rectangle){ 458, 5, 60, 30 }, "Redo") && mode == MODE_RAKIT) DoRedo();
    GuiSetState(STATE_NORMAL);
    if (GuiButton((Rectangle){ 524, 5, 36, 30 }, "+")) camDist -= 1.0f;
    if (GuiButton((Rectangle){ 566, 5, 36, 30 }, "-")) camDist += 1.0f;
    PanButtons(608, 5);
    if (GuiButton((Rectangle){ 772, 5, 112, 30 }, wobbleOn ? "Goyang:ON" : "Goyang:OFF")) wobbleOn = !wobbleOn;

    static const float steps[5] = { 0.01f, 0.05f, 0.1f, 0.5f, 1.0f };
    float stepV = steps[stepIdx];
    float ix = W - RW + 10, iw = RW - 20, iy = TH + 34;

    if (mode == MODE_RAKIT) {
        /* ===== kiri: daftar bagian ===== */
        GuiPanel((Rectangle){ 0, TH, LW, H - TH }, "Bagian");
        static char listText[MAX_PARTS * 20];
        listText[0] = 0;
        for (int i = 0; i < partCount; i++) {
            char item[28];
            snprintf(item, sizeof item, "%s%s %d", i ? ";" : "", PartName(&parts[i]), i);
            strcat(listText, item);
        }
        if (partCount == 0) strcpy(listText, "(kosong)");
        int active = selected;
        GuiListView((Rectangle){ 6, TH + 30, LW - 12, H - TH - 30 - 150 }, listText, &listScroll, &active);
        if (partCount > 0 && active >= 0 && active < partCount && active != selected) { selected = active; editEdge = 0; }
        if (GuiButton((Rectangle){ 6, H - 146, 91, 32 }, "Bidang")) AddPart(P_RECT);
        if (GuiButton((Rectangle){ 103, H - 146, 91, 32 }, "Poligon")) AddPart(P_NGON);
        if (GuiButton((Rectangle){ 6, H - 110, 91, 32 }, "Balok")) AddPart(P_BOX);
        if (GuiButton((Rectangle){ 103, H - 110, 91, 32 }, "Silinder")) AddPart(P_CYL);
        if (GuiButton((Rectangle){ 6, H - 74, 91, 32 }, "Kerucut")) AddCone();
        if (GuiButton((Rectangle){ 103, H - 74, 91, 32 }, "Salin")) DuplicateSelected();
        if (GuiButton((Rectangle){ 6, H - 38, 91, 32 }, "Hapus")) DeleteSelected();
        if (GuiButton((Rectangle){ 103, H - 38, 91, 32 }, "Fokus") && selected >= 0 && selected < partCount) camTarget = parts[selected].pos;

        /* ===== kanan: inspector ===== */
        GuiPanel((Rectangle){ W - RW, TH, RW, H - TH }, "Inspector");
        if (selected >= 0 && selected < partCount) {
            Part *p = &parts[selected];
            GuiToggleGroup((Rectangle){ ix, iy, (iw - 4) / 3, 30 }, "Posisi;Bentuk;Garis", &tab);
            float y = iy + 38;
            if (tab == 0) {
                Row(ix, y, iw, "X", &p->pos.x, stepV, -200, 200); y += 34;
                Row(ix, y, iw, "Y", &p->pos.y, stepV, -200, 200); y += 34;
                Row(ix, y, iw, "Z", &p->pos.z, stepV, -200, 200); y += 34;
                Row(ix, y, iw, "RotX", &p->rx, 15.0f, -360, 360); y += 34;
                Row(ix, y, iw, "RotY", &p->ry, 15.0f, -360, 360); y += 34;
                Row(ix, y, iw, "RotZ", &p->rz, 15.0f, -360, 360); y += 34;
                if (GuiButton((Rectangle){ ix, y, iw, 30 }, TextFormat("Langkah: %.2f", stepV))) stepIdx = (stepIdx + 1) % 5;
            } else if (tab == 1) {
                Row(ix, y, iw, "Lebar", &p->w, stepV, 0.05f, 50); y += 34;
                Row(ix, y, iw, "Tinggi", &p->h, stepV, 0.05f, 50); y += 34;
                if (p->type == P_BOX || p->type == P_CYL) { Row(ix, y, iw, "Dalam", &p->d, stepV, 0.05f, 50); y += 34; }
                if (p->type == P_NGON || p->type == P_CYL) { RowInt(ix, y, iw, "Sisi", &p->sides, 1, 3, 24); y += 34; }
                if (p->type == P_RECT) { Row(ix, y, iw, "Bulat", &p->radius, stepV, 0, 25); y += 34; }
                if (p->type == P_CYL) { Row(ix, y, iw, "Atas", &p->radius, 0.1f, 0, 1); y += 34; }
                RowInt(ix, y, iw, "Abu", &p->gray, 15, 0, 255); y += 34;
                if (GuiButton((Rectangle){ ix, y, iw, 30 }, TextFormat("Langkah: %.2f", stepV))) stepIdx = (stepIdx + 1) % 5;
            } else {
                Row(ix, y, iw, "Tebal", &p->lineW, 0.01f, 0.01f, 0.3f); y += 34;
                if (GuiButton((Rectangle){ ix, y, iw, 30 }, "Acak garis")) p->seed = GetRandomValue(1, 99999);
                y += 34;
                if (GuiButton((Rectangle){ ix, y, iw, 30 }, p->outline ? "Garis: ON" : "Garis: OFF")) p->outline = !p->outline;
                y += 34;
                int ng = PartGroups(p);
                if (editEdge >= ng) editEdge = ng - 1;
                if (editEdge < 0) editEdge = 0;
                RowInt(ix, y, iw, "Tepi", &editEdge, 1, 0, ng - 1); y += 34;
                int off = (int)((p->edgeOff >> editEdge) & 1u);
                if (GuiButton((Rectangle){ ix, y, iw, 30 }, off ? "Tepi ini: OFF" : "Tepi ini: ON")) p->edgeOff ^= (1u << editEdge);
            }
        } else {
            GuiLabel((Rectangle){ ix, iy, iw, 60 }, "Pilih bagian di\ndaftar kiri");
        }

        /* ===== bawah: pustaka rakitan (.bin) ===== */
        float midW = W - LW - RW;
        GuiPanel((Rectangle){ LW, H - BH, midW, BH }, "Pustaka rakitan (.bin)");
        static char libText[MAX_LIB * 34];
        libText[0] = 0;
        for (int i = 0; i < libCount; i++) { if (i) strcat(libText, ";"); strcat(libText, libNames[i]); }
        if (libCount == 0) strcpy(libText, "(kosong)");
        float listW = midW - 200;
        if (listW < 90) listW = 90;
        int act = libSel;
        GuiListView((Rectangle){ LW + 6, H - BH + 28, listW, BH - 34 }, libText, &libScroll, &act);
        if (libCount > 0 && act >= 0 && act < libCount) libSel = act;
        float bx = LW + 6 + listW + 8, bw = (midW - listW - 20 - 6) / 2;
        if (GuiButton((Rectangle){ bx, H - BH + 30, bw, 34 }, "Simpan")) LibSavePrompt();
        if (GuiButton((Rectangle){ bx + bw + 6, H - BH + 30, bw, 34 }, "Buka")) LibOpenSel();
        if (GuiButton((Rectangle){ bx, H - BH + 70, bw, 34 }, "Ekspor")) LibExportSel();
        if (GuiButton((Rectangle){ bx + bw + 6, H - BH + 70, bw, 34 }, "Baru")) {
            partCount = 0; selected = -1;
            snprintf(status, sizeof status, "Rakitan baru");
        }
    } else {
        /* ===== kiri: pustaka untuk ditaruh ke dunia ===== */
        GuiPanel((Rectangle){ 0, TH, LW, H - TH }, "Pustaka");
        static char ptext[MAX_PROTO * 34];
        ptext[0] = 0;
        for (int i = 0; i < protoCount; i++) { if (i) strcat(ptext, ";"); strcat(ptext, protos[i].name); }
        if (protoCount == 0) strcpy(ptext, "(kosong)");
        int pact = protoSel;
        GuiListView((Rectangle){ 6, TH + 30, LW - 12, H - TH - 30 - 128 }, ptext, &protoScroll, &pact);
        if (protoCount > 0 && pact >= 0 && pact < protoCount) protoSel = pact;
        if (GuiButton((Rectangle){ 6, H - 122, 91, 36 }, "Taruh")) PlaceInst();
        if (GuiButton((Rectangle){ 103, H - 122, 91, 36 }, "Salin")) DuplicateInst();
        if (GuiButton((Rectangle){ 6, H - 82, 91, 36 }, "Hapus")) DeleteInst();
        if (GuiButton((Rectangle){ 103, H - 82, 91, 36 }, "Fokus") && instSel >= 0 && instSel < instCount)
            camTarget = (Vector3){ insts[instSel].x, 0.8f, insts[instSel].z };
        if (GuiButton((Rectangle){ 6, H - 42, 91, 36 }, "Segarkan")) { LibRefresh(); ReloadProtos(); snprintf(status, sizeof status, "Pustaka disegarkan: %d", protoCount); }
        if (GuiButton((Rectangle){ 103, H - 42, 91, 36 }, "Main")) nm = MODE_MAIN;

        /* ===== kanan: inspector objek di dunia ===== */
        GuiPanel((Rectangle){ W - RW, TH, RW, H - TH }, "Inspector");
        if (instSel >= 0 && instSel < instCount) {
            Inst *in = &insts[instSel];
            Inst before = *in;
            GuiLabel((Rectangle){ ix, iy, iw, 26 }, TextFormat("Objek: %s", in->name));
            float y = iy + 34;
            Row(ix, y, iw, "X", &in->x, stepV, -1000, 1000); y += 34;
            Row(ix, y, iw, "Y", &in->y, stepV, -50, 50); y += 34;
            Row(ix, y, iw, "Z", &in->z, stepV, -1000, 1000); y += 34;
            Row(ix, y, iw, "RotY", &in->ry, 15.0f, -360, 360); y += 34;
            Row(ix, y, iw, "Skala", &in->s, 0.1f, 0.1f, 20); y += 34;
            if (GuiButton((Rectangle){ ix, y, iw, 30 }, TextFormat("Langkah: %.2f", stepV))) stepIdx = (stepIdx + 1) % 5;
            if (memcmp(&before, in, sizeof(Inst)) != 0) { worldDirty = true; worldChange = GetTime(); }
        } else {
            GuiLabel((Rectangle){ ix, iy, iw, 80 }, "Ketuk objek di\nviewport untuk\nmemilih");
        }

        /* ===== bawah: dunia ===== */
        float midW = W - LW - RW;
        GuiPanel((Rectangle){ LW, H - BH, midW, BH }, "Dunia");
        GuiLabel((Rectangle){ LW + 10, H - BH + 32, midW - 20, 26 }, TextFormat("Objek di dunia: %d / %d", instCount, MAX_INST));
        GuiLabel((Rectangle){ LW + 10, H - BH + 58, midW - 20, 26 }, "Taruh di titik tengah layar; geser kamera dengan panah di atas");
        float bw3 = (midW - 20 - 12) / 3;
        if (GuiButton((Rectangle){ LW + 10, H - BH + 88, bw3, 34 }, "Simpan")) SaveWorld(false);
        if (GuiButton((Rectangle){ LW + 16 + bw3, H - BH + 88, bw3, 34 }, "Muat")) LoadWorld(false);
        if (GuiButton((Rectangle){ LW + 22 + bw3 * 2, H - BH + 88, bw3, 34 }, "Baru")) {
            instCount = 0; instSel = -1; worldDirty = true; worldChange = GetTime();
            snprintf(status, sizeof status, "Dunia baru");
        }
    }
    EndDrawing();

    if (nm != mode) SwitchMode(nm);

    /* simpan otomatis 1,5 detik setelah perubahan terakhir */
    if (mode == MODE_RAKIT) {
        TrackChanges();
        if (dirty && GetTime() - lastChange > 1.5) { SaveWork(true); dirty = false; }
    }
    if (worldDirty && GetTime() - worldChange > 1.5) { SaveWorld(true); worldDirty = false; }
}

static void Frame(void)
{
#if defined(__EMSCRIPTEN__)
    {   /* kanvas selalu mengikuti ukuran jendela browser */
        int ww = js_win_w(), wh = js_win_h();
        if (ww > 100 && wh > 100 && (ww != GetScreenWidth() || wh != GetScreenHeight()))
            SetWindowSize(ww, wh);
    }
#endif
    int W = GetScreenWidth(), H = GetScreenHeight();
    GuiSetStyle(DEFAULT, TEXT_SIZE, H < 400 ? 14 : 18);
    wobbleFrame = wobbleOn ? ((int)(GetTime() * 6.0)) % 3 : 0; /* 6 gambar per detik, 3 variasi */
    if (mode == MODE_MAIN) FramePlay(W, H);
    else FrameEditor(W, H);
}

int main(void)
{
    SetConfigFlags(FLAG_WINDOW_RESIZABLE);
    InitWindow(960, 540, "PNG 3D Editor");
    SetTargetFPS(60);
    rlSetClipPlanes(0.1, 300.0); /* dekat jauh lebih besar -> garis tidak berkedip di kejauhan */
    GuiSetStyle(DEFAULT, TEXT_SIZE, 18);
    GuiSetStyle(LISTVIEW, LIST_ITEMS_HEIGHT, 30);
    rt = LoadRenderTexture(540, 300);
    matDef = LoadMaterialDefault();
    MakePlayer();
    LoadWork();
    LibRefresh();
    LoadWorld(true);
    TakeSnap(&last);
    bakeDirty = true;
#if defined(__EMSCRIPTEN__)
    emscripten_set_main_loop(Frame, 0, 1);
#else
    while (!WindowShouldClose()) Frame();
#endif
    UnloadRenderTexture(rt);
    free(bk.v);
    free(bk.c);
    CloseWindow();
    return 0;
}

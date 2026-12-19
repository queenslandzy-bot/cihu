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
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#endif

#define MAX_PARTS 128
#define UNDO_MAX 40
#define MAX_LIB 48
#define MAX_PROTO 48
#define MAX_INST 2048
#define MAX_EDGES 4096
#define BIN_MAGIC 0x42443350u
#define WORLD_MAGIC 0x42443357u
#define WORK_ID "kerja"
#define WORLD_ID "dunia"
#define LIB_KEY "png3d_lib2"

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
    int tex;            /* wilayah tekstur di atlas: x,y,w,h masing-masing 8 bit (satuan 4 px); 0 = tanpa tekstur */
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
#define WUNDO_MAX 10
typedef struct { int count; Inst in[MAX_INST]; } WSnap;
typedef struct { float *v; unsigned char *c; float *uv; int n, cap; } Baked;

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
static float bkU = 0.5f, bkV = 0.5f;          /* uv untuk vertex berikutnya */
static float whiteU = 0.5f, whiteV = 0.5f;    /* uv piksel putih (untuk garis dan bagian tanpa tekstur) */
static Texture2D atlas;
static int atlasW = 0, atlasH = 0, atlasChanged = 0, protoStale = 0;
static int cellSize = 64, selCellIdx = 0, atlasTab = 0;
static Shader fogShader;
static int fogOk = 0, locFogS = -1, locFogE = -1, locPaper = -1;
static float plVy = 0;
static float plSwing = 0, camYs = 0, prevStepSin = 0;
static int plMoving = 0;
static int jumpTouch = -1;
static WSnap wUndoSt[WUNDO_MAX], wRedoSt[WUNDO_MAX], wLast;

/* ---- permainan (mode Main) ---- */
#define MAX_ITEMS 32
#define MAX_FLAGS 64
#define MAX_MSG 8
#define MAX_NPC 32
#define MAX_TWEEN 32
#define MAX_NAMES 16
#define MAX_SFX 24
#define STEP_H 0.55f
typedef struct { char who[24]; char text[200]; } Msg;
typedef struct { char key[24]; double val; } Flag;
typedef struct { int inst; float homeX, homeZ, y0, tx, tz, speed, radius, wait, t; int hasTarget; } Npc;
typedef struct { int inst; float from, to, t, dur; } Tween;
typedef struct { float x, y, z, ry; } RT;
typedef struct { float volume; int drawDist; float lookSens; int fogOn; } Settings;

static Inst rinst[MAX_INST];
static int rcount = 0;
static unsigned char rhidden[MAX_INST];
static char invItems[MAX_ITEMS][24];
static int invCount = 0;
static Flag flags[MAX_FLAGS];
static int flagCount = 0;
static char questText[100] = "";
static Msg msgQ[MAX_MSG];
static int msgCount = 0;
static Npc npcs[MAX_NPC];
static int npcCount = 0;
static Tween tweens[MAX_TWEEN];
static int tweenCount = 0;
static char interactNames[MAX_NAMES][24];
static int interactCount = 0;
static lua_State *LS = NULL;
static char scriptSrc[16384];
static int hasUserScript = 0;
static int menuOpen = 0, invOpen = 0, saveSlot = 1, nearInst = -1;
static Settings cfg = { 0.8f, 50, 1.0f, 1 };
static Vector3 gCamPos = { 0, 0, 0 }, gCamDir = { 0, 0, -1 };
static Sound sfx[MAX_SFX];
static char sfxName[MAX_SFX][20];
static int sfxCount = 0, audioOk = 0, bgmOk = 0;
static Music bgm;
static int wUndoN = 0, wRedoN = 0;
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

static Proto playerProto, pLeg, pArm;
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

EM_JS(void, js_remove, (const char *key), {
    try { localStorage.removeItem(UTF8ToString(key)); } catch (e) {}
});

EM_JS(void, js_pick_script, (), {
    var inp = document.createElement('input');
    inp.type = 'file';
    inp.accept = '.lua,.txt,text/plain';
    inp.onchange = function () {
        var f = inp.files[0];
        if (!f) return;
        var r = new FileReader();
        r.onload = function () {
            var t = String(r.result);
            var len = lengthBytesUTF8(t) + 1;
            var p = Module._malloc(len);
            stringToUTF8(t, p, len);
            Module._OnScriptText(p);
            Module._free(p);
        };
        r.readAsText(f);
    };
    inp.click();
});

EM_JS(void, js_init, (), {
    window.png3dFeed = function (dataUrl, persist) {
        try {
            var b64 = dataUrl.substring(dataUrl.indexOf(',') + 1);
            var bin = atob(b64);
            var len = bin.length;
            var ptr = Module._malloc(len);
            for (var i = 0; i < len; i++) HEAPU8[ptr + i] = bin.charCodeAt(i);
            if (persist) { try { localStorage.setItem('png3d_atlas', dataUrl); } catch (e) {} }
            Module._OnAtlasBytes(ptr, len);
        } catch (e) { console.log(e); }
    };
});

EM_JS(void, js_pick_atlas, (), {
    var inp = document.createElement('input');
    inp.type = 'file';
    inp.accept = 'image/png,image/jpeg';
    inp.onchange = function () {
        var f = inp.files[0];
        if (!f) return;
        var r = new FileReader();
        r.onload = function () { window.png3dFeed(r.result, true); };
        r.readAsDataURL(f);
    };
    inp.click();
});

EM_JS(void, js_restore_atlas, (), {
    try {
        var d = localStorage.getItem('png3d_atlas');
        if (d) window.png3dFeed(d, false);
    } catch (e) {}
});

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

/* ======================= atlas tekstur ======================= */
#define ATLAS_FILE "assets/atlas.png"

static void SetAtlasImage(Image img)
{
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    atlasW = img.width;
    atlasH = img.height;
    ImageResizeCanvas(&img, atlasW, atlasH + 2, 0, 0, WHITE); /* 2 baris putih di bawah untuk bagian tanpa tekstur */
    if (atlas.id) UnloadTexture(atlas);
    atlas = LoadTextureFromImage(img);
    UnloadImage(img);
    SetTextureFilter(atlas, TEXTURE_FILTER_BILINEAR);
    SetTextureWrap(atlas, TEXTURE_WRAP_CLAMP);
    whiteU = 0.5f;
    whiteV = ((float)atlasH + 1.0f) / ((float)atlasH + 2.0f);
    matDef.maps[MATERIAL_MAP_DIFFUSE].texture = atlas;
    atlasChanged = 1;
    int cols = atlasW / cellSize; if (cols < 1) cols = 1;
    int rows = atlasH / cellSize; if (rows < 1) rows = 1;
    if (selCellIdx >= cols * rows) selCellIdx = 0;
}

#if defined(__EMSCRIPTEN__)
EMSCRIPTEN_KEEPALIVE void OnAtlasBytes(unsigned char *data, int len)
{
    const char *ext = (len > 2 && data[0] == 0xFF && data[1] == 0xD8) ? ".jpg" : ".png";
    Image img = LoadImageFromMemory(ext, data, len);
    free(data);
    if (img.data == NULL) { snprintf(status, sizeof status, "Gagal membaca gambar"); return; }
    SetAtlasImage(img);
    snprintf(status, sizeof status, "Atlas dimuat %dx%d", atlasW, atlasH);
}
#endif

static void LoadAtlas(void)
{
    if (FileExists(ATLAS_FILE)) {
        SetAtlasImage(LoadImage(ATLAS_FILE));
        snprintf(status, sizeof status, "Atlas: %s", ATLAS_FILE);
        return;
    }
    /* atlas contoh supaya langsung bisa dicoba */
    Image img = GenImageColor(256, 256, BLANK);
    for (int i = 0; i < 16; i++) {
        int x = (i % 4) * 64, y = (i / 4) * 64;
        ImageDrawRectangle(&img, x, y, 64, 64, ColorFromHSV(i * 22.0f, 0.5f, 0.9f));
        ImageDrawRectangleLines(&img, (Rectangle){ (float)x, (float)y, 64, 64 }, 2, BLACK);
        ImageDrawText(&img, TextFormat("%d", i), x + 8, y + 8, 20, BLACK);
    }
    SetAtlasImage(img);
    snprintf(status, sizeof status, "Atlas contoh: buka PNG sendiri di panel Atlas");
#if defined(__EMSCRIPTEN__)
    js_restore_atlas(); /* pakai atlas yang pernah dibuka sebelumnya, kalau ada */
#endif
}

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
}

/* ======================= bake: bentuk -> segitiga berwarna ======================= */
static void BkPush(Vector3 p, Color col)
{
    Baked *b = bkT;
    if (b->n + 1 > b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8192;
        b->v = (float *)realloc(b->v, (size_t)b->cap * 3 * sizeof(float));
        b->c = (unsigned char *)realloc(b->c, (size_t)b->cap * 3);
        b->uv = (float *)realloc(b->uv, (size_t)b->cap * 2 * sizeof(float));
    }
    b->v[b->n * 3] = p.x; b->v[b->n * 3 + 1] = p.y; b->v[b->n * 3 + 2] = p.z;
    b->c[b->n * 3] = col.r; b->c[b->n * 3 + 1] = col.g; b->c[b->n * 3 + 2] = col.b;
    b->uv[b->n * 2] = bkU; b->uv[b->n * 2 + 1] = bkV;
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
        b->uv = (float *)realloc(b->uv, (size_t)b->cap * 2 * sizeof(float));
    }
    b->v[b->n * 3] = p.x; b->v[b->n * 3 + 1] = p.y; b->v[b->n * 3 + 2] = p.z;
    b->c[b->n * 3] = 20; b->c[b->n * 3 + 1] = 20; b->c[b->n * 3 + 2] = 20;
    b->uv[b->n * 2] = whiteU; b->uv[b->n * 2 + 1] = whiteV;
    b->n++;
}

/* segitiga yang sisi depannya (berlawanan arah jarum jam) selalu menghadap 'out' */
/* koordinat tekstur (u,v di 0..1 pada bagian) -> uv di atlas; tanpa tekstur = piksel putih */
static void TexUV(const Part *p, float u, float v, float *ou, float *ov)
{
    unsigned t = (unsigned)p->tex;
    unsigned w4 = (t >> 16) & 255u, h4 = (t >> 24) & 255u;
    if (w4 == 0 || h4 == 0 || atlasW <= 0) { *ou = whiteU; *ov = whiteV; return; }
    float x = (float)(t & 255u) * 4.0f, y = (float)((t >> 8) & 255u) * 4.0f;
    float w = (float)w4 * 4.0f, h = (float)h4 * 4.0f;
    if (u < 0) u = 0;
    if (u > 1) u = 1;
    if (v < 0) v = 0;
    if (v > 1) v = 1;
    *ou = (x + 0.5f + u * (w - 1.0f)) / (float)atlasW;
    *ov = (y + 0.5f + v * (h - 1.0f)) / (float)(atlasH + 2);
}

static void TriRaw(Vector3 A, Vector3 B, Vector3 C, Color col, const float *uv)
{
    bkU = uv[0]; bkV = uv[1]; BkPush(A, col);
    bkU = uv[2]; bkV = uv[3]; BkPush(B, col);
    bkU = uv[4]; bkV = uv[5]; BkPush(C, col);
    bkU = whiteU; bkV = whiteV;
}

static void TriT(const Part *pt, Vector3 a, Vector3 b, Vector3 c, Color col, const float *uv)
{
    TriRaw(Xf(pt, a), Xf(pt, b), Xf(pt, c), col, uv);
}

/* segitiga yang sisi depannya (berlawanan arah jarum jam) selalu menghadap 'out' */
static void TriOut(const Part *pt, Vector3 a, Vector3 b, Vector3 c, Vector3 out, Color col, int hull, const float *uvIn)
{
    float u[6] = { whiteU, whiteV, whiteU, whiteV, whiteU, whiteV };
    if (uvIn) for (int i = 0; i < 6; i++) u[i] = uvIn[i];
    Vector3 n = vcross(vsub(b, a), vsub(c, a));
    if (vdot(n, out) < 0) {
        Vector3 t = b; b = c; c = t;
        float tu = u[2], tv = u[3];
        u[2] = u[4]; u[3] = u[5]; u[4] = tu; u[5] = tv;
    }
    Vector3 A = Xf(pt, a), B = Xf(pt, b), C = Xf(pt, c);
    if (hull) { HullPush(A); HullPush(B); HullPush(C); }
    else TriRaw(A, B, C, col, u);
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
    for (int i = 0; i < n; i++) {
        Vector3 q[3] = { { 0, 0, 0 }, poly[i], poly[(i + 1) % n] };
        float uv[6];
        for (int k = 0; k < 3; k++) TexUV(p, q[k].x / p->w + 0.5f, 0.5f - q[k].y / p->h, &uv[2 * k], &uv[2 * k + 1]);
        TriT(p, q[0], q[1], q[2], fill, uv);
    }
    DecorFace(p, poly, n, on, (Vector3){ 0, 0, 1 }, 1, 0);
}

static void BoxUV(const Part *p, int f, Vector3 q, float *u, float *v)
{
    float x = q.x / p->w + 0.5f, y = 0.5f - q.y / p->h, z = q.z / p->d + 0.5f;
    float uu, vv;
    switch (f) {
        case 0: uu = 1.0f - x; vv = y; break;   /* -Z */
        case 1: uu = x; vv = y; break;          /* +Z */
        case 2: uu = z; vv = y; break;          /* -X */
        case 3: uu = 1.0f - z; vv = y; break;   /* +X */
        case 4: uu = x; vv = z; break;          /* -Y */
        default: uu = x; vv = 1.0f - z; break;  /* +Y */
    }
    TexUV(p, uu, vv, u, v);
}

static void BakeBox(const Part *p, int idx)
{
    Vector3 C[8];
    for (int i = 0; i < 8; i++) C[i] = BoxCorner(p, i);
    for (int f = 0; f < 6; f++) {
        Vector3 poly[4]; unsigned char on[4];
        for (int k = 0; k < 4; k++) poly[k] = C[BF[f][k]];
        for (int k = 0; k < 4; k++) {
            int e = BoxEdgeId(BF[f][k], BF[f][(k + 1) % 4]);
            on[k] = (unsigned char)(p->outline && e >= 0 && !((p->edgeOff >> e) & 1u) && !((joinMask[idx] >> (f * 4 + k)) & 1u));
        }
        Vector3 wn = Rot(p, BN[f]);
        Color fill = FillColor(p, fmaxf(0.0f, wn.y));
        float uv[8];
        for (int k = 0; k < 4; k++) BoxUV(p, f, poly[k], &uv[2 * k], &uv[2 * k + 1]);
        float t0[6] = { uv[0], uv[1], uv[2], uv[3], uv[4], uv[5] };
        float t1[6] = { uv[0], uv[1], uv[4], uv[5], uv[6], uv[7] };
        TriT(p, poly[0], poly[1], poly[2], fill, t0);
        TriT(p, poly[0], poly[2], poly[3], fill, t1);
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
        float ua = (float)i / n, ub = (float)(i + 1) / n;
        float uvA[6], uvB[6];
        TexUV(p, ua, 1.0f, &uvA[0], &uvA[1]); TexUV(p, ub, 1.0f, &uvA[2], &uvA[3]); TexUV(p, ub, 0.0f, &uvA[4], &uvA[5]);
        TexUV(p, ua, 1.0f, &uvB[0], &uvB[1]); TexUV(p, ub, 0.0f, &uvB[2], &uvB[3]); TexUV(p, ua, 0.0f, &uvB[4], &uvB[5]);
        TriOut(p, B[i], B[i + 1], T[i + 1], nr, col, 0, uvA);
        TriOut(p, B[i], T[i + 1], T[i], nr, col, 0, uvB);
    }
    Color capTop = FillColor(p, 1.0f), capBot = FillColor(p, 0.0f);
    int hasTop = tr > 0.02f;
    for (int i = 0; i < n; i++) {
        float a0 = 2.0f * PI * (float)i / n, a1 = 2.0f * PI * (float)(i + 1) / n;
        float uv[6];
        TexUV(p, 0.5f, 0.5f, &uv[0], &uv[1]);
        TexUV(p, 0.5f + 0.5f * cosf(a0), 0.5f + 0.5f * sinf(a0), &uv[2], &uv[3]);
        TexUV(p, 0.5f + 0.5f * cosf(a1), 0.5f + 0.5f * sinf(a1), &uv[4], &uv[5]);
        if (hasTop) TriOut(p, (Vector3){ 0, y1, 0 }, T[i], T[i + 1], (Vector3){ 0, 1, 0 }, capTop, 0, uv);
        TriOut(p, (Vector3){ 0, y0, 0 }, B[i], B[i + 1], (Vector3){ 0, -1, 0 }, capBot, 0, uv);
    }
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
        TriOut(p, HB[i], HB[i + 1], HT[i + 1], nr, unused, 1, NULL);
        TriOut(p, HB[i], HT[i + 1], HT[i], nr, unused, 1, NULL);
        TriOut(p, (Vector3){ 0, hy1, 0 }, HT[i], HT[i + 1], (Vector3){ 0, 1, 0 }, unused, 1, NULL);
        TriOut(p, (Vector3){ 0, hy0, 0 }, HB[i], HB[i + 1], (Vector3){ 0, -1, 0 }, unused, 1, NULL);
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
        if (p->type == P_CYL) continue;
        if (p->type == P_BOX) {
            Vector3 C[8];
            for (int k = 0; k < 8; k++) C[k] = BoxCorner(p, k);
            for (int f = 0; f < 6 && ne + 4 <= MAX_EDGES; f++) {
                Vector3 nw = Rot(p, BN[f]);
                for (int k = 0; k < 4; k++) {
                    edgeRecs[ne].a = Xf(p, C[BF[f][k]]);
                    edgeRecs[ne].b = Xf(p, C[BF[f][(k + 1) % 4]]);
                    edgeRecs[ne].n = nw;
                    edgeRecs[ne].part = i;
                    edgeRecs[ne].edge = f * 4 + k;
                    ne++;
                }
            }
            continue;
        }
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
    bkU = whiteU; bkV = whiteV;
    ComputeJoins(arr, cnt);
    for (int i = 0; i < cnt; i++) {
        if (arr[i].type == P_BOX) BakeBox(&arr[i], i);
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
    rlSetTexture(atlas.id);
    rlBegin(RL_TRIANGLES);
    for (int i = 0; i < bk.n; i++) {
        rlColor4ub(bk.c[i * 3], bk.c[i * 3 + 1], bk.c[i * 3 + 2], 255);
        rlTexCoord2f(bk.uv[i * 2], bk.uv[i * 2 + 1]);
        rlVertex3f(bk.v[i * 3], bk.v[i * 3 + 1], bk.v[i * 3 + 2]);
    }
    rlEnd();
    rlSetTexture(0);
}

/* kulit hitam silinder/kerucut: hanya sisi belakang yang digambar */
static void DrawHullBaked(void)
{
    if (bkHull.n < 3) return;
    rlSetCullFace(RL_CULL_FACE_FRONT);
    rlEnableBackfaceCulling();
    rlSetTexture(0);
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
    p.tex = 0;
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

/* tempel salinan bagian terpilih tepat di sisinya (ukuran sama -> garis sambungan otomatis hilang) */
static void AttachSide(int dir)
{
    if (selected < 0 || selected >= partCount) { snprintf(status, sizeof status, "Pilih bagian dulu"); return; }
    if (partCount >= MAX_PARTS) { snprintf(status, sizeof status, "Penuh (%d bagian)", MAX_PARTS); return; }
    Part p = parts[selected];
    Vector3 ax = Rot(&p, (Vector3){ 1, 0, 0 });
    Vector3 ay = Rot(&p, (Vector3){ 0, 1, 0 });
    Vector3 az = Rot(&p, (Vector3){ 0, 0, 1 });
    float sx = p.w, sy = p.h, sz = (p.type == P_BOX || p.type == P_CYL) ? p.d : 0.05f;
    Vector3 off = { 0, 0, 0 };
    switch (dir) {
        case 0: off = vmul(ax, -sx); break;   /* kiri */
        case 1: off = vmul(ax, sx); break;    /* kanan */
        case 2: off = vmul(ay, sy); break;    /* atas */
        case 3: off = vmul(ay, -sy); break;   /* bawah */
        case 4: off = vmul(az, sz); break;    /* depan */
        default: off = vmul(az, -sz); break;  /* belakang */
    }
    p.pos = vadd(p.pos, off);
    p.seed = GetRandomValue(1, 99999);
    parts[partCount] = p;
    selected = partCount++;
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
    unsigned hdr[3] = { BIN_MAGIC, 2u, (unsigned)partCount };
    memcpy(binBuf, hdr, 12);
    memcpy(binBuf + 12, parts, (size_t)partCount * sizeof(Part));
    return 12 + partCount * (int)sizeof(Part);
}

static bool ParseBin(const unsigned char *d, int len, Part *out, int *outCount)
{
    if (len < 12) return false;
    unsigned hdr[3];
    memcpy(hdr, d, 12);
    if (hdr[0] != BIN_MAGIC || (hdr[1] != 1u && hdr[1] != 2u) || hdr[2] > MAX_PARTS) return false;
    if (len < 12 + (int)(hdr[2] * sizeof(Part))) return false;
    int n = (int)hdr[2];
    memcpy(out, d + 12, (size_t)n * sizeof(Part));
    for (int i = 0; i < n; i++) {
        if (hdr[1] == 1u) out[i].tex = 0; /* berkas lama: kolom ini dulu dipakai coretan */
        Sanitize(&out[i]);
    }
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
    return strcmp(name, WORK_ID) == 0 || strcmp(name, WORLD_ID) == 0 || strcmp(name, "pengaturan") == 0 ||
           strncmp(name, "save", 4) == 0;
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
    m.texcoords = (float *)MemAlloc((unsigned)n * 2 * sizeof(float));
    for (int i = 0; i < n; i++) {
        m.texcoords[i * 2] = t->uv[i * 2];
        m.texcoords[i * 2 + 1] = t->uv[i * 2 + 1];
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
            free(tmp.v); free(tmp.c); free(tmp.uv); free(th.v); free(th.c); free(th.uv);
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
        free(tmp.v); free(tmp.c); free(tmp.uv); free(th.v); free(th.c); free(th.uv);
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
    p.tex = 0;
    p.seed = seed;
    p.outline = 1;
    return p;
}

static void FreeProto(Proto *pr)
{
    if (!pr->ok) return;
    for (int k = 0; k < 3; k++) {
        UnloadMesh(pr->mesh[k]);
        if (pr->hasHull) UnloadMesh(pr->hull[k]);
    }
    pr->ok = 0;
    pr->hasHull = 0;
}

static void MakePlayer(void)
{
    FreeProto(&playerProto);
    FreeProto(&pLeg);
    FreeProto(&pArm);
    playerOk = false;
    Part body[3];
    body[0] = MkBox(0, 0.85f, 0, 0.5f, 0.7f, 0.28f, 235, 11);      /* badan */
    body[1] = MkBox(0, 1.45f, 0, 0.38f, 0.38f, 0.34f, 255, 12);    /* kepala */
    body[2] = MkBox(0, 1.42f, 0.2f, 0.08f, 0.08f, 0.1f, 255, 13);  /* hidung (depan) */
    MakeProto(&playerProto, "pemain", body, 3);
    Part leg = MkBox(0, -0.25f, 0, 0.2f, 0.5f, 0.22f, 220, 14);    /* poros di pinggul */
    MakeProto(&pLeg, "kaki", &leg, 1);
    Part arm = MkBox(0, -0.3f, 0, 0.14f, 0.6f, 0.16f, 245, 16);    /* poros di bahu */
    MakeProto(&pArm, "lengan", &arm, 1);
    playerOk = playerProto.ok && pLeg.ok && pArm.ok;
}

static Part MkCyl(float x, float y, float z, float w, float h, float d, int sides, float top, int gray, int seed)
{
    Part p = MkBox(x, y, z, w, h, d, gray, seed);
    p.type = P_CYL;
    p.sides = sides;
    p.radius = top;
    return p;
}

static void AddPartsArray(const Part *arr, int n)
{
    if (partCount + n > MAX_PARTS) { snprintf(status, sizeof status, "Ruang bagian kurang"); return; }
    for (int i = 0; i < n; i++) parts[partCount++] = arr[i];
    selected = partCount - 1;
    editEdge = 0;
}

static void AddPresetTree(void)
{
    float x = roundf(camTarget.x), z = roundf(camTarget.z);
    Part a[4];
    a[0] = MkCyl(x, 0.6f, z, 0.35f, 1.2f, 0.35f, 8, 0.8f, 235, 21);   /* batang */
    a[1] = MkCyl(x, 1.75f, z, 1.9f, 1.5f, 1.9f, 10, 0.0f, 250, 22);   /* tajuk bawah */
    a[2] = MkCyl(x, 2.45f, z, 1.5f, 1.3f, 1.5f, 10, 0.0f, 245, 23);
    a[3] = MkCyl(x, 3.05f, z, 1.0f, 1.1f, 1.0f, 10, 0.0f, 240, 24);
    AddPartsArray(a, 4);
}

static void AddPresetHouse(void)
{
    float x = roundf(camTarget.x), z = roundf(camTarget.z);
    Part a[7];
    a[0] = MkBox(x, 0.1f, z, 4.4f, 0.2f, 4.0f, 230, 31);            /* lantai */
    a[1] = MkBox(x, 1.4f, z + 1.9f, 4.0f, 2.4f, 0.2f, 250, 32);     /* dinding depan */
    a[2] = MkBox(x, 1.4f, z - 1.9f, 4.0f, 2.4f, 0.2f, 250, 33);     /* belakang */
    a[3] = MkBox(x - 1.9f, 1.4f, z, 0.2f, 2.4f, 3.6f, 250, 34);     /* kiri */
    a[4] = MkBox(x + 1.9f, 1.4f, z, 0.2f, 2.4f, 3.6f, 250, 35);     /* kanan */
    a[5] = MkCyl(x, 3.4f, z, 6.2f, 1.6f, 6.2f, 4, 0.0f, 235, 36);   /* atap limas */
    a[5].ry = 45.0f;
    a[6] = MkBox(x, 1.05f, z + 2.03f, 0.9f, 1.7f, 0.12f, 220, 37);  /* pintu */
    AddPartsArray(a, 7);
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

/* ---- matriks kecil (kolom-utama, sama seperti struct Matrix raylib) ---- */
static Matrix MatMul(Matrix a, Matrix b)
{
    float A[16] = { a.m0, a.m1, a.m2, a.m3, a.m4, a.m5, a.m6, a.m7, a.m8, a.m9, a.m10, a.m11, a.m12, a.m13, a.m14, a.m15 };
    float B[16] = { b.m0, b.m1, b.m2, b.m3, b.m4, b.m5, b.m6, b.m7, b.m8, b.m9, b.m10, b.m11, b.m12, b.m13, b.m14, b.m15 };
    float C[16];
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++) {
            float sum = 0;
            for (int k = 0; k < 4; k++) sum += A[k * 4 + row] * B[col * 4 + k];
            C[col * 4 + row] = sum;
        }
    Matrix r = { C[0], C[4], C[8], C[12], C[1], C[5], C[9], C[13], C[2], C[6], C[10], C[14], C[3], C[7], C[11], C[15] };
    return r;
}

static Matrix MTrans(float x, float y, float z)
{
    Matrix m = { 0 };
    m.m0 = 1; m.m5 = 1; m.m10 = 1; m.m15 = 1;
    m.m12 = x; m.m13 = y; m.m14 = z;
    return m;
}

static Matrix MRotX(float a)
{
    float c = cosf(a), sn = sinf(a);
    Matrix m = { 0 };
    m.m0 = 1; m.m5 = c; m.m6 = sn; m.m9 = -sn; m.m10 = c; m.m15 = 1;
    return m;
}

static Matrix MRotY(float a)
{
    float c = cosf(a), sn = sinf(a);
    Matrix m = { 0 };
    m.m0 = c; m.m2 = -sn; m.m8 = sn; m.m10 = c; m.m5 = 1; m.m15 = 1;
    return m;
}

/* pemain: badan + dua kaki + dua lengan yang berayun saat berjalan */
static void DrawPlayer(float x, float y, float z, float yaw, float swing)
{
    Matrix base = MatMul(MTrans(x, y, z), MRotY(yaw));
    DrawMesh(playerProto.mesh[wobbleFrame], matDef, base);
    DrawMesh(pLeg.mesh[wobbleFrame], matDef, MatMul(base, MatMul(MTrans(-0.13f, 0.5f, 0), MRotX(swing))));
    DrawMesh(pLeg.mesh[wobbleFrame], matDef, MatMul(base, MatMul(MTrans(0.13f, 0.5f, 0), MRotX(-swing))));
    DrawMesh(pArm.mesh[wobbleFrame], matDef, MatMul(base, MatMul(MTrans(-0.36f, 1.15f, 0), MRotX(-swing))));
    DrawMesh(pArm.mesh[wobbleFrame], matDef, MatMul(base, MatMul(MTrans(0.36f, 1.15f, 0), MRotX(swing))));
}

/* apakah objek perlu digambar: dekat, tidak tersembunyi, tidak di belakang kamera */
static int InstVisible(const Inst *in, const unsigned char *hid, int i, Vector3 center, float maxd, float *d2out)
{
    if (in->proto < 0 || (hid && hid[i])) return 0;
    float dx = in->x - center.x, dz = in->z - center.z;
    float d2 = dx * dx + dz * dz;
    if (d2 > maxd * maxd) return 0;
    const Proto *pr = &protos[in->proto];
    float marg = (pr->radius + vlen(pr->center)) * in->s;
    Vector3 d = { in->x - gCamPos.x, in->y - gCamPos.y, in->z - gCamPos.z };
    if (vdot(d, gCamDir) < -marg) return 0;
    *d2out = d2;
    return 1;
}

static void DrawInstancesNear(const Inst *arr, int cnt, const unsigned char *hid, Vector3 center, float maxd)
{
    float d2;
    for (int i = 0; i < cnt; i++) {
        if (!InstVisible(&arr[i], hid, i, center, maxd, &d2)) continue;
        const Inst *in = &arr[i];
        DrawProto(&protos[in->proto], in->x, in->y, in->z, in->ry * DEG2RAD, in->s);
    }
    /* putaran kedua: kulit hitam silinder/kerucut (hanya sisi belakang). Objek jauh dilewati. */
    rlSetCullFace(RL_CULL_FACE_FRONT);
    rlEnableBackfaceCulling();
    for (int i = 0; i < cnt; i++) {
        if (!InstVisible(&arr[i], hid, i, center, maxd, &d2)) continue;
        if (d2 > 625.0f) continue;
        const Inst *in = &arr[i];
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

/* ======================= kabut putih & bayangan bulat ======================= */
static const char *FOG_VS =
#if defined(__EMSCRIPTEN__)
    "#version 100\n"
    "attribute vec3 vertexPosition;\n"
    "attribute vec2 vertexTexCoord;\n"
    "attribute vec4 vertexColor;\n"
    "uniform mat4 mvp;\n"
    "uniform float fogStart;\n"
    "uniform float fogEnd;\n"
    "varying vec2 fragTexCoord;\n"
    "varying vec4 fragColor;\n"
    "varying float fogF;\n"
    "void main()\n"
    "{\n"
    "    fragTexCoord = vertexTexCoord;\n"
    "    fragColor = vertexColor;\n"
    "    gl_Position = mvp*vec4(vertexPosition, 1.0);\n"
    "    fogF = clamp((gl_Position.w - fogStart)/(fogEnd - fogStart), 0.0, 1.0);\n"
    "}\n";
#else
    "#version 330\n"
    "in vec3 vertexPosition;\n"
    "in vec2 vertexTexCoord;\n"
    "in vec4 vertexColor;\n"
    "uniform mat4 mvp;\n"
    "uniform float fogStart;\n"
    "uniform float fogEnd;\n"
    "out vec2 fragTexCoord;\n"
    "out vec4 fragColor;\n"
    "out float fogF;\n"
    "void main()\n"
    "{\n"
    "    fragTexCoord = vertexTexCoord;\n"
    "    fragColor = vertexColor;\n"
    "    gl_Position = mvp*vec4(vertexPosition, 1.0);\n"
    "    fogF = clamp((gl_Position.w - fogStart)/(fogEnd - fogStart), 0.0, 1.0);\n"
    "}\n";
#endif

static const char *FOG_FS =
#if defined(__EMSCRIPTEN__)
    "#version 100\n"
    "precision mediump float;\n"
    "varying vec2 fragTexCoord;\n"
    "varying vec4 fragColor;\n"
    "varying float fogF;\n"
    "uniform sampler2D texture0;\n"
    "uniform vec3 paperColor;\n"
    "void main()\n"
    "{\n"
    "    vec4 t = texture2D(texture0, fragTexCoord);\n"
    "    vec3 c = t.rgb*fragColor.rgb;\n"
    "    gl_FragColor = vec4(mix(c, paperColor, fogF), 1.0);\n"
    "}\n";
#else
    "#version 330\n"
    "in vec2 fragTexCoord;\n"
    "in vec4 fragColor;\n"
    "in float fogF;\n"
    "uniform sampler2D texture0;\n"
    "uniform vec3 paperColor;\n"
    "out vec4 finalColor;\n"
    "void main()\n"
    "{\n"
    "    vec4 t = texture(texture0, fragTexCoord);\n"
    "    vec3 c = t.rgb*fragColor.rgb;\n"
    "    finalColor = vec4(mix(c, paperColor, fogF), 1.0);\n"
    "}\n";
#endif

static void InitFog(void)
{
    fogShader = LoadShaderFromMemory(FOG_VS, FOG_FS);
    fogOk = (fogShader.id != 0 && fogShader.id != rlGetShaderIdDefault());
    if (fogOk) {
        locFogS = GetShaderLocation(fogShader, "fogStart");
        locFogE = GetShaderLocation(fogShader, "fogEnd");
        locPaper = GetShaderLocation(fogShader, "paperColor");
        matDef.shader = fogShader;
    }
}

static void SetFog(float startD, float endD)
{
    if (!fogOk) return;
    float paper[3] = { 236.0f / 255.0f, 233.0f / 255.0f, 224.0f / 255.0f };
    SetShaderValue(fogShader, locFogS, &startD, SHADER_UNIFORM_FLOAT);
    SetShaderValue(fogShader, locFogE, &endD, SHADER_UNIFORM_FLOAT);
    SetShaderValue(fogShader, locPaper, paper, SHADER_UNIFORM_VEC3);
}

/* bayangan bulat di tanah di bawah rakitan yang cukup tinggi */
static void DrawBlobsNear(const Inst *arr, int cnt, const unsigned char *hid, Vector3 center, float maxd)
{
    for (int i = 0; i < cnt; i++) {
        const Inst *in = &arr[i];
        if (in->proto < 0 || (hid && hid[i])) continue;
        float dx = in->x - center.x, dz = in->z - center.z;
        if (dx * dx + dz * dz > maxd * maxd) continue;
        const Proto *pr = &protos[in->proto];
        if (in->y + pr->maxy * in->s < 0.4f) continue;
        float a = in->ry * DEG2RAD, c = cosf(a), sn = sinf(a);
        float cx = in->x + (pr->center.x * c + pr->center.z * sn) * in->s;
        float cz = in->z + (-pr->center.x * sn + pr->center.z * c) * in->s;
        float r = 0.5f * fmaxf(pr->maxx - pr->minx, pr->maxz - pr->minz) * in->s * 0.8f;
        DrawCylinder((Vector3){ cx, 0.004f, cz }, r, r, 0.002f, 20, (Color){ 20, 20, 20, 40 });
    }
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

/* tempel salinan objek terpilih tepat di sisinya (untuk menyusun dinding, jalan, dll) */
static void AttachInst(int dir)
{
    if (instSel < 0 || instSel >= instCount) { snprintf(status, sizeof status, "Pilih objek dulu"); return; }
    if (instCount >= MAX_INST) { snprintf(status, sizeof status, "Dunia penuh (%d)", MAX_INST); return; }
    Inst in = insts[instSel];
    if (in.proto < 0) return;
    const Proto *pr = &protos[in.proto];
    float a = in.ry * DEG2RAD, c = cosf(a), sn = sinf(a);
    float w = (pr->maxx - pr->minx) * in.s, h = (pr->maxy - pr->miny) * in.s, d = (pr->maxz - pr->minz) * in.s;
    float axx = c, axz = -sn, azx = sn, azz = c; /* sumbu X dan Z lokal di dunia */
    switch (dir) {
        case 0: in.x -= axx * w; in.z -= axz * w; break;
        case 1: in.x += axx * w; in.z += axz * w; break;
        case 2: in.y += h; break;
        case 3: in.y -= h; break;
        case 4: in.x += azx * d; in.z += azz * d; break;
        default: in.x -= azx * d; in.z -= azz * d; break;
    }
    insts[instCount] = in;
    instSel = instCount++;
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

/* ======================= suara ======================= */
static Sound MakeBlip(float f0, float f1, float dur, float vol)
{
    int sr = 22050;
    int n = (int)(sr * dur);
    short *d = (short *)MemAlloc((unsigned)n * sizeof(short));
    float phase = 0;
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)n;
        float f = f0 + (f1 - f0) * t;
        phase += 2.0f * PI * f / (float)sr;
        d[i] = (short)(sinf(phase) * (1.0f - t) * vol * 30000.0f);
    }
    Wave w = { (unsigned)n, (unsigned)sr, 16, 1, d };
    Sound snd = LoadSoundFromWave(w);
    MemFree(d);
    return snd;
}

static void AddSfx(const char *name, Sound snd)
{
    if (sfxCount >= MAX_SFX) return;
    strncpy(sfxName[sfxCount], name, 19);
    sfxName[sfxCount][19] = 0;
    sfx[sfxCount++] = snd;
}

static void InitSfx(void)
{
    audioOk = IsAudioDeviceReady() ? 1 : 0;
    if (!audioOk) return;
    AddSfx("klik", MakeBlip(900, 600, 0.06f, 0.5f));
    AddSfx("pintu", MakeBlip(180, 90, 0.25f, 0.7f));
    AddSfx("ambil", MakeBlip(600, 1200, 0.18f, 0.6f));
    AddSfx("lompat", MakeBlip(300, 600, 0.15f, 0.5f));
    AddSfx("pesan", MakeBlip(700, 700, 0.08f, 0.4f));
    AddSfx("langkah", MakeBlip(120, 80, 0.05f, 0.3f));
    SetMasterVolume(cfg.volume);
}

static void PlaySfx(const char *name)
{
    if (!audioOk) return;
    for (int i = 0; i < sfxCount; i++)
        if (strcmp(sfxName[i], name) == 0) { PlaySound(sfx[i]); return; }
    const char *path = TextFormat("assets/sfx/%s.wav", name);
    if (sfxCount < MAX_SFX && FileExists(path)) {
        AddSfx(name, LoadSound(path));
        PlaySound(sfx[sfxCount - 1]);
    }
}

static void PlayMusicFile(const char *file)
{
    if (!audioOk) return;
    if (bgmOk) { StopMusicStream(bgm); UnloadMusicStream(bgm); bgmOk = 0; }
    const char *path = TextFormat("assets/%s", file);
    if (!FileExists(path)) { snprintf(status, sizeof status, "Musik tidak ada: %s", path); return; }
    bgm = LoadMusicStream(path);
    bgm.looping = true;
    PlayMusicStream(bgm);
    bgmOk = 1;
}

static void StopMusicFile(void)
{
    if (bgmOk) { StopMusicStream(bgm); UnloadMusicStream(bgm); bgmOk = 0; }
}

/* ======================= permainan: pesan, tas, bendera ======================= */
static void PushMsg(const char *who, const char *text)
{
    if (msgCount >= MAX_MSG) return;
    strncpy(msgQ[msgCount].who, who, 23);
    msgQ[msgCount].who[23] = 0;
    strncpy(msgQ[msgCount].text, text, 199);
    msgQ[msgCount].text[199] = 0;
    msgCount++;
}

static void PopMsg(void)
{
    if (msgCount <= 0) return;
    memmove(&msgQ[0], &msgQ[1], (size_t)(msgCount - 1) * sizeof(Msg));
    msgCount--;
}

static int HasItem(const char *n)
{
    for (int i = 0; i < invCount; i++) if (strcmp(invItems[i], n) == 0) return 1;
    return 0;
}

static void GiveItem(const char *n)
{
    if (HasItem(n) || invCount >= MAX_ITEMS) return;
    strncpy(invItems[invCount], n, 23);
    invItems[invCount][23] = 0;
    invCount++;
}

static void TakeItem(const char *n)
{
    for (int i = 0; i < invCount; i++)
        if (strcmp(invItems[i], n) == 0) {
            for (int k = i; k < invCount - 1; k++) strcpy(invItems[k], invItems[k + 1]);
            invCount--;
            return;
        }
}

static double GetFlag(const char *k)
{
    for (int i = 0; i < flagCount; i++) if (strcmp(flags[i].key, k) == 0) return flags[i].val;
    return 0.0;
}

static void SetFlag(const char *k, double v)
{
    for (int i = 0; i < flagCount; i++) if (strcmp(flags[i].key, k) == 0) { flags[i].val = v; return; }
    if (flagCount >= MAX_FLAGS) return;
    strncpy(flags[flagCount].key, k, 23);
    flags[flagCount].key[23] = 0;
    flags[flagCount].val = v;
    flagCount++;
}

/* ======================= tween putaran & NPC ======================= */
static void StartTween(int inst, float to, float dur)
{
    int k = -1;
    for (int i = 0; i < tweenCount; i++) if (tweens[i].inst == inst) k = i;
    if (k < 0) {
        if (tweenCount >= MAX_TWEEN) { rinst[inst].ry = to; return; }
        k = tweenCount++;
    }
    tweens[k].inst = inst;
    tweens[k].from = rinst[inst].ry;
    tweens[k].to = to;
    tweens[k].t = 0;
    tweens[k].dur = dur < 0.01f ? 0.01f : dur;
}

static void UpdateTweens(float dt)
{
    for (int i = 0; i < tweenCount; ) {
        Tween *tw = &tweens[i];
        tw->t += dt;
        float k = tw->t / tw->dur;
        if (k > 1.0f) k = 1.0f;
        float sm = k * k * (3.0f - 2.0f * k);
        rinst[tw->inst].ry = tw->from + (tw->to - tw->from) * sm;
        if (k >= 1.0f) tweens[i] = tweens[--tweenCount];
        else i++;
    }
}

static void ToLocal(const Inst *in, float px, float pz, float *lx, float *lz)
{
    float a = in->ry * DEG2RAD, c = cosf(a), sn = sinf(a);
    float dx = px - in->x, dz = pz - in->z;
    *lx = (dx * c - dz * sn) / in->s;
    *lz = (dx * sn + dz * c) / in->s;
}

/* apakah titik (x,z) dengan jari-jari r menabrak objek yang cukup tinggi? */
static int BlockedAt(float x, float z, float r, float feetY, int ignore)
{
    for (int i = 0; i < rcount; i++) {
        if (i == ignore || rhidden[i]) continue;
        const Inst *in = &rinst[i];
        if (in->proto < 0) continue;
        const Proto *pr = &protos[in->proto];
        float top = in->y + pr->maxy * in->s, bot = in->y + pr->miny * in->s;
        if (top < feetY + STEP_H || bot > feetY + 1.4f) continue;
        float lx, lz;
        ToLocal(in, x, z, &lx, &lz);
        float rr = r / in->s;
        if (lx > pr->minx - rr && lx < pr->maxx + rr && lz > pr->minz - rr && lz < pr->maxz + rr) return 1;
    }
    return 0;
}

static float RandF(void) { return (float)GetRandomValue(0, 10000) / 10000.0f; }

static void AddNpc(int inst, float radius, float speed)
{
    int k = -1;
    for (int i = 0; i < npcCount; i++) if (npcs[i].inst == inst) k = i;
    if (k < 0) {
        if (npcCount >= MAX_NPC) return;
        k = npcCount++;
        memset(&npcs[k], 0, sizeof(Npc));
        npcs[k].inst = inst;
        npcs[k].homeX = rinst[inst].x;
        npcs[k].homeZ = rinst[inst].z;
        npcs[k].y0 = rinst[inst].y;
    }
    npcs[k].radius = radius;
    npcs[k].speed = speed;
}

static void UpdateNpcs(float dt)
{
    for (int i = 0; i < npcCount; i++) {
        Npc *n = &npcs[i];
        Inst *in = &rinst[n->inst];
        if (rhidden[n->inst]) continue;
        n->t += dt;
        if (n->wait > 0) { n->wait -= dt; in->y = n->y0; continue; }
        if (!n->hasTarget) {
            float a = RandF() * 2.0f * PI, rad = sqrtf(RandF()) * n->radius;
            n->tx = n->homeX + cosf(a) * rad;
            n->tz = n->homeZ + sinf(a) * rad;
            n->hasTarget = 1;
        }
        float dx = n->tx - in->x, dz = n->tz - in->z;
        float d = sqrtf(dx * dx + dz * dz);
        if (d < 0.15f) { n->hasTarget = 0; n->wait = 1.0f + RandF() * 2.5f; continue; }
        float stp = n->speed * dt;
        float nx = in->x + dx / d * stp, nz = in->z + dz / d * stp;
        float pdx = nx - pl.x, pdz = nz - pl.z;
        if (BlockedAt(nx, nz, 0.3f, n->y0, n->inst) || pdx * pdx + pdz * pdz < 0.5f) {
            n->hasTarget = 0;
            n->wait = 0.5f;
            continue;
        }
        in->x = nx;
        in->z = nz;
        in->ry = atan2f(dx, dz) * (180.0f / PI);
        in->y = n->y0 + fabsf(sinf(n->t * 8.0f)) * 0.04f;
    }
}

/* ======================= fisika pemain: tanah, tangga, tabrakan ======================= */
/* tinggi permukaan tertinggi di bawah (px,pz) yang masih bisa dinaiki dari ketinggian kaki feetY */
static float GroundAtRT(float px, float pz, float feetY)
{
    float g = 0.0f;
    for (int i = 0; i < rcount; i++) {
        if (rhidden[i]) continue;
        const Inst *in = &rinst[i];
        if (in->proto < 0) continue;
        const Proto *pr = &protos[in->proto];
        float top = in->y + pr->maxy * in->s;
        if (top > feetY + STEP_H || top <= g) continue;
        float lx, lz;
        ToLocal(in, px, pz, &lx, &lz);
        if (lx < pr->minx || lx > pr->maxx || lz < pr->minz || lz > pr->maxz) continue;
        g = top;
    }
    return g;
}

/* pemain (lingkaran) vs kotak pembatas objek; yang rendah (lantai, anak tangga) bisa dinaiki */
static void CollidePlayer(void)
{
    const float R = 0.3f;
    for (int i = 0; i < rcount; i++) {
        if (rhidden[i]) continue;
        const Inst *in = &rinst[i];
        if (in->proto < 0) continue;
        const Proto *pr = &protos[in->proto];
        float top = in->y + pr->maxy * in->s, bot = in->y + pr->miny * in->s;
        if (top < pl.y + STEP_H || bot > pl.y + 1.4f) continue;
        float a = in->ry * DEG2RAD, c = cosf(a), sn = sinf(a);
        float lx, lz;
        ToLocal(in, pl.x, pl.z, &lx, &lz);
        float r = R / in->s;
        float x0 = pr->minx - r, x1 = pr->maxx + r, z0 = pr->minz - r, z1 = pr->maxz + r;
        if (lx < x0 || lx > x1 || lz < z0 || lz > z1) continue;
        float pxl = lx - x0, pxr = x1 - lx, pzl = lz - z0, pzr = z1 - lz;
        float mn = fminf(fminf(pxl, pxr), fminf(pzl, pzr));
        if (mn == pxl) lx = x0; else if (mn == pxr) lx = x1; else if (mn == pzl) lz = z0; else lz = z1;
        lx *= in->s; lz *= in->s;
        pl.x = in->x + lx * c + lz * sn;
        pl.z = in->z - lx * sn + lz * c;
    }
}

/* ======================= interaksi ======================= */
static int IsInteractive(const char *name)
{
    for (int i = 0; i < interactCount; i++) if (strstr(name, interactNames[i])) return 1;
    return 0;
}

static int FindNearInteractive(void)
{
    int best = -1;
    float bd = 2.4f * 2.4f;
    for (int i = 0; i < rcount; i++) {
        if (rhidden[i]) continue;
        const Inst *in = &rinst[i];
        if (in->proto < 0 || !IsInteractive(in->name)) continue;
        const Proto *pr = &protos[in->proto];
        float lx, lz;
        ToLocal(in, pl.x, pl.z, &lx, &lz);
        float cx = lx < pr->minx ? pr->minx : (lx > pr->maxx ? pr->maxx : lx);
        float cz = lz < pr->minz ? pr->minz : (lz > pr->maxz ? pr->maxz : lz);
        float dxl = (lx - cx) * in->s, dzl = (lz - cz) * in->s;
        float d2 = dxl * dxl + dzl * dzl;
        if (d2 < bd) { bd = d2; best = i; }
    }
    return best;
}

/* ======================= skrip Lua ======================= */
static const char *DEFAULT_SCRIPT =
    "-- Skrip game (Lua). Ubah sesukamu, lalu muat lewat tombol 'Muat skrip' di mode Dunia.\n"
    "function on_start()\n"
    "  interactive('pintu'); interactive('peti'); interactive('npc'); interactive('kunci')\n"
    "  quest('Jelajahi dunia dan bicara dengan penduduk')\n"
    "  for i = 1, count() do\n"
    "    if objname(i):find('npc') then npc(i, 3, 1.0) end\n"
    "  end\n"
    "end\n"
    "\n"
    "function on_interact(name, obj)\n"
    "  if name:find('pintu') then\n"
    "    local k = 'pintu' .. obj\n"
    "    local buka = getflag(k) == 0\n"
    "    setflag(k, buka and 1 or 0)\n"
    "    rot(obj, buka and 90 or 0, 0.6)\n"
    "    play('pintu')\n"
    "  elseif name:find('peti') then\n"
    "    local k = 'peti' .. obj\n"
    "    if getflag(k) == 0 then\n"
    "      setflag(k, 1); give('Koin'); play('ambil')\n"
    "      say('', 'Kamu menemukan sebuah Koin!')\n"
    "    else\n"
    "      say('', 'Peti ini sudah kosong.')\n"
    "    end\n"
    "  elseif name:find('kunci') then\n"
    "    give('Kunci'); play('ambil'); hide(obj)\n"
    "    say('', 'Kamu mengambil kunci.')\n"
    "  elseif name:find('npc') then\n"
    "    face(obj); play('pesan')\n"
    "    if has('Koin') then\n"
    "      say('Penduduk', 'Wah, kamu punya Koin! Beruntung sekali.')\n"
    "    else\n"
    "      say('Penduduk', 'Halo! Cari peti di sekitar sini, siapa tahu ada isinya.')\n"
    "    end\n"
    "  end\n"
    "end\n";

static int Lidx(lua_State *L, int arg)
{
    int i = (int)luaL_checkinteger(L, arg) - 1;
    if (i < 0 || i >= rcount) luaL_error(L, "objek %d tidak ada (1..%d)", i + 1, rcount);
    return i;
}

static int l_say(lua_State *L) { PushMsg(luaL_optstring(L, 1, ""), luaL_checkstring(L, 2)); return 0; }
static int l_give(lua_State *L) { GiveItem(luaL_checkstring(L, 1)); return 0; }
static int l_take(lua_State *L) { TakeItem(luaL_checkstring(L, 1)); return 0; }
static int l_has(lua_State *L) { lua_pushboolean(L, HasItem(luaL_checkstring(L, 1))); return 1; }
static int l_setflag(lua_State *L) { SetFlag(luaL_checkstring(L, 1), luaL_checknumber(L, 2)); return 0; }
static int l_getflag(lua_State *L) { lua_pushnumber(L, GetFlag(luaL_checkstring(L, 1))); return 1; }
static int l_quest(lua_State *L)
{
    strncpy(questText, luaL_checkstring(L, 1), sizeof questText - 1);
    questText[sizeof questText - 1] = 0;
    return 0;
}
static int l_play(lua_State *L) { PlaySfx(luaL_checkstring(L, 1)); return 0; }
static int l_music(lua_State *L) { PlayMusicFile(luaL_checkstring(L, 1)); return 0; }
static int l_count(lua_State *L) { lua_pushinteger(L, rcount); return 1; }
static int l_objname(lua_State *L) { lua_pushstring(L, rinst[Lidx(L, 1)].name); return 1; }
static int l_pos(lua_State *L)
{
    int i = Lidx(L, 1);
    lua_pushnumber(L, rinst[i].x); lua_pushnumber(L, rinst[i].y); lua_pushnumber(L, rinst[i].z);
    return 3;
}
static int l_setpos(lua_State *L)
{
    int i = Lidx(L, 1);
    rinst[i].x = (float)luaL_checknumber(L, 2);
    rinst[i].y = (float)luaL_checknumber(L, 3);
    rinst[i].z = (float)luaL_checknumber(L, 4);
    return 0;
}
static int l_rot(lua_State *L)
{
    int i = Lidx(L, 1);
    float deg = (float)luaL_checknumber(L, 2);
    float sec = (float)luaL_optnumber(L, 3, 0.0);
    if (sec <= 0.0f) rinst[i].ry = deg;
    else StartTween(i, deg, sec);
    return 0;
}
static int l_face(lua_State *L)
{
    int i = Lidx(L, 1);
    rinst[i].ry = atan2f(pl.x - rinst[i].x, pl.z - rinst[i].z) * (180.0f / PI);
    return 0;
}
static int l_hide(lua_State *L)
{
    int i = Lidx(L, 1);
    rhidden[i] = lua_isnone(L, 2) ? 1 : (unsigned char)lua_toboolean(L, 2);
    return 0;
}
static int l_npc(lua_State *L)
{
    AddNpc(Lidx(L, 1), (float)luaL_optnumber(L, 2, 3.0), (float)luaL_optnumber(L, 3, 1.0));
    return 0;
}
static int l_playerpos(lua_State *L)
{
    lua_pushnumber(L, pl.x); lua_pushnumber(L, pl.y); lua_pushnumber(L, pl.z);
    return 3;
}
static int l_dist(lua_State *L)
{
    int i = Lidx(L, 1);
    float dx = pl.x - rinst[i].x, dz = pl.z - rinst[i].z;
    lua_pushnumber(L, sqrtf(dx * dx + dz * dz));
    return 1;
}
static int l_interactive(lua_State *L)
{
    const char *n = luaL_checkstring(L, 1);
    if (interactCount < MAX_NAMES) {
        strncpy(interactNames[interactCount], n, 23);
        interactNames[interactCount][23] = 0;
        interactCount++;
    }
    return 0;
}
static int l_find(lua_State *L)
{
    const char *sub = luaL_checkstring(L, 1);
    int nth = (int)luaL_optinteger(L, 2, 1);
    for (int i = 0; i < rcount; i++)
        if (strstr(rinst[i].name, sub) && --nth == 0) { lua_pushinteger(L, i + 1); return 1; }
    lua_pushnil(L);
    return 1;
}

static void LuaHookFn(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    luaL_error(L, "skrip terlalu lama (loop tak berujung?)");
}

static void LuaReport(void)
{
    const char *m = lua_tostring(LS, -1);
    snprintf(status, sizeof status, "Lua: %.80s", m ? m : "error");
    PushMsg("Skrip", m ? m : "error");
    lua_pop(LS, 1);
}

static void LuaInit(const char *src)
{
    if (LS) { lua_close(LS); LS = NULL; }
    LS = luaL_newstate();
    if (!LS) return;
    luaL_requiref(LS, "_G", luaopen_base, 1); lua_pop(LS, 1);
    luaL_requiref(LS, LUA_TABLIBNAME, luaopen_table, 1); lua_pop(LS, 1);
    luaL_requiref(LS, LUA_STRLIBNAME, luaopen_string, 1); lua_pop(LS, 1);
    luaL_requiref(LS, LUA_MATHLIBNAME, luaopen_math, 1); lua_pop(LS, 1);
    luaL_requiref(LS, LUA_UTF8LIBNAME, luaopen_utf8, 1); lua_pop(LS, 1);
    lua_pushnil(LS); lua_setglobal(LS, "dofile");
    lua_pushnil(LS); lua_setglobal(LS, "loadfile");
    lua_register(LS, "say", l_say);
    lua_register(LS, "give", l_give);
    lua_register(LS, "take", l_take);
    lua_register(LS, "has", l_has);
    lua_register(LS, "setflag", l_setflag);
    lua_register(LS, "getflag", l_getflag);
    lua_register(LS, "quest", l_quest);
    lua_register(LS, "play", l_play);
    lua_register(LS, "music", l_music);
    lua_register(LS, "count", l_count);
    lua_register(LS, "objname", l_objname);
    lua_register(LS, "pos", l_pos);
    lua_register(LS, "setpos", l_setpos);
    lua_register(LS, "rot", l_rot);
    lua_register(LS, "face", l_face);
    lua_register(LS, "hide", l_hide);
    lua_register(LS, "npc", l_npc);
    lua_register(LS, "playerpos", l_playerpos);
    lua_register(LS, "dist", l_dist);
    lua_register(LS, "interactive", l_interactive);
    lua_register(LS, "find", l_find);
    lua_sethook(LS, LuaHookFn, LUA_MASKCOUNT, 5000000);
    if (luaL_loadstring(LS, src) != LUA_OK || lua_pcall(LS, 0, 0, 0) != LUA_OK) LuaReport();
}

static void LuaOnStart(void)
{
    if (!LS) return;
    lua_getglobal(LS, "on_start");
    if (!lua_isfunction(LS, -1)) { lua_pop(LS, 1); return; }
    lua_sethook(LS, LuaHookFn, LUA_MASKCOUNT, 5000000);
    if (lua_pcall(LS, 0, 0, 0) != LUA_OK) LuaReport();
}

static void LuaOnInteract(const char *name, int obj)
{
    if (!LS) return;
    lua_getglobal(LS, "on_interact");
    if (!lua_isfunction(LS, -1)) { lua_pop(LS, 1); return; }
    lua_pushstring(LS, name);
    lua_pushinteger(LS, obj + 1);
    lua_sethook(LS, LuaHookFn, LUA_MASKCOUNT, 5000000);
    if (lua_pcall(LS, 2, 0, 0) != LUA_OK) LuaReport();
}

static void LuaOnUpdate(float dt)
{
    if (!LS) return;
    lua_getglobal(LS, "on_update");
    if (!lua_isfunction(LS, -1)) { lua_pop(LS, 1); return; }
    lua_pushnumber(LS, dt);
    lua_sethook(LS, LuaHookFn, LUA_MASKCOUNT, 5000000);
    if (lua_pcall(LS, 1, 0, 0) != LUA_OK) LuaReport();
}

static void LoadScriptSource(void)
{
    scriptSrc[0] = 0;
    hasUserScript = 0;
#if defined(__EMSCRIPTEN__)
    int n = js_load("png3d_script", scriptSrc, (int)sizeof scriptSrc);
    if (n > 0) hasUserScript = 1;
    scriptSrc[sizeof scriptSrc - 1] = 0;
#endif
    if (!hasUserScript && FileExists("assets/game.lua")) {
        char *t = LoadFileText("assets/game.lua");
        if (t) {
            strncpy(scriptSrc, t, sizeof scriptSrc - 1);
            scriptSrc[sizeof scriptSrc - 1] = 0;
            UnloadFileText(t);
            hasUserScript = 1;
        }
    }
    if (!hasUserScript) {
        strncpy(scriptSrc, DEFAULT_SCRIPT, sizeof scriptSrc - 1);
        scriptSrc[sizeof scriptSrc - 1] = 0;
    }
}

#if defined(__EMSCRIPTEN__)
EMSCRIPTEN_KEEPALIVE void OnScriptText(const char *text)
{
    strncpy(scriptSrc, text, sizeof scriptSrc - 1);
    scriptSrc[sizeof scriptSrc - 1] = 0;
    hasUserScript = 1;
    js_save("png3d_script", scriptSrc);
    snprintf(status, sizeof status, "Skrip dimuat (%d byte)", (int)strlen(scriptSrc));
}
#endif

static void PickScript(void)
{
#if defined(__EMSCRIPTEN__)
    js_pick_script();
#else
    snprintf(status, sizeof status, "Taruh skrip di assets/game.lua, atau seret file .lua ke jendela");
#endif
}

static void ResetScript(void)
{
#if defined(__EMSCRIPTEN__)
    js_remove("png3d_script");
#endif
    hasUserScript = 0;
    snprintf(status, sizeof status, "Memakai skrip bawaan");
}

/* ======================= mulai / simpan / muat permainan ======================= */
static void StartGame(void)
{
    rcount = instCount;
    memcpy(rinst, insts, (size_t)rcount * sizeof(Inst));
    memset(rhidden, 0, sizeof rhidden);
    tweenCount = 0; npcCount = 0; interactCount = 0; msgCount = 0;
    invCount = 0; flagCount = 0; questText[0] = 0;
    menuOpen = 0; invOpen = 0; nearInst = -1;
    plVy = 0;
    LoadScriptSource();
    LuaInit(scriptSrc);
    LuaOnStart();
}

#define SAVE_MAGIC 0x56534750u
#define SAVE_MAX (20 + 16 + 100 + MAX_ITEMS * 24 + MAX_FLAGS * (int)sizeof(Flag) + MAX_INST * ((int)sizeof(RT) + 1) + 16)

static void SaveGame(int slot)
{
    static unsigned char buf[SAVE_MAX];
    unsigned hdr[5] = { SAVE_MAGIC, 1u, (unsigned)rcount, (unsigned)invCount, (unsigned)flagCount };
    int o = 0;
    memcpy(buf + o, hdr, sizeof hdr); o += (int)sizeof hdr;
    float pp[4] = { pl.x, pl.y, pl.z, plYaw };
    memcpy(buf + o, pp, sizeof pp); o += (int)sizeof pp;
    memcpy(buf + o, questText, sizeof questText); o += (int)sizeof questText;
    memcpy(buf + o, invItems, sizeof invItems); o += (int)sizeof invItems;
    memcpy(buf + o, flags, sizeof flags); o += (int)sizeof flags;
    for (int i = 0; i < rcount; i++) {
        RT r = { rinst[i].x, rinst[i].y, rinst[i].z, rinst[i].ry };
        memcpy(buf + o, &r, sizeof r); o += (int)sizeof r;
    }
    memcpy(buf + o, rhidden, (size_t)rcount); o += rcount;
    bool ok = BlobSave(TextFormat("save%d", slot), buf, o);
    snprintf(status, sizeof status, ok ? "Permainan disimpan (slot %d)" : "Gagal menyimpan (slot %d)", slot);
}

static void LoadGame(int slot)
{
    int n = BlobLoad(TextFormat("save%d", slot), tmpBuf, BLOB_MAX);
    if (n < 56) { snprintf(status, sizeof status, "Slot %d masih kosong", slot); return; }
    unsigned hdr[5];
    int o = 0;
    memcpy(hdr, tmpBuf + o, sizeof hdr); o += (int)sizeof hdr;
    if (hdr[0] != SAVE_MAGIC || hdr[1] != 1u || hdr[3] > MAX_ITEMS || hdr[4] > MAX_FLAGS) {
        snprintf(status, sizeof status, "Data slot %d tidak cocok", slot);
        return;
    }
    int rc = (int)hdr[2];
    if (n < o + 16 + 100 + MAX_ITEMS * 24 + MAX_FLAGS * (int)sizeof(Flag)) { snprintf(status, sizeof status, "Data slot %d rusak", slot); return; }
    float pp[4];
    memcpy(pp, tmpBuf + o, sizeof pp); o += (int)sizeof pp;
    memcpy(questText, tmpBuf + o, sizeof questText); o += (int)sizeof questText;
    questText[sizeof questText - 1] = 0;
    memcpy(invItems, tmpBuf + o, sizeof invItems); o += (int)sizeof invItems;
    memcpy(flags, tmpBuf + o, sizeof flags); o += (int)sizeof flags;
    invCount = (int)hdr[3];
    flagCount = (int)hdr[4];
    pl.x = pp[0]; pl.y = pp[1]; pl.z = pp[2]; plYaw = pp[3]; plVy = 0;
    if (rc == rcount && n >= o + rc * (int)sizeof(RT) + rc) {
        for (int i = 0; i < rc; i++) {
            RT r;
            memcpy(&r, tmpBuf + o, sizeof r); o += (int)sizeof r;
            rinst[i].x = r.x; rinst[i].y = r.y; rinst[i].z = r.z; rinst[i].ry = r.ry;
        }
        memcpy(rhidden, tmpBuf + o, (size_t)rc);
    }
    tweenCount = 0;
    snprintf(status, sizeof status, "Permainan dimuat (slot %d)", slot);
}

static void SaveSettings(void)
{
    BlobSave("pengaturan", (const unsigned char *)&cfg, (int)sizeof cfg);
    if (audioOk) SetMasterVolume(cfg.volume);
}

static void LoadSettings(void)
{
    Settings t;
    int n = BlobLoad("pengaturan", tmpBuf, BLOB_MAX);
    if (n != (int)sizeof t) return;
    memcpy(&t, tmpBuf, sizeof t);
    if (t.volume < 0 || t.volume > 1) return;
    if (t.drawDist < 20 || t.drawDist > 120) return;
    if (t.lookSens < 0.2f || t.lookSens > 4.0f) return;
    cfg = t;
}

/* ======================= undo / redo (mode Dunia) ======================= */
static void WTake(WSnap *sn)
{
    sn->count = instCount;
    memcpy(sn->in, insts, (size_t)instCount * sizeof(Inst));
}

static void WApply(const WSnap *sn)
{
    instCount = sn->count;
    memcpy(insts, sn->in, (size_t)instCount * sizeof(Inst));
    if (instSel >= instCount) instSel = instCount - 1;
    ResolveInsts();
}

static int WSame(void)
{
    if (wLast.count != instCount) return 0;
    for (int i = 0; i < instCount; i++) {
        const Inst *a = &wLast.in[i], *b = &insts[i];
        if (a->x != b->x || a->y != b->y || a->z != b->z || a->ry != b->ry || a->s != b->s) return 0;
        if (strncmp(a->name, b->name, 32) != 0) return 0;
    }
    return 1;
}

static void WPush(WSnap *st, int *n, const WSnap *sn)
{
    if (*n == WUNDO_MAX) { memmove(&st[0], &st[1], (WUNDO_MAX - 1) * sizeof(WSnap)); (*n)--; }
    st[(*n)++] = *sn;
}

static void WTrack(void)
{
    if (WSame()) return;
    WPush(wUndoSt, &wUndoN, &wLast);
    wRedoN = 0;
    WTake(&wLast);
    worldDirty = true; worldChange = GetTime();
}

static void WDoUndo(void)
{
    if (wUndoN == 0) return;
    WPush(wRedoSt, &wRedoN, &wLast);
    WApply(&wUndoSt[--wUndoN]);
    WTake(&wLast);
    worldDirty = true; worldChange = GetTime();
}

static void WDoRedo(void)
{
    if (wRedoN == 0) return;
    WPush(wUndoSt, &wUndoN, &wLast);
    WApply(&wRedoSt[--wRedoN]);
    WTake(&wLast);
    worldDirty = true; worldChange = GetTime();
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
/* baris:  label [-] nilai [+]
   Ketuk angkanya untuk mengetik nilai langsung.
   Web/HP: muncul kotak dialog (keyboard HP ikut muncul). Desktop: ketik langsung, Enter = oke, Esc = batal. */
static float editX = -1, editY = -1;
static char editText[24];
static int editLen = 0;

static void Row(float x, float y, float w, const char *label, float *v, float step, float mn, float mx)
{
    GuiLabel((Rectangle){ x, y, 58, rowH }, label);
    if (GuiButton((Rectangle){ x + 58, y, 34, rowH }, "-")) *v -= step;
    Rectangle vr = { x + 98, y, w - 98 - 38, rowH };
    Vector2 mp = GetMousePosition();
    int editing = (editX == x && editY == y);
    if (editing) {
        DrawRectangleRec(vr, WHITE);
        DrawRectangleLinesEx(vr, 2, ORANGE);
        int ch;
        while ((ch = GetCharPressed()) > 0) {
            if (((ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == ',') && editLen < 20) {
                editText[editLen++] = (char)(ch == ',' ? '.' : ch);
                editText[editLen] = 0;
            }
        }
        if (IsKeyPressed(KEY_BACKSPACE) && editLen > 0) editText[--editLen] = 0;
        if (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER)) {
            if (editLen > 0) *v = (float)atof(editText);
            editX = -1;
        } else if (IsKeyPressed(KEY_ESCAPE)) {
            editX = -1;
        } else if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && !CheckCollisionPointRec(mp, vr)) {
            editX = -1;
        }
        GuiLabel(vr, TextFormat("%s_", editText));
    } else {
        GuiLabel(vr, TextFormat("%.2f", *v));
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(mp, vr)) {
#if defined(__EMSCRIPTEN__)
            char buf[32];
            int n = js_prompt("Ketik nilai (angka):", TextFormat("%.2f", *v), buf, (int)sizeof buf);
            if (n > 0) {
                for (char *c = buf; *c; c++) if (*c == ',') *c = '.';
                *v = (float)atof(buf);
            }
#else
            editX = x; editY = y;
            editLen = 0;
            editText[0] = 0;
#endif
        }
    }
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
    if (mode == MODE_RAKIT || protoStale) { LibRefresh(); ReloadProtos(); protoStale = 0; }
    if (nm == MODE_MAIN) {
        if (!playerOk) { snprintf(status, sizeof status, "Pemain gagal dibuat"); return; }
        pl = (Vector3){ camTarget.x, 0, camTarget.z };
        pcYaw = camYaw;
        joyId = -1; lookId = -1;
        camYs = 0; plSwing = 0;
        StartGame();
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
static int OverUI(Vector2 p, const Rectangle *ui, int n)
{
    for (int i = 0; i < n; i++) if (CheckCollisionPointRec(p, ui[i])) return 1;
    return 0;
}

/* sentuhan baru di dalam kotak (mendukung banyak jari); di desktop pakai klik mouse */
static int TapRect(Rectangle r, int *seenId)
{
    int hit = 0;
    int tc = GetTouchPointCount();
    if (tc > 0) {
        int found = 0;
        for (int i = 0; i < tc && i < 5; i++) {
            Vector2 tp = GetTouchPosition(i);
            int id = GetTouchPointId(i);
            if (CheckCollisionPointRec(tp, r)) {
                found = 1;
                if (id != *seenId) { hit = 1; *seenId = id; }
            }
        }
        if (!found) *seenId = -1;
    } else {
        *seenId = -1;
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(GetMousePosition(), r)) hit = 1;
    }
    return hit;
}

static void UpdatePlay(float dt, int W, const Rectangle *ui, int nui, int doJump)
{
    float jx = 0, jy = 0;
    float sens = cfg.lookSens;
    int tc = GetTouchPointCount();
    if (tc > 0) {
        int joyFound = 0, lookFound = 0;
        for (int i = 0; i < tc && i < 5; i++) {
            Vector2 tp = GetTouchPosition(i);
            int id = GetTouchPointId(i);
            if (OverUI(tp, ui, nui)) continue;
            if (id == joyId) { joyPos = tp; joyFound = 1; }
            else if (id == lookId) {
                pcYaw -= (tp.x - lookPrev.x) * 0.008f * sens;
                pcPitch += (tp.y - lookPrev.y) * 0.008f * sens;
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
        Vector2 mp = GetMousePosition();
        if (IsKeyDown(KEY_A) || IsKeyDown(KEY_LEFT)) jx -= 1;
        if (IsKeyDown(KEY_D) || IsKeyDown(KEY_RIGHT)) jx += 1;
        if (IsKeyDown(KEY_W) || IsKeyDown(KEY_UP)) jy -= 1;
        if (IsKeyDown(KEY_S) || IsKeyDown(KEY_DOWN)) jy += 1;
        if (IsKeyPressed(KEY_SPACE)) doJump = 1;
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT) && !OverUI(mp, ui, nui)) {
            Vector2 d = GetMouseDelta();
            pcYaw -= d.x * 0.006f * sens;
            pcPitch += d.y * 0.006f * sens;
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

    /* tanah, anak tangga, dan lompat */
    float gy = GroundAtRT(pl.x, pl.z, pl.y);
    int grounded = pl.y <= gy + 0.001f;
    if (doJump && grounded) { plVy = 6.5f; PlaySfx("lompat"); }
    plVy -= 18.0f * dt;
    float ny = pl.y + plVy * dt;
    if (ny <= gy) { ny = gy; plVy = 0; }
    pl.y = ny;

    plMoving = (jl > 0 && grounded) ? 1 : 0;
    if (jl > 0) {
        float target = atan2f(mx, mz);
        float dlt = target - plYaw;
        while (dlt > PI) dlt -= 2 * PI;
        while (dlt < -PI) dlt += 2 * PI;
        plYaw += dlt * fminf(1.0f, dt * 10.0f);
        plBob += dt * 10.0f * jl;
    }
    /* ayunan kaki dan lengan, suara langkah */
    float sv = sinf(plBob);
    float tgt = plMoving ? sv * 0.8f : 0.0f;
    plSwing += (tgt - plSwing) * fminf(1.0f, dt * 12.0f);
    if (plMoving && sv * prevStepSin < 0) PlaySfx("langkah");
    prevStepSin = sv;
}

static void DrawWrapped(const char *text, int x, int y, int maxW, int fs, Color col)
{
    char line[256] = "";
    char word[64];
    int yy = y;
    const char *p = text;
    while (*p) {
        int wl = 0;
        while (*p && *p != ' ' && wl < 62) word[wl++] = *p++;
        word[wl] = 0;
        if (*p == ' ') p++;
        char test[330];
        snprintf(test, sizeof test, "%s%s%s", line, line[0] ? " " : "", word);
        if (line[0] && MeasureText(test, fs) > maxW) {
            DrawText(line, x, yy, fs, col);
            yy += fs + 4;
            snprintf(line, sizeof line, "%s", word);
        } else {
            snprintf(line, sizeof line, "%s", test);
        }
    }
    if (line[0]) DrawText(line, x, yy, fs, col);
}

static void FramePlay(int W, int H)
{
    float dt = GetFrameTime();
    if (dt > 0.05f) dt = 0.05f;
    Rectangle menuR = { 8, 8, 90, 36 }, bagR = { (float)W - 98, 8, 90, 36 };
    Rectangle jumpR = { (float)W - 112, (float)H - 112, 96, 96 };
    Rectangle aksiR = { (float)W - 216, (float)H - 112, 96, 96 };
    Rectangle ui[4] = { menuR, bagR, jumpR, aksiR };
    static int idMenu = -1, idBag = -1, idJump = -1, idAksi = -1, prevDown = 0;
    int tapMenu = TapRect(menuR, &idMenu), tapBag = TapRect(bagR, &idBag);
    int tapJump = TapRect(jumpR, &idJump), tapAksi = TapRect(aksiR, &idAksi);
    int down = (GetTouchPointCount() > 0) || IsMouseButtonDown(MOUSE_BUTTON_LEFT);
    int tapAny = down && !prevDown;
    prevDown = down;
    if (IsKeyPressed(KEY_E)) tapAksi = 1;

    if (msgCount > 0) {
        if (tapAny) { PopMsg(); PlaySfx("klik"); }
        joyId = -1; lookId = -1;
    } else if (menuOpen || invOpen) {
        joyId = -1; lookId = -1;
    } else if (tapMenu) {
        menuOpen = 1; PlaySfx("klik");
    } else if (tapBag) {
        invOpen = 1; PlaySfx("klik");
    } else {
        UpdatePlay(dt, W, ui, 4, tapJump);
        if (tapAksi && nearInst >= 0) { PlaySfx("klik"); LuaOnInteract(rinst[nearInst].name, nearInst); }
    }
    if (!menuOpen) {
        UpdateTweens(dt);
        UpdateNpcs(dt);
        LuaOnUpdate(dt);
    }
    if (bgmOk) UpdateMusicStream(bgm);
    nearInst = (menuOpen || invOpen || msgCount > 0) ? -1 : FindNearInteractive();

    camYs += (pl.y - camYs) * fminf(1.0f, dt * 10.0f);
    Vector3 tgt = { pl.x, camYs + 1.0f, pl.z };
    Camera3D cam = { 0 };
    cam.target = tgt;
    cam.up = (Vector3){ 0, 1, 0 };
    cam.fovy = 50;
    cam.projection = CAMERA_PERSPECTIVE;
    cam.position = (Vector3){ tgt.x + pcDist * cosf(pcPitch) * sinf(pcYaw),
                              tgt.y + pcDist * sinf(pcPitch),
                              tgt.z + pcDist * cosf(pcPitch) * cosf(pcYaw) };
    gCamPos = cam.position;
    gCamDir = vnorm(vsub(cam.target, cam.position));

    BeginDrawing();
    ClearBackground(PAPER);
    if (cfg.fogOn) SetFog(cfg.drawDist * 0.25f, cfg.drawDist - 4.0f);
    else SetFog(10000.0f, 20000.0f);
    BeginMode3D(cam);
    rlPushMatrix();
    rlTranslatef(roundf(pl.x), 0, roundf(pl.z));
    DrawGrid(40, 1.0f);
    rlPopMatrix();
    rlDisableBackfaceCulling();
    DrawInstancesNear(rinst, rcount, rhidden, pl, (float)cfg.drawDist);
    DrawBlobsNear(rinst, rcount, rhidden, pl, 40.0f);
    float sr = 0.4f / (1.0f + pl.y * 0.8f);
    DrawCylinder((Vector3){ pl.x, GroundAtRT(pl.x, pl.z, pl.y) + 0.006f, pl.z }, sr, sr, 0.002f, 16, (Color){ 20, 20, 20, 55 });
    float hop = plMoving ? fabsf(sinf(plBob)) * 0.05f : 0.0f;
    DrawPlayer(pl.x, pl.y + hop, pl.z, plYaw, plSwing);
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
    }
    /* tombol layar */
    DrawRectangleLines((int)jumpR.x, (int)jumpR.y, (int)jumpR.width, (int)jumpR.height, Fade(BLACK, 0.5f));
    DrawText("Lompat", (int)jumpR.x + 18, (int)jumpR.y + 38, 20, Fade(BLACK, 0.6f));
    if (nearInst >= 0) {
        DrawRectangleLines((int)aksiR.x, (int)aksiR.y, (int)aksiR.width, (int)aksiR.height, BLACK);
        DrawText("Aksi", (int)aksiR.x + 26, (int)aksiR.y + 38, 22, BLACK);
        DrawText(rinst[nearInst].name, (int)aksiR.x, (int)aksiR.y - 22, 18, DARKGRAY);
    }
    GuiButton(menuR, "Menu");
    GuiButton(bagR, "Tas");
    if (questText[0]) DrawText(questText, 8, 52, 16, DARKGRAY);

    /* kotak dialog */
    if (msgCount > 0) {
        Rectangle bx = { 30, (float)H - 170, (float)W - 60, 150 };
        DrawRectangleRec(bx, (Color){ 250, 248, 240, 245 });
        DrawRectangleLinesEx(bx, 3, BLACK);
        if (msgQ[0].who[0]) DrawText(msgQ[0].who, (int)bx.x + 16, (int)bx.y + 10, 22, BLACK);
        DrawWrapped(msgQ[0].text, (int)bx.x + 16, (int)bx.y + 42, (int)bx.width - 32, 20, (Color){ 30, 30, 30, 255 });
        DrawText("ketuk untuk lanjut", (int)(bx.x + bx.width - 190), (int)(bx.y + bx.height - 26), 16, GRAY);
    }

    /* tas */
    if (invOpen) {
        float pw = fminf(360.0f, (float)W - 40), ph = fminf(300.0f, (float)H - 40);
        float px = ((float)W - pw) / 2, py = ((float)H - ph) / 2;
        GuiPanel((Rectangle){ px, py, pw, ph }, "Tas");
        float y = py + 34;
        if (questText[0]) { GuiLabel((Rectangle){ px + 12, y, pw - 24, 24 }, questText); y += 30; }
        if (invCount == 0) GuiLabel((Rectangle){ px + 12, y, pw - 24, 24 }, "(kosong)");
        for (int i = 0; i < invCount && y + 24 < py + ph - 50; i++) {
            GuiLabel((Rectangle){ px + 12, y, pw - 24, 24 }, invItems[i]);
            y += 26;
        }
        if (GuiButton((Rectangle){ px + 12, py + ph - 44, pw - 24, 34 }, "Tutup")) invOpen = 0;
    }

    /* menu jeda */
    if (menuOpen) {
        int cols = (H < 440) ? 2 : 1;
        float bw = (cols == 2) ? 190.0f : 260.0f, bh = 34, gap = 6;
        const int items = 9;
        int rowsN = (items + cols - 1) / cols;
        float pw = cols * bw + (cols + 1) * 10, ph = 36 + rowsN * (bh + gap) + 8;
        float px = ((float)W - pw) / 2, py = ((float)H - ph) / 2;
        if (py < 4) py = 4;
        GuiPanel((Rectangle){ px, py, pw, ph }, "Menu");
        char lab[9][36];
        snprintf(lab[0], 36, "Lanjut");
        snprintf(lab[1], 36, "Simpan slot %d", saveSlot);
        snprintf(lab[2], 36, "Muat slot %d", saveSlot);
        snprintf(lab[3], 36, "Slot: %d", saveSlot);
        snprintf(lab[4], 36, "Suara: %d%%", (int)(cfg.volume * 100.0f + 0.5f));
        snprintf(lab[5], 36, "Jarak pandang: %d", cfg.drawDist);
        snprintf(lab[6], 36, cfg.fogOn ? "Kabut: ON" : "Kabut: OFF");
        snprintf(lab[7], 36, "Putar kamera: %.1f", cfg.lookSens);
        snprintf(lab[8], 36, "Keluar ke editor");
        for (int i = 0; i < items; i++) {
            Rectangle r = { px + 10 + (i % cols) * (bw + 10), py + 32 + (i / cols) * (bh + gap), bw, bh };
            if (!GuiButton(r, lab[i])) continue;
            PlaySfx("klik");
            if (i == 0) menuOpen = 0;
            else if (i == 1) SaveGame(saveSlot);
            else if (i == 2) { LoadGame(saveSlot); menuOpen = 0; }
            else if (i == 3) saveSlot = saveSlot % 3 + 1;
            else if (i == 4) {
                static const float vs[4] = { 0.0f, 0.4f, 0.8f, 1.0f };
                int k = 0;
                for (int j = 0; j < 4; j++) if (cfg.volume >= vs[j] - 0.01f) k = j;
                cfg.volume = vs[(k + 1) % 4];
                SaveSettings();
            } else if (i == 5) {
                cfg.drawDist = (cfg.drawDist < 40) ? 50 : (cfg.drawDist < 65 ? 80 : 30);
                SaveSettings();
            } else if (i == 6) { cfg.fogOn = !cfg.fogOn; SaveSettings(); }
            else if (i == 7) {
                cfg.lookSens = (cfg.lookSens < 0.75f) ? 1.0f : (cfg.lookSens < 1.25f ? 1.5f : (cfg.lookSens < 1.75f ? 2.0f : 0.5f));
                SaveSettings();
            } else if (i == 8) {
                StopMusicFile();
                menuOpen = 0;
                mode = MODE_DUNIA;
                joyId = -1; lookId = -1;
            }
        }
    }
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

    if (IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL)) {
        if (IsKeyPressed(KEY_Z)) { if (mode == MODE_RAKIT) DoUndo(); else WDoUndo(); }
        if (IsKeyPressed(KEY_Y)) { if (mode == MODE_RAKIT) DoRedo(); else WDoRedo(); }
    }
    /* desktop: seret file PNG ke jendela untuk mengganti atlas */
    if (IsFileDropped()) {
        FilePathList fl = LoadDroppedFiles();
        if (fl.count > 0 && (IsFileExtension(fl.paths[0], ".png") || IsFileExtension(fl.paths[0], ".jpg"))) {
            Image img = LoadImage(fl.paths[0]);
            if (img.data) { SetAtlasImage(img); snprintf(status, sizeof status, "Atlas dimuat %dx%d", atlasW, atlasH); }
        } else if (fl.count > 0 && IsFileExtension(fl.paths[0], ".lua")) {
            char *t = LoadFileText(fl.paths[0]);
            if (t) {
                strncpy(scriptSrc, t, sizeof scriptSrc - 1);
                scriptSrc[sizeof scriptSrc - 1] = 0;
                hasUserScript = 1;
                UnloadFileText(t);
                snprintf(status, sizeof status, "Skrip dimuat dari file");
            }
        }
        UnloadDroppedFiles(fl);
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

    gCamPos = cam.position;
    gCamDir = vnorm(vsub(cam.target, cam.position));
    if (doPick) instSel = PickInstance(m, vp, cam.position, cam.target);
    if (mode == MODE_RAKIT && bakeDirty) RebakeAll();

    SetFog(150.0f, 400.0f);
    BeginTextureMode(rt);
    ClearBackground(PAPER);
    BeginMode3D(cam);
    rlPushMatrix();
    rlTranslatef(roundf(camTarget.x), 0, roundf(camTarget.z));
    DrawGrid(40, 1.0f);
    rlPopMatrix();
    rlDisableBackfaceCulling();
    if (mode == MODE_RAKIT) { DrawBaked(); rlDrawRenderBatchActive(); DrawHullBaked(); }
    else { DrawInstancesNear(insts, instCount, NULL, camTarget, 60.0f); DrawBlobsNear(insts, instCount, NULL, camTarget, 60.0f); }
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
    int canUndo = (mode == MODE_RAKIT) ? undoN > 0 : wUndoN > 0;
    int canRedo = (mode == MODE_RAKIT) ? redoN > 0 : wRedoN > 0;
    if (!canUndo) GuiSetState(STATE_DISABLED);
    if (GuiButton((Rectangle){ 392, 5, 60, 30 }, "Undo")) { if (mode == MODE_RAKIT) DoUndo(); else WDoUndo(); }
    GuiSetState(STATE_NORMAL);
    if (!canRedo) GuiSetState(STATE_DISABLED);
    if (GuiButton((Rectangle){ 458, 5, 60, 30 }, "Redo")) { if (mode == MODE_RAKIT) DoRedo(); else WDoRedo(); }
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
            GuiSetStyle(DEFAULT, TEXT_SIZE, 14);
            GuiToggleGroup((Rectangle){ ix, iy, (iw - 6) / 4, 30 }, "Posisi;Bentuk;Garis;Tempel", &tab);
            GuiSetStyle(DEFAULT, TEXT_SIZE, H < 400 ? 14 : 18);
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
            } else if (tab == 2) {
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
            } else {
                GuiLabel((Rectangle){ ix, y, iw, 22 }, "Tempel di sisi (menyambung):");
                y += 24;
                float bw2 = (iw - 6) / 2;
                static const char *dirLab[6] = { "Kiri", "Kanan", "Atas", "Bawah", "Depan", "Belakang" };
                for (int i = 0; i < 6; i++) {
                    Rectangle r = { ix + (i % 2) * (bw2 + 6), y + (i / 2) * 34, bw2, 30 };
                    if (GuiButton(r, dirLab[i])) AttachSide(i);
                }
                y += 3 * 34 + 4;
                GuiLabel((Rectangle){ ix, y, iw, 22 }, "Contoh cepat:");
                y += 24;
                if (GuiButton((Rectangle){ ix, y, bw2, 30 }, "Pohon")) AddPresetTree();
                if (GuiButton((Rectangle){ ix + bw2 + 6, y, bw2, 30 }, "Rumah")) AddPresetHouse();
            }
        } else {
            GuiLabel((Rectangle){ ix, iy, iw, 60 }, "Pilih bagian di\ndaftar kiri");
        }

        /* ===== bawah: pustaka rakitan (.bin) ===== */
        float midW = W - LW - RW;
        GuiPanel((Rectangle){ LW, H - BH, midW, BH }, atlasTab ? "Atlas: ketuk sel lalu Pakai" : "Pustaka rakitan (.bin)");
        {
            int tabNow = atlasTab;
            GuiSetStyle(DEFAULT, TEXT_SIZE, 14);
            GuiToggleGroup((Rectangle){ LW + midW - 138, H - BH + 2, 66, 20 }, "Pustaka;Atlas", &tabNow);
            GuiSetStyle(DEFAULT, TEXT_SIZE, H < 400 ? 14 : 18);
            atlasTab = tabNow;
        }
        if (!atlasTab) {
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
            /* ---- tampilan atlas ---- */
            Rectangle pr = { LW + 8, H - BH + 30, midW - 200, BH - 38 };
            DrawRectangleRec(pr, (Color){ 20, 20, 24, 255 });
            float sc = fminf(pr.width / (float)atlasW, pr.height / (float)atlasH);
            DrawTexturePro(atlas, (Rectangle){ 0, 0, (float)atlasW, (float)atlasH },
                           (Rectangle){ pr.x, pr.y, atlasW * sc, atlasH * sc }, (Vector2){ 0, 0 }, 0.0f, WHITE);
            int acols = atlasW / cellSize; if (acols < 1) acols = 1;
            int arows = atlasH / cellSize; if (arows < 1) arows = 1;
            for (int c = 0; c <= acols; c++)
                DrawLineV((Vector2){ pr.x + c * cellSize * sc, pr.y }, (Vector2){ pr.x + c * cellSize * sc, pr.y + arows * cellSize * sc }, Fade(WHITE, 0.35f));
            for (int r = 0; r <= arows; r++)
                DrawLineV((Vector2){ pr.x, pr.y + r * cellSize * sc }, (Vector2){ pr.x + acols * cellSize * sc, pr.y + r * cellSize * sc }, Fade(WHITE, 0.35f));
            if (selCellIdx >= acols * arows) selCellIdx = 0;
            DrawRectangleLinesEx((Rectangle){ pr.x + (selCellIdx % acols) * cellSize * sc, pr.y + (selCellIdx / acols) * cellSize * sc,
                                              cellSize * sc, cellSize * sc }, 2, YELLOW);
            if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(m, pr)) {
                int cx = (int)((m.x - pr.x) / sc / cellSize), cy = (int)((m.y - pr.y) / sc / cellSize);
                if (cx >= 0 && cx < acols && cy >= 0 && cy < arows) selCellIdx = cy * acols + cx;
            }
            float ax = LW + midW - 186, abw = 88;
            if (GuiButton((Rectangle){ ax, H - BH + 30, abw, 34 }, "Buka PNG")) {
#if defined(__EMSCRIPTEN__)
                js_pick_atlas();
#else
                snprintf(status, sizeof status, "Seret file PNG ke jendela ini");
#endif
            }
            if (GuiButton((Rectangle){ ax + abw + 6, H - BH + 30, abw, 34 }, "Pakai")) {
                if (selected >= 0 && selected < partCount) {
                    unsigned x4 = (unsigned)((selCellIdx % acols) * cellSize / 4);
                    unsigned y4 = (unsigned)((selCellIdx / acols) * cellSize / 4);
                    unsigned s4 = (unsigned)(cellSize / 4);
                    if (x4 < 256 && y4 < 256 && s4 < 256) {
                        parts[selected].tex = (int)(x4 | (y4 << 8) | (s4 << 16) | (s4 << 24));
                        parts[selected].gray = 255;
                        snprintf(status, sizeof status, "Tekstur dipakai di bagian terpilih");
                    } else snprintf(status, sizeof status, "Sel di luar jangkauan (atlas maks 1024 px)");
                } else snprintf(status, sizeof status, "Pilih bagian dulu");
            }
            if (GuiButton((Rectangle){ ax, H - BH + 70, abw, 34 }, "Tanpa")) {
                if (selected >= 0 && selected < partCount) { parts[selected].tex = 0; snprintf(status, sizeof status, "Tekstur dilepas"); }
            }
            if (GuiButton((Rectangle){ ax + abw + 6, H - BH + 70, abw, 34 }, TextFormat("Sel:%d", cellSize))) {
                cellSize = (cellSize >= 256) ? 16 : cellSize * 2;
                selCellIdx = 0;
            }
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
            y += 34;
            GuiLabel((Rectangle){ ix, y, iw, 22 }, "Tempel di sisi:");
            y += 24;
            {
                float bw2 = (iw - 6) / 2;
                static const char *dl[6] = { "Kiri", "Kanan", "Atas", "Bawah", "Depan", "Belakang" };
                for (int i = 0; i < 6; i++) {
                    Rectangle r = { ix + (i % 2) * (bw2 + 6), y + (i / 2) * 34, bw2, 30 };
                    if (GuiButton(r, dl[i])) AttachInst(i);
                }
            }
            if (memcmp(&before, in, sizeof(Inst)) != 0) { worldDirty = true; worldChange = GetTime(); }
        } else {
            GuiLabel((Rectangle){ ix, iy, iw, 80 }, "Ketuk objek di\nviewport untuk\nmemilih");
        }

        /* ===== bawah: dunia ===== */
        float midW = W - LW - RW;
        GuiPanel((Rectangle){ LW, H - BH, midW, BH }, "Dunia");
        GuiLabel((Rectangle){ LW + 10, H - BH + 32, midW - 20, 26 }, TextFormat("Objek di dunia: %d / %d", instCount, MAX_INST));
        {
            float sbw = (midW - 26) / 2;
            if (GuiButton((Rectangle){ LW + 10, H - BH + 58, sbw, 26 }, "Muat skrip")) PickScript();
            if (GuiButton((Rectangle){ LW + 16 + sbw, H - BH + 58, sbw, 26 }, hasUserScript ? "Skrip bawaan" : "Skrip: bawaan")) ResetScript();
        }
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
    if (mode == MODE_DUNIA) WTrack();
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
    if (atlasChanged) { atlasChanged = 0; bakeDirty = true; MakePlayer(); protoStale = 1; }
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
    InitFog();
    InitAudioDevice();
    LoadSettings();
    InitSfx();
#if defined(__EMSCRIPTEN__)
    js_init();
#endif
    LoadAtlas();
    MakePlayer();
    atlasChanged = 0;
    LoadWork();
    LibRefresh();
    LoadWorld(true);
    WTake(&wLast);
    TakeSnap(&last);
    bakeDirty = true;
#if defined(__EMSCRIPTEN__)
    emscripten_set_main_loop(Frame, 0, 1);
#else
    while (!WindowShouldClose()) Frame();
#endif
    StopMusicFile();
    if (LS) lua_close(LS);
    CloseAudioDevice();
    UnloadRenderTexture(rt);
    free(bk.v);
    free(bk.c);
    CloseWindow();
    return 0;
}

// PNG 3D Editor - editor ringan ala Godot untuk menyusun potongan atlas PNG jadi dunia 3D
// raylib 5.5 + raygui 4.0
// Fitur: simpan permanen (web: localStorage), undo/redo, buka atlas PNG dari HP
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

#define MAX_OBJ 512
#define UNDO_MAX 40
#define SCENE_BUF (MAX_OBJ * 110 + 200)
#define SAVE_FILE "rakitan.txt"
#define SAVE_KEY "png3d_scene"
#define ATLAS_FILE "assets/atlas.png"
#define PPU 64.0f /* piksel per unit dunia */

typedef struct {
    int cell;       /* nomor potongan di atlas */
    Vector3 pos;    /* pusat bidang */
    float rotX, rotY, scale;
} Obj;

typedef struct { int count, cw, ch; Obj o[MAX_OBJ]; } Snap;

static Texture2D atlas;
static int cellW = 64, cellH = 64, cols = 1, rows = 1;
static Obj objs[MAX_OBJ];
static int objCount = 0, selected = -1, selCell = 0, listScroll = 0;
static float camYaw = 0.6f, camPitch = 0.5f, camDist = 8.0f;
static Vector3 camTarget = { 0, 1, 0 };
static bool dragging = false;
static Vector2 prevM;
static float rowH = 30;
static char status[96] = "Siap";
static RenderTexture2D rt;
static Vector3 gCam;

static Snap undoSt[UNDO_MAX], redoSt[UNDO_MAX], last;
static int undoN = 0, redoN = 0;
static bool dirty = false;
static double lastChange = 0;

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

EM_JS(int, js_win_w, (), { return Math.floor(window.innerWidth); });
EM_JS(int, js_win_h, (), { return Math.floor(window.innerHeight); });
#endif

/* ======================= atlas ======================= */
static void Recount(void)
{
    if (cellW < 8) cellW = 8;
    if (cellH < 8) cellH = 8;
    if (atlas.id) {
        cols = atlas.width / cellW; if (cols < 1) cols = 1;
        rows = atlas.height / cellH; if (rows < 1) rows = 1;
    }
    if (selCell >= cols * rows) selCell = cols * rows - 1;
    if (selCell < 0) selCell = 0;
}

static void SetAtlasImage(Image img)
{
    if (atlas.id) UnloadTexture(atlas);
    atlas = LoadTextureFromImage(img);
    UnloadImage(img);
    SetTextureFilter(atlas, TEXTURE_FILTER_POINT);
    Recount();
}

#if defined(__EMSCRIPTEN__)
EMSCRIPTEN_KEEPALIVE void OnAtlasBytes(unsigned char *data, int len)
{
    const char *ext = (len > 2 && data[0] == 0xFF && data[1] == 0xD8) ? ".jpg" : ".png";
    Image img = LoadImageFromMemory(ext, data, len);
    free(data);
    if (img.data == NULL) { snprintf(status, sizeof status, "Gagal membaca gambar"); return; }
    SetAtlasImage(img);
    snprintf(status, sizeof status, "Atlas dimuat %dx%d", atlas.width, atlas.height);
}
#endif

static void LoadAtlas(void)
{
    if (FileExists(ATLAS_FILE)) {
        SetAtlasImage(LoadImage(ATLAS_FILE));
        snprintf(status, sizeof status, "Atlas: %s", ATLAS_FILE);
        return;
    }
    /* atlas contoh otomatis supaya langsung bisa dicoba */
    Image img = GenImageColor(256, 256, BLANK);
    for (int i = 0; i < 16; i++) {
        int x = (i % 4) * 64, y = (i / 4) * 64;
        ImageDrawRectangle(&img, x, y, 64, 64, ColorFromHSV(i * 22.0f, 0.5f, 0.9f));
        ImageDrawRectangleLines(&img, (Rectangle){ x, y, 64, 64 }, 2, BLACK);
        ImageDrawText(&img, TextFormat("%d", i), x + 8, y + 8, 20, BLACK);
    }
    SetAtlasImage(img);
    snprintf(status, sizeof status, "Atlas contoh - tekan Buka PNG");
#if defined(__EMSCRIPTEN__)
    js_restore_atlas(); /* pakai atlas yang pernah dibuka sebelumnya, kalau ada */
#endif
}

/* ======================= objek ======================= */
static void AddObj(int cell, Vector3 pos, float rx, float ry, float s)
{
    if (objCount >= MAX_OBJ) { snprintf(status, sizeof status, "Penuh (%d)", MAX_OBJ); return; }
    objs[objCount] = (Obj){ cell, pos, rx, ry, s };
    selected = objCount++;
}

/* dir: 0 kiri, 1 kanan, 2 atas, 3 bawah - tempel bidang baru tepat di tepi bidang terpilih */
static void AddSide(int dir)
{
    if (selected < 0) { snprintf(status, sizeof status, "Pilih objek dulu"); return; }
    Obj o = objs[selected];
    float a = o.rotY * DEG2RAD, b = o.rotX * DEG2RAD;
    Vector3 right = { cosf(a), 0, -sinf(a) };
    Vector3 up = { sinf(a) * sinf(b), cosf(b), cosf(a) * sinf(b) };
    float w = cellW / PPU * o.scale, h = cellH / PPU * o.scale;
    Vector3 p = o.pos;
    if (dir == 0) { p.x -= right.x * w; p.y -= right.y * w; p.z -= right.z * w; }
    if (dir == 1) { p.x += right.x * w; p.y += right.y * w; p.z += right.z * w; }
    if (dir == 2) { p.x += up.x * h; p.y += up.y * h; p.z += up.z * h; }
    if (dir == 3) { p.x -= up.x * h; p.y -= up.y * h; p.z -= up.z * h; }
    AddObj(selCell, p, o.rotX, o.rotY, o.scale);
}

static void DeleteSelected(void)
{
    if (selected < 0) return;
    for (int i = selected; i < objCount - 1; i++) objs[i] = objs[i + 1];
    objCount--;
    if (selected >= objCount) selected = objCount - 1;
}

/* ======================= simpan / muat ======================= */
static void SaveScene(bool quiet)
{
    static char buf[SCENE_BUF];
    int n = snprintf(buf, sizeof buf, "cell %d %d\n", cellW, cellH);
    for (int i = 0; i < objCount && n < (int)sizeof buf - 120; i++)
        n += snprintf(buf + n, sizeof buf - n, "obj %d %.3f %.3f %.3f %.2f %.2f %.3f\n",
                      objs[i].cell, objs[i].pos.x, objs[i].pos.y, objs[i].pos.z,
                      objs[i].rotX, objs[i].rotY, objs[i].scale);
#if defined(__EMSCRIPTEN__)
    bool ok = js_save(SAVE_KEY, buf) != 0;
#else
    bool ok = SaveFileText(SAVE_FILE, buf);
#endif
    if (ok) snprintf(status, sizeof status, quiet ? "Tersimpan otomatis" : "Tersimpan");
    else snprintf(status, sizeof status, "Gagal simpan");
}

static void ParseScene(char *txt)
{
    objCount = 0; selected = -1;
    char *line = txt;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        int a, b; Obj o;
        if (sscanf(line, "cell %d %d", &a, &b) == 2) { cellW = a; cellH = b; }
        else if (sscanf(line, "obj %d %f %f %f %f %f %f", &o.cell, &o.pos.x, &o.pos.y, &o.pos.z,
                        &o.rotX, &o.rotY, &o.scale) == 7 && objCount < MAX_OBJ)
            objs[objCount++] = o;
        line = nl ? nl + 1 : NULL;
    }
    Recount();
    snprintf(status, sizeof status, "Dimuat: %d objek", objCount);
}

static void LoadScene(bool quiet)
{
#if defined(__EMSCRIPTEN__)
    static char buf[SCENE_BUF];
    int n = js_load(SAVE_KEY, buf, SCENE_BUF);
    if (n < 0) { if (!quiet) snprintf(status, sizeof status, "Belum ada simpanan"); return; }
    if (n >= SCENE_BUF) n = SCENE_BUF - 1;
    buf[n] = 0;
    ParseScene(buf);
#else
    char *txt = LoadFileText(SAVE_FILE);
    if (!txt) { if (!quiet) snprintf(status, sizeof status, "Tidak ada %s", SAVE_FILE); return; }
    ParseScene(txt);
    UnloadFileText(txt);
#endif
}

/* ======================= undo / redo ======================= */
static void TakeSnap(Snap *s)
{
    s->count = objCount; s->cw = cellW; s->ch = cellH;
    memcpy(s->o, objs, objCount * sizeof(Obj));
}

static void ApplySnap(const Snap *s)
{
    objCount = s->count; cellW = s->cw; cellH = s->ch;
    memcpy(objs, s->o, objCount * sizeof(Obj));
    Recount();
    if (selected >= objCount) selected = objCount - 1;
}

static bool SameAsLast(void)
{
    return last.count == objCount && last.cw == cellW && last.ch == cellH &&
           memcmp(last.o, objs, objCount * sizeof(Obj)) == 0;
}

static void PushSnap(Snap *st, int *n, const Snap *s)
{
    if (*n == UNDO_MAX) { memmove(&st[0], &st[1], (UNDO_MAX - 1) * sizeof(Snap)); (*n)--; }
    st[(*n)++] = *s;
}

/* dipanggil tiap frame: kalau ada perubahan, simpan keadaan sebelumnya ke undo */
static void TrackChanges(void)
{
    if (SameAsLast()) return;
    PushSnap(undoSt, &undoN, &last);
    redoN = 0;
    TakeSnap(&last);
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

/* ======================= gambar ======================= */
static void DrawObj(const Obj *o, bool sel)
{
    int cx = o->cell % cols, cy = o->cell / cols;
    float u0 = (float)(cx * cellW) / atlas.width, u1 = (float)((cx + 1) * cellW) / atlas.width;
    float v0 = (float)(cy * cellH) / atlas.height, v1 = (float)((cy + 1) * cellH) / atlas.height;
    float hw = cellW / PPU * o->scale * 0.5f, hh = cellH / PPU * o->scale * 0.5f;

    rlPushMatrix();
    rlTranslatef(o->pos.x, o->pos.y, o->pos.z);
    rlRotatef(o->rotY, 0, 1, 0);
    rlRotatef(o->rotX, 1, 0, 0);
    rlSetTexture(atlas.id);
    rlBegin(RL_QUADS);
    rlColor4ub(255, 255, 255, 255);
    rlNormal3f(0, 0, 1);
    rlTexCoord2f(u0, v1); rlVertex3f(-hw, -hh, 0);
    rlTexCoord2f(u1, v1); rlVertex3f( hw, -hh, 0);
    rlTexCoord2f(u1, v0); rlVertex3f( hw,  hh, 0);
    rlTexCoord2f(u0, v0); rlVertex3f(-hw,  hh, 0);
    rlEnd();
    rlSetTexture(0);
    if (sel) {
        Vector3 a = { -hw, -hh, 0 }, b = { hw, -hh, 0 }, c = { hw, hh, 0 }, d = { -hw, hh, 0 };
        DrawLine3D(a, b, YELLOW); DrawLine3D(b, c, YELLOW);
        DrawLine3D(c, d, YELLOW); DrawLine3D(d, a, YELLOW);
    }
    rlPopMatrix();
}

static int CmpFar(const void *pa, const void *pb)
{
    Vector3 a = objs[*(const int *)pa].pos, b = objs[*(const int *)pb].pos;
    float da = (a.x - gCam.x) * (a.x - gCam.x) + (a.y - gCam.y) * (a.y - gCam.y) + (a.z - gCam.z) * (a.z - gCam.z);
    float db = (b.x - gCam.x) * (b.x - gCam.x) + (b.y - gCam.y) * (b.y - gCam.y) + (b.z - gCam.z) * (b.z - gCam.z);
    return (da < db) - (da > db); /* terjauh dulu */
}

/* baris inspector:  label [-] nilai [+] */
static void Row(float x, float y, float w, const char *label, float *v, float step, float mn, float mx)
{
    GuiLabel((Rectangle){ x, y, 58, rowH }, label);
    if (GuiButton((Rectangle){ x + 58, y, 34, rowH }, "-")) *v -= step;
    GuiLabel((Rectangle){ x + 98, y, w - 98 - 38, rowH }, TextFormat("%.2f", *v));
    if (GuiButton((Rectangle){ x + w - 34, y, 34, rowH }, "+")) *v += step;
    if (*v < mn) *v = mn;
    if (*v > mx) *v = mx;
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
    const int TH = 40, LW = 200, RW = 240, BH = 170;
    Rectangle vp = { LW, TH, W - LW - RW, H - TH - BH };
    if (vp.width < 16) vp.width = 16;
    if (vp.height < 16) vp.height = 16;
    Vector2 m = GetMousePosition();

    if ((int)vp.width != rt.texture.width || (int)vp.height != rt.texture.height) {
        UnloadRenderTexture(rt);
        rt = LoadRenderTexture((int)vp.width, (int)vp.height);
    }

    /* pintasan keyboard (desktop) */
    if (IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL)) {
        if (IsKeyPressed(KEY_Z)) DoUndo();
        if (IsKeyPressed(KEY_Y)) DoRedo();
    }

    /* desktop: seret file PNG ke jendela untuk ganti atlas */
    if (IsFileDropped()) {
        FilePathList fl = LoadDroppedFiles();
        if (fl.count > 0 && (IsFileExtension(fl.paths[0], ".png") || IsFileExtension(fl.paths[0], ".jpg"))) {
            Image img = LoadImage(fl.paths[0]);
            if (img.data) {
                SetAtlasImage(img);
                snprintf(status, sizeof status, "Atlas dimuat %dx%d", atlas.width, atlas.height);
            }
        }
        UnloadDroppedFiles(fl);
    }

    /* kamera orbit: seret di viewport */
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(m, vp)) { dragging = true; prevM = m; }
    if (IsMouseButtonReleased(MOUSE_BUTTON_LEFT)) dragging = false;
    if (dragging) {
        Vector2 d = { m.x - prevM.x, m.y - prevM.y };
        prevM = m;
        if (d.x > 50) d.x = 50;
        if (d.x < -50) d.x = -50;
        if (d.y > 50) d.y = 50;
        if (d.y < -50) d.y = -50;
        camYaw -= d.x * 0.01f;
        camPitch += d.y * 0.01f;
        if (camPitch > 1.5f) camPitch = 1.5f;
        if (camPitch < -1.5f) camPitch = -1.5f;
    }
    if (CheckCollisionPointRec(m, vp)) camDist -= GetMouseWheelMove() * 0.6f;
    if (camDist < 1.5f) camDist = 1.5f;
    if (camDist > 60) camDist = 60;

    Camera3D cam = { 0 };
    cam.target = camTarget;
    cam.up = (Vector3){ 0, 1, 0 };
    cam.fovy = 45;
    cam.projection = CAMERA_PERSPECTIVE;
    cam.position = (Vector3){ camTarget.x + camDist * cosf(camPitch) * sinf(camYaw),
                              camTarget.y + camDist * sinf(camPitch),
                              camTarget.z + camDist * cosf(camPitch) * cosf(camYaw) };
    gCam = cam.position;

    /* gambar dunia ke render texture */
    static int order[MAX_OBJ];
    for (int i = 0; i < objCount; i++) order[i] = i;
    qsort(order, objCount, sizeof(int), CmpFar);

    BeginTextureMode(rt);
    ClearBackground((Color){ 40, 44, 52, 255 });
    BeginMode3D(cam);
    DrawGrid(20, 1.0f);
    rlDisableBackfaceCulling();
    for (int i = 0; i < objCount; i++) DrawObj(&objs[order[i]], order[i] == selected);
    rlEnableBackfaceCulling();
    EndMode3D();
    EndTextureMode();

    BeginDrawing();
    ClearBackground((Color){ 32, 34, 40, 255 });
    DrawTextureRec(rt.texture, (Rectangle){ 0, 0, vp.width, -vp.height }, (Vector2){ vp.x, vp.y }, WHITE);
    DrawText(status, (int)vp.x + 8, (int)(vp.y + vp.height) - 22, 16, LIGHTGRAY);

    /* ===== bar atas ===== */
    DrawRectangle(0, 0, W, TH, (Color){ 50, 54, 62, 255 });
    DrawText("PNG 3D Editor", 10, 11, 20, RAYWHITE);
    if (GuiButton((Rectangle){ 200, 5, 90, 30 }, "Simpan")) SaveScene(false);
    if (GuiButton((Rectangle){ 296, 5, 90, 30 }, "Muat")) LoadScene(false);
    if (GuiButton((Rectangle){ 392, 5, 40, 30 }, "+")) camDist -= 1.0f;
    if (GuiButton((Rectangle){ 438, 5, 40, 30 }, "-")) camDist += 1.0f;
    if (undoN == 0) GuiSetState(STATE_DISABLED);
    if (GuiButton((Rectangle){ 484, 5, 70, 30 }, "Undo")) DoUndo();
    GuiSetState(STATE_NORMAL);
    if (redoN == 0) GuiSetState(STATE_DISABLED);
    if (GuiButton((Rectangle){ 560, 5, 70, 30 }, "Redo")) DoRedo();
    GuiSetState(STATE_NORMAL);
    if (GuiButton((Rectangle){ 636, 5, 100, 30 }, "Buka PNG")) {
#if defined(__EMSCRIPTEN__)
        js_pick_atlas();
#else
        snprintf(status, sizeof status, "Seret file PNG ke jendela ini");
#endif
    }

    /* ===== kiri: Scene ===== */
    GuiPanel((Rectangle){ 0, TH, LW, H - TH }, "Scene");
    static char listText[MAX_OBJ * 20];
    listText[0] = 0;
    for (int i = 0; i < objCount; i++) {
        char item[24];
        snprintf(item, sizeof item, "%sObj %d (c%d)", i ? ";" : "", i, objs[i].cell);
        strcat(listText, item);
    }
    if (objCount == 0) strcpy(listText, "(kosong)");
    int active = selected;
    GuiListView((Rectangle){ 6, TH + 30, LW - 12, H - TH - 30 - 52 }, listText, &listScroll, &active);
    if (objCount > 0 && active >= 0 && active < objCount) selected = active;
    if (GuiButton((Rectangle){ 6, H - 44, 90, 36 }, "Tambah"))
        AddObj(selCell, (Vector3){ 0, cellH / PPU * 0.5f, 0 }, 0, 0, 1.0f);
    if (GuiButton((Rectangle){ 104, H - 44, 90, 36 }, "Hapus")) DeleteSelected();

    /* ===== kanan: Inspector ===== */
    GuiPanel((Rectangle){ W - RW, TH, RW, H - TH }, "Inspector");
    float ix = W - RW + 10, iw = RW - 20, iy = TH + 34;
    if (selected >= 0 && selected < objCount) {
        Obj *o = &objs[selected];
        /* k < 1 memampatkan inspector kalau layar pendek */
        float k = (H - iy - 6) / 368.0f;
        if (k > 1.0f) k = 1.0f;
        if (k < 0.7f) k = 0.7f;
        rowH = 30 * k;
        Row(ix, iy,           iw, "X",    &o->pos.x, 0.25f, -100, 100);
        Row(ix, iy + 34 * k,  iw, "Y",    &o->pos.y, 0.25f, -100, 100);
        Row(ix, iy + 68 * k,  iw, "Z",    &o->pos.z, 0.25f, -100, 100);
        Row(ix, iy + 102 * k, iw, "RotX", &o->rotX,  15.0f, -360, 360);
        Row(ix, iy + 136 * k, iw, "RotY", &o->rotY,  15.0f, -360, 360);
        Row(ix, iy + 170 * k, iw, "Skala", &o->scale, 0.25f, 0.25f, 20);
        rowH = 30;
        GuiLabel((Rectangle){ ix, iy + 208 * k, iw, 24 * k }, TextFormat("Potongan: %d", o->cell));
        if (GuiButton((Rectangle){ ix, iy + 234 * k, iw, 32 * k }, "Pakai potongan terpilih")) o->cell = selCell;
        GuiLabel((Rectangle){ ix, iy + 274 * k, iw, 24 * k }, "Tambah di sisi:");
        float bw = (iw - 6) / 2;
        if (GuiButton((Rectangle){ ix,          iy + 300 * k, bw, 32 * k }, "Kiri"))  AddSide(0);
        if (GuiButton((Rectangle){ ix + bw + 6, iy + 300 * k, bw, 32 * k }, "Kanan")) AddSide(1);
        if (GuiButton((Rectangle){ ix,          iy + 336 * k, bw, 32 * k }, "Atas"))  AddSide(2);
        if (GuiButton((Rectangle){ ix + bw + 6, iy + 336 * k, bw, 32 * k }, "Bawah")) AddSide(3);
    } else {
        GuiLabel((Rectangle){ ix, iy, iw, 60 }, "Pilih objek di\ndaftar Scene");
    }

    /* ===== bawah: Atlas ===== */
    float midW = W - LW - RW;
    GuiPanel((Rectangle){ LW, H - BH, midW, BH }, "Atlas (ketuk sel untuk memilih)");
    Rectangle pr = { LW + 8, H - BH + 30, midW - 200, BH - 38 };
    DrawRectangleRec(pr, (Color){ 20, 20, 24, 255 });
    float sc = fminf(pr.width / atlas.width, pr.height / atlas.height);
    DrawTextureEx(atlas, (Vector2){ pr.x, pr.y }, 0, sc, WHITE);
    for (int c = 0; c <= cols; c++)
        DrawLineV((Vector2){ pr.x + c * cellW * sc, pr.y }, (Vector2){ pr.x + c * cellW * sc, pr.y + rows * cellH * sc }, Fade(WHITE, 0.3f));
    for (int r = 0; r <= rows; r++)
        DrawLineV((Vector2){ pr.x, pr.y + r * cellH * sc }, (Vector2){ pr.x + cols * cellW * sc, pr.y + r * cellH * sc }, Fade(WHITE, 0.3f));
    DrawRectangleLinesEx((Rectangle){ pr.x + (selCell % cols) * cellW * sc, pr.y + (selCell / cols) * cellH * sc,
                                      cellW * sc, cellH * sc }, 2, YELLOW);
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(m, pr)) {
        int cx = (int)((m.x - pr.x) / sc / cellW), cy = (int)((m.y - pr.y) / sc / cellH);
        if (cx >= 0 && cx < cols && cy >= 0 && cy < rows) selCell = cy * cols + cx;
    }
    float cx0 = LW + midW - 186;
    float tw = cellW, th = cellH;
    Row(cx0, H - BH + 34, 178, "Lebar", &tw, 8, 8, 1024);
    Row(cx0, H - BH + 68, 178, "Tinggi", &th, 8, 8, 1024);
    if ((int)tw != cellW || (int)th != cellH) { cellW = (int)tw; cellH = (int)th; Recount(); }
    GuiLabel((Rectangle){ cx0, H - BH + 106, 178, 24 }, TextFormat("Sel terpilih: %d", selCell));
    GuiLabel((Rectangle){ cx0, H - BH + 130, 178, 24 }, TextFormat("Grid: %d x %d", cols, rows));
    EndDrawing();

    /* catat perubahan untuk undo, dan simpan otomatis setelah 1,5 detik tanpa perubahan */
    TrackChanges();
    if (dirty && GetTime() - lastChange > 1.5) { SaveScene(true); dirty = false; }
}

int main(void)
{
    SetConfigFlags(FLAG_WINDOW_RESIZABLE);
    InitWindow(960, 540, "PNG 3D Editor");
    SetTargetFPS(60);
    GuiSetStyle(DEFAULT, TEXT_SIZE, 18);
    GuiSetStyle(LISTVIEW, LIST_ITEMS_HEIGHT, 30);
    rt = LoadRenderTexture(540, 300);
#if defined(__EMSCRIPTEN__)
    js_init();
#endif
    LoadAtlas();
    LoadScene(true);
    TakeSnap(&last);
#if defined(__EMSCRIPTEN__)
    emscripten_set_main_loop(Frame, 0, 1);
#else
    while (!WindowShouldClose()) Frame();
#endif
    UnloadRenderTexture(rt);
    UnloadTexture(atlas);
    CloseWindow();
    return 0;
}

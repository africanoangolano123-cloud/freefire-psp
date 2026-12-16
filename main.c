#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspgu.h>
#include <pspgum.h>
#include <psputils.h>
#include <malloc.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

PSP_MODULE_INFO("FreeFirePSP", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);

#define BUF_WIDTH  512
#define SCR_WIDTH  480
#define SCR_HEIGHT 272
#define PI_F 3.14159265f

#define NUM_CHARS   4
#define MODEL_MAP   0
#define MODEL_CHAR0 1
#define MODEL_GUN0  5
#define MODEL_VOX   9
#define MODEL_ITEMS 10

#define MAX_BULLETS 48
#define MAX_ITEMS   32

static unsigned int __attribute__((aligned(16))) list[262144];

/* ---------- Formato do ficheiro game.dat ---------- */
typedef struct {
    uint32_t nparts; float bmin[3]; float bmax[3];
    uint32_t hasRig; float pivot[8][3]; float gun[3]; uint32_t pad;
} ModelHdr;
typedef struct {
    uint32_t tw, th, fmt, nverts, nidx, toff, voff, ioff, group, pad[3];
} PartHdr;
typedef struct {
    uint32_t nx, nz, nwords; float cell, vox, minx, minz, ybase, sx, sy, sz; uint32_t pad;
} VoxHdr;
typedef struct { uint32_t n, p0, p1, p2; } ItemsHdr;
typedef struct { float x, y, z; uint32_t type; } ItemRec;

/* pivôs: 0 anca E, 1 anca D, 2 ombro E, 3 ombro D,
          4 cotovelo E (arma), 5 cotovelo D (arma), 6 cotovelo E (livre), 7 cotovelo D (livre) */

static unsigned char *g_data = NULL;
static char g_base[256] = "";
static const VoxHdr *g_vox = NULL;
static const uint32_t *g_vw = NULL;

static int load_game_data(void) {
    char path[300];
    snprintf(path, sizeof(path), "%sgame.dat", g_base);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_data = (unsigned char *)memalign(16, size);
    if (!g_data) { fclose(f); return 0; }
    fread(g_data, 1, size, f);
    fclose(f);
    if (memcmp(g_data, "PSB1", 4) != 0) return 0;
    sceKernelDcacheWritebackAll();
    return 1;
}

static const unsigned char *model_ptr(int i) {
    uint32_t off = ((uint32_t *)(g_data + 8))[i];
    return g_data + off;
}

/* ---------- Colisões 3D (voxels): paredes, escadas, chão ---------- */
static int vox_get(int ix, int iz, int k) {
    if (ix < 0 || iz < 0 || ix >= (int)g_vox->nx || iz >= (int)g_vox->nz) return 1;
    if (k < 0) return 1;
    if (k >= (int)(g_vox->nwords * 32)) return 0;
    return (g_vw[((size_t)iz * g_vox->nx + ix) * g_vox->nwords + (k >> 5)] >> (k & 31)) & 1;
}
static int ix_of(float x) { return (int)floorf((x - g_vox->minx) / g_vox->cell); }
static int iz_of(float z) { return (int)floorf((z - g_vox->minz) / g_vox->cell); }
static int k_of(float y)  { return (int)floorf((y - g_vox->ybase) / g_vox->vox); }

static int solid_at(float x, float y, float z) {
    return vox_get(ix_of(x), iz_of(z), k_of(y));
}

/* altura do chão em (x,z): a superfície mais alta até 0.55 m acima de y */
static float floor_at(float x, float z, float y) {
    int ix = ix_of(x), iz = iz_of(z);
    if (ix < 0 || iz < 0 || ix >= (int)g_vox->nx || iz >= (int)g_vox->nz) return -1000.0f;
    int kmax = (int)(g_vox->nwords * 32) - 1;
    int k = k_of(y + 0.55f);
    if (k > kmax) k = kmax;
    for (; k >= 0; k--)
        if (vox_get(ix, iz, k)) return g_vox->ybase + (k + 0.5f) * g_vox->vox;
    return -1000.0f;
}

static int clear_at(float x, float z, float f) {
    int ix = ix_of(x), iz = iz_of(z);
    int k0 = k_of(f + 0.6f), k1 = k_of(f + 1.8f);
    for (int k = k0; k <= k1; k++)
        if (vox_get(ix, iz, k)) return 0;
    return 1;
}

static int can_stand(float x, float z, float y, float *outf) {
    const float r = 0.28f;
    float f = floor_at(x, z, y);
    if (f < -500.0f) return 0;
    if (!clear_at(x, z, f) || !clear_at(x - r, z - r, f) || !clear_at(x + r, z - r, f) ||
        !clear_at(x - r, z + r, f) || !clear_at(x + r, z + r, f)) return 0;
    *outf = f;
    return 1;
}

/* ---------- Desenho de modelos ---------- */
static void draw_part(const unsigned char *m, const PartHdr *p) {
    if (p->fmt == 0) {
        sceGuTexMode(GU_PSM_5650, 0, 0, 0);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
        sceGuDisable(GU_ALPHA_TEST);
    } else {
        sceGuTexMode(GU_PSM_4444, 0, 0, 0);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0x40, 0xff);
    }
    sceGuTexImage(0, p->tw, p->th, p->tw, m + p->toff);
    sceGumDrawArray(GU_TRIANGLES,
                    GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_INDEX_16BIT | GU_TRANSFORM_3D,
                    p->nidx, m + p->ioff, m + p->voff);
}

static void rot_about(const float *pv, float angle) {
    ScePspFVector3 a = { pv[0], pv[1], pv[2] };
    ScePspFVector3 b = { -pv[0], -pv[1], -pv[2] };
    sceGumTranslate(&a);
    sceGumRotateX(angle);
    sceGumTranslate(&b);
}

typedef struct {
    float leg;       /* balanço das pernas */
    float armSwing;  /* balanço dos braços (sem arma) */
    float flex;      /* dobra do cotovelo */
    float kick;      /* recuo ao disparar (braços com arma) */
    int armed;
} Anim;

static void draw_model(int i, const Anim *an) {
    const unsigned char *m = model_ptr(i);
    const ModelHdr *h = (const ModelHdr *)m;
    for (uint32_t k = 0; k < h->nparts; k++) {
        const PartHdr *p = (const PartHdr *)(m + sizeof(ModelHdr) + k * sizeof(PartHdr));
        uint32_t g = p->group;
        if (!h->hasRig || g == 0 || !an) { draw_part(m, p); continue; }

        if (g == 1 || g == 2) {                       /* pernas */
            sceGumPushMatrix();
            rot_about(h->pivot[g - 1], g == 1 ? an->leg : -an->leg);
            draw_part(m, p);
            sceGumPopMatrix();
            continue;
        }
        int hold = (g >= 3 && g <= 6);
        if (hold != an->armed) continue;              /* só a pose que interessa */
        int side = hold ? ((g == 3 || g == 5) ? 0 : 1) : ((g == 7 || g == 9) ? 0 : 1);
        int upper = hold ? (g <= 4) : (g <= 8);
        float ua, fa;
        if (hold) { ua = an->kick + 0.03f * an->flex; fa = 0.15f * an->flex; }
        else {
            float sgn = (side == 0) ? -1.0f : 1.0f;   /* braço contrário à perna */
            ua = sgn * an->armSwing;
            fa = -0.35f * fabsf(an->armSwing) - 0.15f * an->flex;
        }
        sceGumPushMatrix();
        rot_about(h->pivot[2 + side], ua);
        if (!upper) rot_about(h->pivot[(hold ? 4 : 6) + side], fa);
        draw_part(m, p);
        sceGumPopMatrix();
    }
}

/* ---------- Formas simples sem textura ---------- */
typedef struct { unsigned int color; float x, y, z; } CVertex;

static void draw_cube(float cx, float cy, float cz, float h, unsigned int color) {
    static const int faces[6][4] = {
        {0,1,3,2},{4,5,7,6},{0,2,6,4},{1,3,7,5},{0,1,5,4},{2,3,7,6}
    };
    CVertex *v = (CVertex *)sceGuGetMemory(36 * sizeof(CVertex));
    int n = 0;
    for (int f = 0; f < 6; f++) {
        CVertex q[4];
        for (int k = 0; k < 4; k++) {
            int i = faces[f][k];
            q[k].color = color;
            q[k].x = cx + ((i & 1) ? h : -h);
            q[k].y = cy + ((i & 2) ? h : -h);
            q[k].z = cz + ((i & 4) ? h : -h);
        }
        v[n++] = q[0]; v[n++] = q[1]; v[n++] = q[2];
        v[n++] = q[0]; v[n++] = q[2]; v[n++] = q[3];
    }
    sceGumDrawArray(GU_TRIANGLES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D, 36, 0, v);
}

static void rect2d(CVertex *v, int *n, float x0, float y0, float x1, float y1, unsigned int c) {
    v[*n].color = c; v[*n].x = x0; v[*n].y = y0; v[*n].z = 0; (*n)++;
    v[*n].color = c; v[*n].x = x1; v[*n].y = y1; v[*n].z = 0; (*n)++;
}

static void draw_hud(float aimT, int canPickup) {
    CVertex *v = (CVertex *)sceGuGetMemory(24 * sizeof(CVertex));
    int n = 0;
    float g = 10.0f - 6.0f * aimT, l = 8.0f, cx = SCR_WIDTH / 2.0f, cy = SCR_HEIGHT / 2.0f;
    unsigned int c = 0xFFFFFFFF;
    rect2d(v, &n, cx - g - l, cy - 1, cx - g, cy + 1, c);
    rect2d(v, &n, cx + g, cy - 1, cx + g + l, cy + 1, c);
    rect2d(v, &n, cx - 1, cy - g - l, cx + 1, cy - g, c);
    rect2d(v, &n, cx - 1, cy + g, cx + 1, cy + g + l, c);
    rect2d(v, &n, cx - 1, cy - 1, cx + 1, cy + 1, 0xFF0000FF);
    if (canPickup) {                       /* seta amarela: carrega em cima para apanhar */
        unsigned int y = 0xFF00E6FF; float ay = 200.0f;
        rect2d(v, &n, cx - 1, ay, cx + 1, ay + 3, y);
        rect2d(v, &n, cx - 3, ay + 3, cx + 3, ay + 6, y);
        rect2d(v, &n, cx - 5, ay + 6, cx + 5, ay + 9, y);
        rect2d(v, &n, cx - 7, ay + 9, cx + 7, ay + 12, y);
        rect2d(v, &n, cx - 2, ay + 12, cx + 2, ay + 22, y);
    }
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, n, 0, v);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_DEPTH_TEST);
}

/* ---------- Botão HOME ---------- */
static int exit_callback(int arg1, int arg2, void *common) {
    sceKernelExitGame();
    return 0;
}

static int callback_thread(SceSize args, void *argp) {
    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

static void setup_callbacks(void) {
    int thid = sceKernelCreateThread("update_thread", callback_thread, 0x11, 0xFA0, 0, 0);
    if (thid >= 0) sceKernelStartThread(thid, 0, 0);
}

/* ---------- Gráficos ---------- */
static void init_gu(void) {
    sceGuInit();
    sceGuStart(GU_DIRECT, list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUF_WIDTH);
    sceGuDispBuffer(SCR_WIDTH, SCR_HEIGHT, (void *)0x88000, BUF_WIDTH);
    sceGuDepthBuffer((void *)0x110000, BUF_WIDTH);
    sceGuOffset(2048 - (SCR_WIDTH / 2), 2048 - (SCR_HEIGHT / 2));
    sceGuViewport(2048, 2048, SCR_WIDTH, SCR_HEIGHT);
    sceGuDepthRange(65535, 0);
    sceGuScissor(0, 0, SCR_WIDTH, SCR_HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDepthFunc(GU_GEQUAL);
    sceGuEnable(GU_DEPTH_TEST);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuShadeModel(GU_SMOOTH);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_REPEAT, GU_REPEAT);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}

/* Ecrã vermelho = não encontrou o game.dat */
static void error_screen(void) {
    while (1) {
        sceGuStart(GU_DIRECT, list);
        sceGuClearColor(0xFF0000AA);
        sceGuClear(GU_COLOR_BUFFER_BIT);
        sceGuFinish();
        sceGuSync(0, 0);
        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }
}

static float wrap_angle(float a) {
    while (a > PI_F) a -= 2 * PI_F;
    while (a < -PI_F) a += 2 * PI_F;
    return a;
}

typedef struct { float x, y, z, dx, dy, dz; int life; } Bullet;
typedef struct { float x, y, z; int type; int active; } Item;

/* ---------- Programa principal ---------- */
int main(int argc, char *argv[]) {
    setup_callbacks();

    if (argc > 0 && argv[0]) {
        strncpy(g_base, argv[0], sizeof(g_base) - 1);
        char *slash = strrchr(g_base, '/');
        if (slash) *(slash + 1) = '\0'; else g_base[0] = '\0';
    }

    init_gu();
    if (!load_game_data()) error_screen();

    g_vox = (const VoxHdr *)model_ptr(MODEL_VOX);
    g_vw = (const uint32_t *)((const unsigned char *)g_vox + sizeof(VoxHdr));

    Item items[MAX_ITEMS];
    int numItems = 0;
    {
        const ItemsHdr *ih = (const ItemsHdr *)model_ptr(MODEL_ITEMS);
        const ItemRec *ir = (const ItemRec *)((const unsigned char *)ih + sizeof(ItemsHdr));
        for (uint32_t i = 0; i < ih->n && numItems < MAX_ITEMS; i++, numItems++) {
            items[numItems].x = ir[i].x; items[numItems].y = ir[i].y; items[numItems].z = ir[i].z;
            items[numItems].type = (int)ir[i].type; items[numItems].active = 1;
        }
    }

    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    float px = g_vox->sx, py = g_vox->sy, pz = g_vox->sz, face = 0.0f;
    float camYaw = 0.0f, camPitch = 0.30f, aimT = 0.0f;
    float phase = 0.0f, amp = 0.0f, recoil = 0.0f, spin = 0.0f;
    int character = 0, weapon = -1, cooldown = 0, flash = 0;
    unsigned int prevButtons = 0;
    Bullet bullets[MAX_BULLETS];
    memset(bullets, 0, sizeof(bullets));

    while (1) {
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned int pressed = pad.Buttons & ~prevButtons;
        prevButtons = pad.Buttons;
        spin += 0.04f;

        if (pressed & PSP_CTRL_SELECT) character = (character + 1) % NUM_CHARS;

        /* câmera nos botões da direita */
        if (pad.Buttons & PSP_CTRL_SQUARE)   camYaw += 0.05f;
        if (pad.Buttons & PSP_CTRL_CIRCLE)   camYaw -= 0.05f;
        if (pad.Buttons & PSP_CTRL_TRIANGLE) camPitch -= 0.03f;
        if (pad.Buttons & PSP_CTRL_CROSS)    camPitch += 0.03f;
        if (camPitch < -0.25f) camPitch = -0.25f;
        if (camPitch > 1.0f)   camPitch = 1.0f;

        int armed  = (weapon >= 0);
        int aiming = (pad.Buttons & PSP_CTRL_LTRIGGER) != 0;
        int firing = armed && (pad.Buttons & PSP_CTRL_RTRIGGER) != 0;
        aimT += ((aiming ? 1.0f : 0.0f) - aimT) * 0.2f;

        /* arma mais próxima ao alcance */
        int nearItem = -1; float nearD = 1.8f;
        for (int i = 0; i < numItems; i++) {
            if (!items[i].active) continue;
            float dx = items[i].x - px, dz = items[i].z - pz;
            float d = sqrtf(dx * dx + dz * dz);
            if (d < nearD && fabsf(items[i].y - py) < 1.5f) { nearD = d; nearItem = i; }
        }
        if ((pressed & PSP_CTRL_UP) && nearItem >= 0) {         /* apanhar (seta de cima) */
            int old = weapon;
            weapon = items[nearItem].type;
            if (old >= 0) items[nearItem].type = old; else items[nearItem].active = 0;
        } else if ((pressed & PSP_CTRL_DOWN) && armed) {        /* largar (seta de baixo) */
            int slot = -1;
            for (int i = 0; i < numItems; i++) if (!items[i].active) { slot = i; break; }
            if (slot < 0 && numItems < MAX_ITEMS) slot = numItems++;
            if (slot >= 0) {
                items[slot].x = px + sinf(face) * 0.9f; items[slot].z = pz + cosf(face) * 0.9f;
                items[slot].y = py; items[slot].type = weapon; items[slot].active = 1;
                weapon = -1;
            }
        }
        armed = (weapon >= 0);

        /* movimento */
        float ax = ((int)pad.Lx - 128) / 128.0f;
        float ay = ((int)pad.Ly - 128) / 128.0f;
        float mag = sqrtf(ax * ax + ay * ay);
        if (mag < 0.2f) { ax = 0; ay = 0; mag = 0; }
        if (mag > 1.0f) mag = 1.0f;

        float targetFace = face;
        int turn = 0;
        if (mag > 0) {
            float fx = sinf(camYaw), fz = cosf(camYaw);
            float rx = -cosf(camYaw), rz = sinf(camYaw);
            float mx = fx * (-ay) + rx * ax;
            float mz = fz * (-ay) + rz * ax;
            float spd = (0.04f + 0.07f * mag) * (aiming ? 0.55f : 1.0f);
            float f;
            if (can_stand(px + mx * spd, pz, py, &f)) px += mx * spd;
            if (can_stand(px, pz + mz * spd, py, &f)) pz += mz * spd;
            targetFace = atan2f(mx, mz);
            turn = 1;
            phase += mag * 0.30f;
        }
        if (aiming || firing) { targetFace = camYaw; turn = 1; }
        if (turn) face += wrap_angle(targetFace - face) * 0.25f;
        amp += (mag - amp) * 0.2f;

        /* subir escadas / cair */
        float fl = floor_at(px, pz, py);
        if (fl > -500.0f) {
            if (fl > py) { py += 0.10f; if (py > fl) py = fl; }
            else         { py -= 0.20f; if (py < fl) py = fl; }
        } else {
            py -= 0.2f;
            if (py < -4.0f) { px = g_vox->sx; py = g_vox->sy; pz = g_vox->sz; }
        }

        Anim an;
        an.leg = sinf(phase) * 0.75f * amp;
        an.armSwing = sinf(phase) * 0.65f * amp;
        an.flex = sinf(phase * 2.0f) * amp;
        an.kick = -0.12f * recoil;
        an.armed = armed;
        float bob = fabsf(sinf(phase)) * 0.05f * amp;

        /* câmera (com colisão contra paredes) */
        float dist = 4.5f - 2.2f * aimT;
        float fov = 65.0f - 18.0f * aimT;
        float rxc = -cosf(camYaw), rzc = sinf(camYaw);
        ScePspFVector3 center = { px + rxc * 0.55f * aimT, py + 1.45f, pz + rzc * 0.55f * aimT };
        ScePspFVector3 eye = {
            center.x - sinf(camYaw) * cosf(camPitch) * dist,
            center.y + sinf(camPitch) * dist,
            center.z - cosf(camYaw) * cosf(camPitch) * dist
        };
        for (int s = 1; s <= 12; s++) {
            float t = s / 12.0f;
            float qx = center.x + (eye.x - center.x) * t;
            float qy = center.y + (eye.y - center.y) * t;
            float qz = center.z + (eye.z - center.z) * t;
            if (solid_at(qx, qy, qz)) {
                float tt = (s > 2 ? s - 2 : 1) / 12.0f;
                eye.x = center.x + (eye.x - center.x) * tt;
                eye.y = center.y + (eye.y - center.y) * tt;
                eye.z = center.z + (eye.z - center.z) * tt;
                break;
            }
        }
        if (eye.y < py + 0.3f) eye.y = py + 0.3f;

        /* posição da arma e da boca do cano */
        const ModelHdr *ch = (const ModelHdr *)model_ptr(MODEL_CHAR0 + character);
        float sf = sinf(face), cf = cosf(face);
        float gx = ch->gun[0], gy = ch->gun[1] + bob, gz = ch->gun[2] - 0.06f * recoil;
        float mzl = gz + 0.50f;
        float muzX = px + gx * cf + mzl * sf;
        float muzY = py + gy;
        float muzZ = pz - gx * sf + mzl * cf;

        /* disparo */
        if (cooldown > 0) cooldown--;
        if (firing && cooldown == 0) {
            cooldown = 6; recoil = 1.0f; flash = 2;
            float cdx = center.x - eye.x, cdy = center.y - eye.y, cdz = center.z - eye.z;
            float cl = sqrtf(cdx * cdx + cdy * cdy + cdz * cdz);
            float tx = eye.x + cdx / cl * 40.0f, ty = eye.y + cdy / cl * 40.0f, tz = eye.z + cdz / cl * 40.0f;
            float dx = tx - muzX, dy = ty - muzY, dz = tz - muzZ;
            float dl = sqrtf(dx * dx + dy * dy + dz * dz);
            for (int b = 0; b < MAX_BULLETS; b++) {
                if (bullets[b].life <= 0) {
                    bullets[b].x = muzX; bullets[b].y = muzY; bullets[b].z = muzZ;
                    bullets[b].dx = dx / dl * 1.6f; bullets[b].dy = dy / dl * 1.6f; bullets[b].dz = dz / dl * 1.6f;
                    bullets[b].life = 60;
                    break;
                }
            }
        }
        recoil *= 0.7f;
        if (flash > 0) flash--;

        /* balas (6 passos por frame para não atravessar paredes finas) */
        for (int b = 0; b < MAX_BULLETS; b++) {
            if (bullets[b].life <= 0) continue;
            for (int s = 0; s < 6; s++) {
                bullets[b].x += bullets[b].dx / 6.0f;
                bullets[b].y += bullets[b].dy / 6.0f;
                bullets[b].z += bullets[b].dz / 6.0f;
                if (bullets[b].y < -0.4f || bullets[b].y > 60.0f ||
                    solid_at(bullets[b].x, bullets[b].y, bullets[b].z)) {
                    bullets[b].life = 0; break;
                }
            }
            bullets[b].life--;
        }

        /* ---------- desenho ---------- */
        sceGuStart(GU_DIRECT, list);
        sceGuClearColor(0xFFEBCE87);
        sceGuClearDepth(0);
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
        sceGuEnable(GU_TEXTURE_2D);

        sceGumMatrixMode(GU_PROJECTION);
        sceGumLoadIdentity();
        sceGumPerspective(fov, 16.0f / 9.0f, 0.2f, 1000.0f);

        ScePspFVector3 up = { 0.0f, 1.0f, 0.0f };
        sceGumMatrixMode(GU_VIEW);
        sceGumLoadIdentity();
        sceGumLookAt(&eye, &center, &up);

        sceGumMatrixMode(GU_MODEL);

        sceGumLoadIdentity();
        draw_model(MODEL_MAP, NULL);

        /* armas no chão */
        for (int i = 0; i < numItems; i++) {
            if (!items[i].active) continue;
            float dx = items[i].x - px, dz = items[i].z - pz;
            if (dx * dx + dz * dz > 400.0f) continue;
            ScePspFVector3 ip = { items[i].x, items[i].y + 0.75f + sinf(spin * 2.0f) * 0.08f, items[i].z };
            sceGumLoadIdentity();
            sceGumTranslate(&ip);
            sceGumRotateY(spin);
            draw_model(MODEL_GUN0 + items[i].type, NULL);
        }

        /* personagem */
        ScePspFVector3 pos = { px, py + bob, pz };
        sceGumLoadIdentity();
        sceGumTranslate(&pos);
        sceGumRotateY(face);
        draw_model(MODEL_CHAR0 + character, &an);

        /* arma na mão (acompanha o recuo dos braços) */
        if (armed) {
            if (ch->hasRig) rot_about(ch->pivot[3], an.kick);
            ScePspFVector3 gp = { ch->gun[0], ch->gun[1], gz };
            sceGumTranslate(&gp);
            draw_model(MODEL_GUN0 + weapon, NULL);
        }

        /* marcadores das armas, balas e clarão do tiro */
        sceGumLoadIdentity();
        sceGuDisable(GU_TEXTURE_2D);
        sceGuDisable(GU_ALPHA_TEST);
        for (int i = 0; i < numItems; i++) {
            if (!items[i].active) continue;
            float dx = items[i].x - px, dz = items[i].z - pz;
            if (dx * dx + dz * dz > 400.0f) continue;
            draw_cube(items[i].x, items[i].y + 0.06f, items[i].z, (i == nearItem) ? 0.16f : 0.09f, 0xFF00E6FF);
        }
        for (int b = 0; b < MAX_BULLETS; b++)
            if (bullets[b].life > 0)
                draw_cube(bullets[b].x, bullets[b].y, bullets[b].z, 0.05f, 0xFF00E6FF);
        if (flash > 0) draw_cube(muzX, muzY, muzZ, 0.10f, 0xFF30A0FF);
        sceGuEnable(GU_TEXTURE_2D);

        draw_hud(aimT, nearItem >= 0);

        sceGuFinish();
        sceGuSync(0, 0);
        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }

    sceKernelExitGame();
    return 0;
}

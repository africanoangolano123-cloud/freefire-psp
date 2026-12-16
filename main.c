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
#define MAP_LIMIT  38.0f

#define NUM_CHARS   4
#define NUM_WEAPONS 4
#define MODEL_MAP   0
#define MODEL_CHAR0 1
#define MODEL_GUN0  5

static unsigned int __attribute__((aligned(16))) list[262144];

/* ---------- Formato do ficheiro game.dat ---------- */
typedef struct { uint32_t nparts; float bmin[3]; float bmax[3]; uint32_t pad; } ModelHdr;
typedef struct { uint32_t tw, th, fmt, nverts, nidx, toff, voff, ioff; } PartHdr;

static unsigned char *g_data = NULL;
static char g_base[256] = "";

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

static void draw_model(int i) {
    const unsigned char *m = model_ptr(i);
    const ModelHdr *h = (const ModelHdr *)m;
    for (uint32_t k = 0; k < h->nparts; k++) {
        const PartHdr *p = (const PartHdr *)(m + sizeof(ModelHdr) + k * sizeof(PartHdr));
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

    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    float px = 0.0f, pz = 0.0f, face = 0.0f, camYaw = 0.0f;
    int character = 0, weapon = 0;
    unsigned int prevButtons = 0;
    const float camDist = 4.5f, camHeight = 2.6f, speed = 0.08f;

    while (1) {
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned int pressed = pad.Buttons & ~prevButtons;
        prevButtons = pad.Buttons;

        if (pressed & PSP_CTRL_TRIANGLE) character = (character + 1) % NUM_CHARS;
        if (pressed & PSP_CTRL_SQUARE)   weapon = (weapon + 1) % NUM_WEAPONS;

        if (pad.Buttons & PSP_CTRL_LTRIGGER) camYaw -= 0.04f;
        if (pad.Buttons & PSP_CTRL_RTRIGGER) camYaw += 0.04f;

        float ax = ((int)pad.Lx - 128) / 128.0f;
        float ay = ((int)pad.Ly - 128) / 128.0f;
        if (fabsf(ax) < 0.2f) ax = 0;
        if (fabsf(ay) < 0.2f) ay = 0;

        if (ax != 0 || ay != 0) {
            float fx = sinf(camYaw), fz = cosf(camYaw);
            float rx = -cosf(camYaw), rz = sinf(camYaw);
            float mx = fx * (-ay) + rx * ax;
            float mz = fz * (-ay) + rz * ax;
            px += mx * speed;
            pz += mz * speed;
            if (px >  MAP_LIMIT) px =  MAP_LIMIT;
            if (px < -MAP_LIMIT) px = -MAP_LIMIT;
            if (pz >  MAP_LIMIT) pz =  MAP_LIMIT;
            if (pz < -MAP_LIMIT) pz = -MAP_LIMIT;
            face = atan2f(mx, mz);
        }

        sceGuStart(GU_DIRECT, list);
        sceGuClearColor(0xFFEBCE87);
        sceGuClearDepth(0);
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);

        sceGumMatrixMode(GU_PROJECTION);
        sceGumLoadIdentity();
        sceGumPerspective(65.0f, 16.0f / 9.0f, 0.3f, 1000.0f);

        ScePspFVector3 eye = { px - sinf(camYaw) * camDist, camHeight, pz - cosf(camYaw) * camDist };
        ScePspFVector3 center = { px, 1.4f, pz };
        ScePspFVector3 up = { 0.0f, 1.0f, 0.0f };
        sceGumMatrixMode(GU_VIEW);
        sceGumLoadIdentity();
        sceGumLookAt(&eye, &center, &up);

        sceGumMatrixMode(GU_MODEL);

        /* mapa */
        sceGumLoadIdentity();
        draw_model(MODEL_MAP);

        /* personagem */
        ScePspFVector3 pos = { px, 0.0f, pz };
        sceGumLoadIdentity();
        sceGumTranslate(&pos);
        sceGumRotateY(face);
        draw_model(MODEL_CHAR0 + character);

        /* arma na mão (a posição pode ser afinada depois) */
        ScePspFVector3 hand = { -0.25f, 1.15f, 0.45f };
        sceGumTranslate(&hand);
        draw_model(MODEL_GUN0 + weapon);

        sceGuFinish();
        sceGuSync(0, 0);
        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }

    sceKernelExitGame();
    return 0;
}

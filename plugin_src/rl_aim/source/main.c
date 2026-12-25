// rl_aim - Rocket League (PS4) OFFLINE bot + ball assist, GoldHEN plugin
// Status: never compiled, never tested in-game.
#include <math.h>
#include <stdint.h>
#include <orbis/_types/pad.h>
#include "plugin_common.h"
#include "Common.h"
#include <Patcher.h>

attr_public const char *g_pluginName = "rl_aim";
attr_public const char *g_pluginDesc = "Rocket League offline ball assist";
attr_public const char *g_pluginAuth = "prism";
attr_public u32 g_pluginVersion = 0x00000100;

// ---------- BUILD-DEPENDENT VALUES (all UNKNOWN) ----------
// UNSET is different from a real 0. RVA = relative to the eboot base.
#define UNSET UINT64_MAX
#define MAX_CHAIN 6

typedef struct { uint64_t rva; int n; uint64_t off[MAX_CHAIN]; } Chain;

static const char *CFG_TITLE_ID = "";   // e.g. "CUSAxxxxx", shown by your console
static const char *CFG_VERSION  = "";   // game update version

static Chain CFG_WORLDINFO = { UNSET, 0, {0} };  // -> WorldInfo
static Chain CFG_BALL      = { UNSET, 0, {0} };  // -> ball actor
static Chain CFG_CAR       = { UNSET, 0, {0} };  // -> your car actor

static uint64_t OFF_NETMODE  = UNSET;  // uint8 in WorldInfo
static uint64_t OFF_LOCATION = UNSET;  // float[3] in actor
static uint64_t OFF_VELOCITY = UNSET;  // float[3] in actor
static uint64_t OFF_ROTATION = UNSET;  // int32[3] pitch,yaw,roll in actor

// ---------- TUNING (assumptions, adjust after testing) ----------
#define NETMODE_STANDALONE 0      // UE3 NM_Standalone = offline
#define GRAVITY_Z   (-650.0f)     // default gravity, mutators change it
#define BALL_REST_Z 93.0f
#define CAR_SPEED   1400.0f       // used for the intercept estimate
#define STEER_GAIN  2.0f
#define INVERT_STEER 0

#define BTN_L3     0x0002
#define BTN_R3     0x0004
#define BTN_L2     0x0100
#define BTN_R2     0x0200
#define BTN_R1     0x0800
#define BTN_CIRCLE 0x2000   // boost (default bindings assumed)
#define BTN_CROSS  0x4000   // jump
#define BTN_SQUARE 0x8000   // powerslide / air roll
#define BTN_TOUCH  0x100000 // open/close menu
#define BTN_UP     0x0010
#define BTN_RIGHT  0x0020
#define BTN_DOWN   0x0040
#define BTN_LEFT   0x0080
#define BTN_L1     0x0400

// bot tuning (assumptions)
#define GOAL_Y       5120.0f  // standard arena
#define ATTACK_SIGN  1.0f     // flip to -1.0f if it shoots at your own goal

// ---------- safe reads ----------
static uint64_t g_base = 0;

static int readable(uint64_t a, size_t n) {
    void *start = 0, *end = 0;
    int prot = 0;
    if (a < 0x10000) return 0;
    if (sceKernelQueryMemoryProtection((void *)a, &start, &end, &prot) != 0) return 0;
    return (prot & 1) && a + n <= (uint64_t)end;
}

static int rd(uint64_t a, void *out, size_t n) {
    if (!readable(a, n)) return 0;
    memcpy(out, (const void *)a, n);
    return 1;
}

static int resolve(const Chain *c, uint64_t *out) {
    uint64_t p;
    if (!g_base || c->rva == UNSET) return 0;
    if (!rd(g_base + c->rva, &p, sizeof(p))) return 0;
    for (int i = 0; i < c->n; i++)
        if (!rd(p + c->off[i], &p, sizeof(p))) return 0;
    if (!readable(p, 8)) return 0;
    *out = p;
    return 1;
}

// Fail closed: if "offline" cannot be proven, the aimbot stays off.
static int is_offline(void) {
    uint64_t wi;
    uint8_t mode;
    if (OFF_NETMODE == UNSET || !resolve(&CFG_WORLDINFO, &wi)) return 0;
    if (!rd(wi + OFF_NETMODE, &mode, 1)) return 0;
    return mode == NETMODE_STANDALONE;
}

typedef struct { float x, y, z; } Vec3;
typedef struct { Vec3 ball, ballVel, car; int32_t rot[3]; } State;

static int read_state(State *s) {
    uint64_t ball, car;
    if (OFF_LOCATION == UNSET || OFF_VELOCITY == UNSET || OFF_ROTATION == UNSET) return 0;
    if (!resolve(&CFG_BALL, &ball) || !resolve(&CFG_CAR, &car)) return 0;
    return rd(ball + OFF_LOCATION, &s->ball, sizeof(Vec3)) &&
           rd(ball + OFF_VELOCITY, &s->ballVel, sizeof(Vec3)) &&
           rd(car + OFF_LOCATION, &s->car, sizeof(Vec3)) &&
           rd(car + OFF_ROTATION, s->rot, sizeof(s->rot));
}

// ---------- mechanic macros (all timings are guesses) ----------
typedef struct { uint16_t ms; uint32_t btn; uint8_t lx, ly; } Step;
typedef struct { const Step *steps; int count; } Macro;

static const Step S_MUSTY[] = {
    {120, BTN_CROSS, 128, 128}, {260, 0, 128, 0}, {50, 0, 128, 128},
    {100, BTN_CROSS, 128, 255}, {500, 0, 128, 128}};
static const Step S_FRONTFLIP[] = {
    {80, BTN_CROSS, 128, 128}, {60, 0, 128, 0},
    {80, BTN_CROSS, 128, 0}, {700, 0, 128, 128}};
static const Step S_HALFFLIP[] = {
    {80, BTN_CROSS, 128, 255}, {60, 0, 128, 255}, {90, BTN_CROSS, 128, 255},
    {250, BTN_CIRCLE, 128, 0}, {350, BTN_SQUARE, 255, 0}, {200, 0, 128, 128}};

static const Step S_SPEEDFLIP[] = {
    {80, BTN_CROSS | BTN_CIRCLE, 190, 128}, {40, BTN_CIRCLE, 190, 128},
    {60, BTN_CROSS | BTN_CIRCLE, 225, 0}, {450, BTN_CIRCLE, 190, 255},
    {250, BTN_CIRCLE, 128, 128}};
static const Step S_WAVEDASH[] = {
    {60, BTN_CROSS, 128, 128}, {350, 0, 128, 190},
    {80, BTN_CROSS, 128, 0}, {300, 0, 128, 128}};
static const Step S_FASTAERIAL[] = {
    {200, BTN_CROSS | BTN_CIRCLE, 128, 255}, {30, BTN_CIRCLE, 128, 128},
    {60, BTN_CROSS | BTN_CIRCLE, 128, 128}, {200, BTN_CIRCLE, 128, 255}};

#define MACRO(a) { a, (int)(sizeof(a) / sizeof(a[0])) }
static const Macro M_MUSTY     = MACRO(S_MUSTY);
static const Macro M_FRONTFLIP = MACRO(S_FRONTFLIP);
static const Macro M_HALFFLIP  = MACRO(S_HALFFLIP);
static const Macro M_SPEEDFLIP = MACRO(S_SPEEDFLIP);
static const Macro M_WAVEDASH  = MACRO(S_WAVEDASH);
static const Macro M_FASTAERIAL = MACRO(S_FASTAERIAL);

static const Macro *g_macro = 0;
static uint64_t g_macro_start = 0;

static void start_macro(const Macro *m) {
    if (g_macro) return;
    g_macro = m;
    g_macro_start = sceKernelGetProcessTime();
}

static int run_macro(OrbisPadData *d) {
    if (!g_macro) return 0;
    uint64_t ms = (sceKernelGetProcessTime() - g_macro_start) / 1000, end = 0;
    for (int i = 0; i < g_macro->count; i++) {
        const Step *st = &g_macro->steps[i];
        end += st->ms;
        if (ms < end) {
            d->buttons &= ~(BTN_CROSS | BTN_CIRCLE | BTN_SQUARE);
            d->buttons |= st->btn;
            d->leftStick.x = st->lx;
            d->leftStick.y = st->ly;
            return 1;
        }
    }
    g_macro = 0;
    return 0;
}

// ---------- ball assist ----------
static void aim(OrbisPadData *d, const State *s) {
    float dx = s->ball.x - s->car.x, dy = s->ball.y - s->car.y;
    float dist = sqrtf(dx * dx + dy * dy);
    float t = fminf(dist / CAR_SPEED, 2.0f);

    // predicted ball position (no wall bounces)
    float px = s->ball.x + s->ballVel.x * t;
    float py = s->ball.y + s->ballVel.y * t;
    float pz = s->ball.z + s->ballVel.z * t + 0.5f * GRAVITY_Z * t * t;
    if (pz < BALL_REST_Z) pz = BALL_REST_Z;

    float yaw = s->rot[1] * (6.2831853f / 65536.0f);
    float err = atan2f(py - s->car.y, px - s->car.x) - yaw;
    err = atan2f(sinf(err), cosf(err));

    float steer = fmaxf(-1.0f, fminf(1.0f, err * STEER_GAIN));
    if (INVERT_STEER) steer = -steer;

    d->leftStick.x = (uint8_t)(128.0f + steer * 127.0f);
    d->analogButtons.r2 = 255;      // throttle

    float height = s->ball.z - s->car.z;
    if (dist < 180.0f && height > 100.0f && height < 250.0f)
        start_macro(&M_MUSTY);                       // ball on car
    else if (dist < 300.0f && pz - s->car.z > 150.0f && pz - s->car.z < 350.0f)
        d->buttons |= BTN_CROSS;                     // simple jump hit
}

// ---------- bot ----------
static float clamp1(float v) { return fmaxf(-1.0f, fminf(1.0f, v)); }
static uint8_t axis(float v) { return (uint8_t)(128.0f + clamp1(v) * 127.0f); }

static void bot(OrbisPadData *d, const State *s) {
    static uint64_t air_start = 0;
    uint64_t now = sceKernelGetProcessTime();

    float dx = s->ball.x - s->car.x, dy = s->ball.y - s->car.y;
    float dist = sqrtf(dx * dx + dy * dy);
    float height = s->ball.z - s->car.z;
    float t = fminf(dist / CAR_SPEED, 2.0f);
    float px = s->ball.x + s->ballVel.x * t;
    float py = s->ball.y + s->ballVel.y * t;

    // drive to a point behind the ball, on the line to the opponent goal
    float gx = -px, gy = ATTACK_SIGN * GOAL_Y - py;
    float gl = sqrtf(gx * gx + gy * gy) + 1.0f;
    float offset = fminf(dist * 0.4f, 900.0f);
    float tx = px - gx / gl * offset, ty = py - gy / gl * offset;

    float yaw = s->rot[1] * (6.2831853f / 65536.0f);
    float err = atan2f(ty - s->car.y, tx - s->car.x) - yaw;
    err = atan2f(sinf(err), cosf(err));
    float steer = clamp1(err * STEER_GAIN) * (INVERT_STEER ? -1.0f : 1.0f);

    // the bot owns the controls
    d->buttons &= ~(BTN_CROSS | BTN_CIRCLE | BTN_SQUARE | BTN_L2);
    d->leftStick.x = axis(steer);
    d->leftStick.y = 128;
    d->analogButtons.l2 = 0;
    d->analogButtons.r2 = 255;
    d->buttons |= BTN_R2;

    // basic aerial: point the nose at the ball and boost
    if (air_start) {
        uint64_t ms = (now - air_start) / 1000;
        float want = atan2f(height, dist + 1.0f);
        float have = (int16_t)s->rot[0] * (6.2831853f / 65536.0f);
        d->leftStick.y = axis((want - have) * 2.0f);  // down = nose up
        if (ms < 120 || (ms > 200 && ms < 260)) d->buttons |= BTN_CROSS;
        if (ms < 200) d->leftStick.y = 255;
        if (ms >= 200 && ms < 260) { d->leftStick.x = 128; d->leftStick.y = 128; }
        if (fabsf(want - have) < 0.5f) d->buttons |= BTN_CIRCLE;
        if (ms > 2000 || (ms > 600 && s->car.z < 30.0f)) air_start = 0;
        return;
    }
    if (s->car.z > 30.0f) return;                     // airborne or on a wall

    if (fabsf(err) > 2.6f && dist > 800.0f) start_macro(&M_HALFFLIP);
    else if (fabsf(err) > 1.4f) d->buttons |= BTN_SQUARE;   // powerslide turn
    else if (dist < 180.0f && height > 100.0f && height < 250.0f)
        start_macro(&M_MUSTY);
    else if (height > 350.0f && dist < 1500.0f && fabsf(err) < 0.25f)
        air_start = now;
    else if (dist < 300.0f && height > 120.0f && height < 320.0f)
        d->buttons |= BTN_CROSS;                      // jump shot
    else if (dist < 350.0f && height < 120.0f && fabsf(err) < 0.3f)
        start_macro(&M_FRONTFLIP);                    // flip shot
    else if (dist > 2000.0f && fabsf(err) < 0.2f)
        d->buttons |= BTN_CIRCLE;                     // boost
}

// ---------- menu (PS4 notifications, no renderer needed) ----------
enum { F_MUSTY, F_FRONT, F_HALF, F_SPEED, F_WAVE, F_AERIAL, F_BOOST,
       F_AIM, F_BOT, F_COUNT };

static const char *F_NAME[F_COUNT] = {
    "Musty (L3)", "Front-Flip (hoch)", "Half-Flip (runter)",
    "Speed-Flip (rechts)", "Wavedash (links)", "Fast-Aerial (L1)",
    "Auto-Boost bei Vollgas", "Ball-Aimbot (R1)", "Bot"};

static int g_on[F_COUNT] = {1, 1, 1, 1, 1, 1, 0, 0, 0};
static int g_menu = 0, g_sel = 0;

static int has_offsets(void) {
    return g_base && OFF_NETMODE != UNSET && OFF_LOCATION != UNSET &&
           OFF_VELOCITY != UNSET && OFF_ROTATION != UNSET;
}

static void show_item(void) {
    int locked = (g_sel == F_AIM || g_sel == F_BOT) && !has_offsets();
    Notify(TEX_ICON_SYSTEM, "RL Menu %d/%d\n%s: %s", g_sel + 1, F_COUNT,
           F_NAME[g_sel],
           locked ? "GESPERRT (Offsets fehlen)" : g_on[g_sel] ? "AN" : "AUS");
}

static void menu_input(uint32_t pressed) {
    if (pressed & BTN_DOWN) g_sel = (g_sel + 1) % F_COUNT;
    if (pressed & BTN_UP)   g_sel = (g_sel + F_COUNT - 1) % F_COUNT;
    if (pressed & BTN_CROSS) {
        if (!((g_sel == F_AIM || g_sel == F_BOT) && !has_offsets()))
            g_on[g_sel] = !g_on[g_sel];
    }
    if (pressed & (BTN_UP | BTN_DOWN | BTN_CROSS)) show_item();
}

// ---------- data collector: finds UE3 GNames / GObjects at runtime ----------
// Range = RW segment of the user's decrypted eboot.bin (program headers).
#define DATA_RVA   0x2e00000ULL
#define DATA_END   0x30391c8ULL

static int has_text(uint64_t entry, const char *txt, int *off, int *wide) {
    uint8_t buf[0x40];
    int len = (int)strlen(txt);
    if (!rd(entry, buf, sizeof(buf))) return 0;
    for (int w = 0; w < 2; w++) {
        for (int o = 0; o + (len + 1) * (w + 1) <= (int)sizeof(buf); o++) {
            int k = 0;
            while (k <= len && buf[o + k * (w + 1)] == (uint8_t)txt[k] &&
                   (!w || buf[o + k * 2 + 1] == 0)) k++;
            if (k > len) { *off = o; *wide = w; return 1; }
        }
    }
    return 0;
}

static void hex_line(FILE *f, const char *tag, int idx, uint64_t addr, int n) {
    uint8_t buf[0x100];
    if (n > (int)sizeof(buf) || !rd(addr, buf, n)) return;
    fprintf(f, "%s %d @%llx:", tag, idx, (unsigned long long)addr);
    for (int i = 0; i < n; i++) fprintf(f, "%s%02x", (i % 8) ? "" : " ", buf[i]);
    fprintf(f, "\n");
}

static void collect(void) {
    struct proc_info info;
    if (sys_sdk_proc_info(&info) != 0) return;
    FILE *f = fopen("/data/rl_aim_dump.txt", "w");
    if (!f) { Notify(TEX_ICON_SYSTEM, "Datei nicht schreibbar"); return; }
    Notify(TEX_ICON_SYSTEM, "Sammle Daten, bitte warten");

    uint64_t base = info.base_address;
    int found_names = 0, found_objs = 0;
    fprintf(f, "title=%s version=%s base=%llx\n", info.titleid, info.version,
            (unsigned long long)base);

    for (uint64_t a = base + DATA_RVA; a + 16 <= base + DATA_END; a += 8) {
        struct { uint64_t data; int32_t num, max; } arr;
        if (!rd(a, &arr, sizeof(arr))) continue;
        if (arr.num < 1000 || arr.max < arr.num || arr.max > 4000000) continue;
        if (arr.data < 0x10000 || (arr.data & 7)) continue;

        uint64_t e[2];
        int off, wide, off2, wide2;
        if (!rd(arr.data, e, sizeof(e))) continue;

        if (found_names < 3 && has_text(e[0], "None", &off, &wide) &&
            has_text(e[1], "ByteProperty", &off2, &wide2)) {
            fprintf(f, "GNAMES rva=%llx num=%d off=%d wide=%d\n",
                    (unsigned long long)(a - base), arr.num, off, wide);
            for (int i = 0; i < 40; i++) {
                uint64_t p;
                if (rd(arr.data + i * 8ULL, &p, 8)) hex_line(f, "N", i, p, 0x40);
            }
            found_names++;
        } else if (found_objs < 3 && arr.num > 20000) {
            int good = 0;
            for (int i = 0; i < 200; i++) {
                uint64_t obj, vt;
                if (rd(arr.data + i * 8ULL, &obj, 8) && rd(obj, &vt, 8) &&
                    vt >= base && vt < base + DATA_END) good++;
            }
            if (good < 150) continue;
            fprintf(f, "GOBJECTS rva=%llx num=%d good=%d\n",
                    (unsigned long long)(a - base), arr.num, good);
            for (int i = 0; i < 60; i++) {
                uint64_t obj;
                if (rd(arr.data + i * 8ULL, &obj, 8)) hex_line(f, "O", i, obj, 0x100);
            }
            found_objs++;
        }
        fflush(f);
    }
    fprintf(f, "done names=%d objects=%d\n", found_names, found_objs);
    fclose(f);
    Notify(TEX_ICON_SYSTEM, "Fertig: Namen %d, Objekte %d\n/data/rl_aim_dump.txt",
           found_names, found_objs);
}

static void on_pad(OrbisPadData *d) {
    static uint32_t prev = 0;
    uint32_t now = d->buttons, pressed = now & ~prev;
    prev = now;

    // L3 + R3 together = collect data
    if ((now & (BTN_L3 | BTN_R3)) == (BTN_L3 | BTN_R3) &&
        (pressed & (BTN_L3 | BTN_R3))) {
        g_macro = 0;
        collect();
        return;
    }

    if (pressed & BTN_TOUCH) {
        g_menu = !g_menu;
        g_macro = 0;
        if (g_menu) show_item();
        else Notify(TEX_ICON_SYSTEM, "RL Menu zu");
    }
    if (g_menu) {                    // the game gets no input meanwhile
        menu_input(pressed);
        d->buttons = 0;
        d->leftStick.x = d->leftStick.y = 128;
        d->rightStick.x = d->rightStick.y = 128;
        d->analogButtons.l2 = d->analogButtons.r2 = 0;
        return;
    }

    if ((pressed & BTN_L3)    && g_on[F_MUSTY])  start_macro(&M_MUSTY);
    if ((pressed & BTN_UP)    && g_on[F_FRONT])  start_macro(&M_FRONTFLIP);
    if ((pressed & BTN_DOWN)  && g_on[F_HALF])   start_macro(&M_HALFFLIP);
    if ((pressed & BTN_RIGHT) && g_on[F_SPEED])  start_macro(&M_SPEEDFLIP);
    if ((pressed & BTN_LEFT)  && g_on[F_WAVE])   start_macro(&M_WAVEDASH);
    if ((pressed & BTN_L1)    && g_on[F_AERIAL]) start_macro(&M_FASTAERIAL);

    if (run_macro(d)) return;
    if (g_on[F_BOOST] && d->analogButtons.r2 > 240) d->buttons |= BTN_CIRCLE;

    // state-based features need offsets and proven offline
    State st;
    if (!(g_on[F_BOT] || g_on[F_AIM])) return;
    if (!is_offline() || !read_state(&st)) return;
    if (g_on[F_BOT]) bot(d, &st);
    else if (now & BTN_R1) aim(d, &st);
}

// ---------- hooks (method taken from gamepad_helper) ----------
// scePadRead/ReadState are tiny wrappers around the *Ext functions, so their
// original code can't be called from a detour. Patch *Ext and call it directly.
int32_t scePadRead(int32_t handle, OrbisPadData *data, int32_t num);
int32_t scePadReadState(int32_t handle, OrbisPadData *data);
int32_t scePadReadExt(int32_t handle, OrbisPadData *data, int32_t num);
int32_t scePadReadStateExt(int32_t handle, OrbisPadData *data);
const char *sceKernelGetFsSandboxRandomWord(void);

HOOK_INIT(scePadRead);
HOOK_INIT(scePadReadState);
static Patcher g_patchRead, g_patchState;

int32_t scePadRead_hook(int32_t handle, OrbisPadData *data, int32_t num) {
    int32_t ret = scePadReadExt(handle, data, num);
    for (int i = 0; data && i < ret; i++) on_pad(&data[i]);
    return ret;
}

int32_t scePadReadState_hook(int32_t handle, OrbisPadData *data) {
    int32_t ret = scePadReadStateExt(handle, data);
    if (ret == 0 && data) on_pad(data);
    return ret;
}

s32 attr_public plugin_load(s32 argc, const char *argv[]) {
    struct proc_info info;
    char module[256];
    int h = 0;

    boot_ver();
    // eboot base is only trusted if title id AND version match the config
    if (sys_sdk_proc_info(&info) == 0 &&
        strcmp(info.titleid, CFG_TITLE_ID) == 0 &&
        strcmp(info.version, CFG_VERSION) == 0)
        g_base = info.base_address;

    snprintf(module, sizeof(module), "/%s/common/lib/libScePad.sprx",
             sceKernelGetFsSandboxRandomWord());
    sys_dynlib_load_prx(module, &h);

    uint8_t xor_ecx[5] = {0x31, 0xC9, 0x90, 0x90, 0x90};
    uint8_t xor_edx[5] = {0x31, 0xD2, 0x90, 0x90, 0x90};
    Patcher_Construct(&g_patchRead);
    Patcher_Construct(&g_patchState);
    Patcher_Install_Patch(&g_patchRead, (uint64_t)scePadReadExt, xor_ecx, sizeof(xor_ecx));
    Patcher_Install_Patch(&g_patchState, (uint64_t)scePadReadStateExt, xor_edx, sizeof(xor_edx));

    HOOK32(scePadRead);
    HOOK32(scePadReadState);
    Notify(TEX_ICON_SYSTEM, "rl_aim geladen\nTouchpad = Menu");
    return 0;
}

s32 attr_public plugin_unload(s32 argc, const char *argv[]) {
    UNHOOK(scePadRead);
    UNHOOK(scePadReadState);
    Patcher_Destroy(&g_patchRead);
    Patcher_Destroy(&g_patchState);
    return 0;
}

int module_start(size_t argc, const void *args) { return 0; }
int module_stop(size_t argc, const void *args) { return 0; }

// rl_aim - Rocket League (PS4) OFFLINE bot, GoldHEN plugin
// Touchpad = bot on/off. Runs only when the game reports standalone (offline).
// Brain: Nexto neural network (CC BY-NC-SA 4.0, see NOTICE). Not yet tested in-game.
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <orbis/_types/pad.h>
#include "plugin_common.h"
#include "Common.h"
#include <Patcher.h>

attr_public const char *g_pluginName = "rl_aim";
attr_public const char *g_pluginDesc = "Rocket League offline bot (Nexto)";
attr_public const char *g_pluginAuth = "prism";
attr_public u32 g_pluginVersion = 0x00000300;

// ---------- BUILD-DEPENDENT: CUSA01433 v02.81, from rl_aim_dump(2).txt ----------
// RVA_* are module-relative, all others are field offsets inside an object.
#define BUILD_TITLE    "CUSA01433"
#define BUILD_VERSION  "02.81"
#define RVA_GOBJECTS   0x2f76298ULL
#define RVA_GNAMES     0x2f762a8ULL
#define NAMEENTRY_TEXT 0x18   // UTF-16
#define UOBJ_INDEX     0x38
#define UOBJ_NAME      0x48
#define UOBJ_CLASS     0x50
#define ACT_LOCATION   0x90   // float[3]
#define ACT_ROTATION   0x9c   // int32 pitch,yaw,roll
#define ACT_WORLDINFO  0x130
#define ACT_VELOCITY   0x1a8  // float[3]
#define ACT_ANGVEL     0x1c0  // float[3], unit not verified (see ang_scale)
#define WI_NETMODE     0x508  // uint8, 0 = standalone
#define PAWN_PRI       0x410
#define PC_CAR         0xa38
#define CAR_FLAGS      0x818  // 0x4 jumped, 0x8 double jumped, 0x10 on ground
#define CAR_PRI        0x858
#define CAR_BOOSTCOMP  0x890
#define CAR_GAMEEVENT  0xae0
#define BOOST_AMOUNT   0x358  // float 0..1
#define GE_CARS        0x350  // TArray
#define GE_BALLS       0x9d0  // TArray
#define PRI_TEAM       0x2b0
#define TEAM_INDEX     0x280

#define BTN_L2     0x0100
#define BTN_R2     0x0200
#define BTN_CIRCLE 0x2000   // boost (default bindings assumed)
#define BTN_CROSS  0x4000   // jump
#define BTN_SQUARE 0x8000   // powerslide / air roll
#define BTN_TOUCH  0x100000

#define NX_BLOB "source/nexto.bin"
#include "nexto.h"

// ---------- safe reads ----------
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
static uint64_t ptr(uint64_t a) { uint64_t v = 0; return rd(a, &v, 8) ? v : 0; }

typedef struct { float x, y, z; } V3;
typedef struct { uint64_t data; int32_t num, max; } TArr;

// ---------- find the local player controller ----------
static uint64_t g_base = 0, g_pc = 0, g_pcClass = 0;

static int name_is(uint64_t obj, const TArr *names, const char *want) {
    int32_t idx;
    uint16_t c;
    if (!rd(obj + UOBJ_NAME, &idx, 4) || idx < 0 || idx >= names->num) return 0;
    uint64_t e = ptr(names->data + idx * 8ULL);
    if (!e) return 0;
    for (int i = 0;; i++) {
        if (!rd(e + NAMEENTRY_TEXT + i * 2ULL, &c, 2)) return 0;
        if (c != (uint8_t)want[i]) return 0;
        if (!c) return 1;
    }
}

static int pc_valid(void) {
    TArr objs;
    int32_t idx;
    if (!g_pc || !rd(g_base + RVA_GOBJECTS, &objs, sizeof(objs))) return 0;
    if (!rd(g_pc + UOBJ_INDEX, &idx, 4) || idx < 0 || idx >= objs.num) return 0;
    return ptr(objs.data + idx * 8ULL) == g_pc && ptr(g_pc + UOBJ_CLASS) == g_pcClass &&
           ptr(g_pc + PC_CAR);
}

static void find_pc(void) {
    static uint64_t last = 0;
    uint64_t now = sceKernelGetProcessTime();
    if (last && now - last < 3000000) return;   // at most every 3 s
    last = now;
    TArr objs, names;
    g_pc = 0;
    if (!rd(g_base + RVA_GOBJECTS, &objs, sizeof(objs)) ||
        !rd(g_base + RVA_GNAMES, &names, sizeof(names)) ||
        objs.num < 1000 || objs.num > 2000000) return;
    for (int i = 0; i < objs.num; i++) {
        uint64_t o = ptr(objs.data + i * 8ULL);
        if (!o) continue;
        uint64_t cls = ptr(o + UOBJ_CLASS);
        if (!cls) continue;
        if (g_pcClass ? cls != g_pcClass : !name_is(cls, &names, "PlayerController_TA"))
            continue;
        g_pcClass = cls;
        if (ptr(o + PC_CAR)) { g_pc = o; return; }
    }
}

// ---------- game state ----------
#define UU (6.2831853f / 65536.0f)
#define MAXC NX_MAXP

typedef struct {
    NxCar car[MAXC];
    uint64_t id[MAXC];
    uint32_t flags[MAXC];
    int n;                      // car[0] is us
    float ball[3], bvel[3], bang[3];
} State;

// Nexto wants rad/s. The game's unit is not verified, so switch to rotator units
// as soon as a value is far above the 6 rad/s cars and balls can reach.
static float g_ang_scale = 1.0f;
static int read_ang(uint64_t actor, float *out) {
    if (!rd(actor + ACT_ANGVEL, out, 12)) return 0;
    for (int i = 0; i < 3; i++) if (fabsf(out[i]) > 50.0f) g_ang_scale = UU;
    for (int i = 0; i < 3; i++) out[i] *= g_ang_scale;
    return 1;
}

static int read_car(uint64_t c, NxCar *out, uint32_t *flags) {
    int32_t r[3];
    if (!rd(c + ACT_LOCATION, out->pos, 12) || !rd(c + ACT_VELOCITY, out->vel, 12) ||
        !rd(c + ACT_ROTATION, r, 12) || !rd(c + CAR_FLAGS, flags, 4) ||
        !read_ang(c, out->ang)) return 0;
    float p = (int16_t)r[0] * UU, y = (int16_t)r[1] * UU, o = (int16_t)r[2] * UU;
    float cp = cosf(p), sp = sinf(p), cy = cosf(y), sy = sinf(y), cr = cosf(o), sr = sinf(o);
    out->fw[0] = cp * cy; out->fw[1] = cp * sy; out->fw[2] = sp;
    out->up[0] = -(cr * sp * cy + sr * sy); out->up[1] = cy * sr - cr * sp * sy;
    out->up[2] = cr * cp;
    uint64_t bc = ptr(c + CAR_BOOSTCOMP);
    out->boost = 0;
    if (bc) rd(bc + BOOST_AMOUNT, &out->boost, 4);
    uint64_t pri = ptr(c + CAR_PRI);
    uint64_t team = pri ? ptr(pri + PRI_TEAM) : 0;
    int32_t t = -1;
    if (team) rd(team + TEAM_INDEX, &t, 4);
    out->team = t;
    out->on_ground = (*flags & 0x10) != 0;
    out->has_flip = 1;
    return t == 0 || t == 1;
}

// a flip is gone after the second jump, or 1.45 s after the first one
static int has_flip(uint64_t id, uint32_t flags, uint64_t now) {
    static struct { uint64_t id, jumped_at; } t[16];
    int slot = (int)((id >> 4) % 16);
    if (t[slot].id != id) { t[slot].id = id; t[slot].jumped_at = 0; }
    if (flags & 0x10) { t[slot].jumped_at = 0; return 1; }
    if (flags & 0x8) return 0;
    if (!(flags & 0x4)) return 1;
    if (!t[slot].jumped_at) t[slot].jumped_at = now;
    return now - t[slot].jumped_at < 1450000;
}

static int read_state(State *s) {
    if (!pc_valid()) find_pc();
    if (!g_pc) return 0;
    uint64_t me = ptr(g_pc + PC_CAR);
    if (!me) return 0;

    // fail closed: no proof of "standalone" means no bot
    uint64_t wi = ptr(me + ACT_WORLDINFO);
    uint8_t mode = 0xff;
    if (!wi || !rd(wi + WI_NETMODE, &mode, 1) || mode != 0) return 0;

    uint64_t ge = ptr(me + CAR_GAMEEVENT);
    TArr balls, cars;
    if (!ge || !rd(ge + GE_BALLS, &balls, sizeof(balls)) || balls.num < 1 || balls.num > 8)
        return 0;
    uint64_t ball = ptr(balls.data);
    if (!ball || !rd(ball + ACT_LOCATION, s->ball, 12) ||
        !rd(ball + ACT_VELOCITY, s->bvel, 12) || !read_ang(ball, s->bang)) return 0;

    if (!read_car(me, &s->car[0], &s->flags[0])) return 0;
    s->id[0] = me;
    s->n = 1;
    if (rd(ge + GE_CARS, &cars, sizeof(cars)) && cars.num > 0 && cars.num <= 16) {
        for (int i = 0; i < cars.num && s->n < MAXC; i++) {
            uint64_t c = ptr(cars.data + i * 8ULL);
            if (!c || c == me) continue;
            if (read_car(c, &s->car[s->n], &s->flags[s->n])) { s->id[s->n] = c; s->n++; }
        }
    }
    uint64_t now = sceKernelGetProcessTime();
    for (int i = 0; i < s->n; i++) s->car[i].has_flip = has_flip(s->id[i], s->flags[i], now);
    return 1;
}

// ---------- flight log (saved when the bot is switched off) ----------
typedef struct { float t, pos[3], vel[3], ang[3], boost; unsigned flags; float ball[3], bvel[3];
                 int action, us; } LogRow;
#define LOG_N 4000
static LogRow g_log[LOG_N];
static unsigned g_logn = 0;

static void log_save(void) {
    if (!g_logn) return;
    FILE *f = fopen("/data/rl_aim_log.csv", "w");
    if (!f) return;
    fprintf(f, "t,x,y,z,vx,vy,vz,wx,wy,wz,boost,flags,bx,by,bz,bvx,bvy,bvz,action,"
               "think_us,ang_scale=%.6f\n", g_ang_scale);
    for (unsigned i = g_logn > LOG_N ? g_logn - LOG_N : 0; i < g_logn; i++) {
        const LogRow *r = &g_log[i % LOG_N];
        fprintf(f, "%.2f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.2f,%.2f,%.2f,%.2f,%u,"
                   "%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%d,%d\n", r->t, r->pos[0], r->pos[1],
                r->pos[2], r->vel[0], r->vel[1], r->vel[2], r->ang[0], r->ang[1], r->ang[2],
                r->boost, r->flags, r->ball[0], r->ball[1], r->ball[2], r->bvel[0],
                r->bvel[1], r->bvel[2], r->action, r->us);
    }
    fclose(f);
}

// ---------- kickoff (Nexto's own speedflip, durations in 1/120 s) ----------
typedef struct { int ticks; float act[8]; } Phase;  // thr steer pitch yaw roll jump boost slide
static const Phase KICK[] = {
    {44, {1, 0, 0, 0, 0, 0, 1, 0}},  {16, {1, -1, 0, 0, 0, 0, 1, 0}},
    { 8, {1, 0, 0, 0, 0, 1, 1, 0}},  { 4, {1, 0, 0, 0, 0, 0, 1, 0}},
    { 4, {1, 0, -0.7f, 0.8f, 0, 1, 1, 0}}, {52, {1, 0, 1, 0, 0, 0, 1, 0}},
    {40, {1, 0, 0.5f, 0, 1, 0, 0, 0}}};

static const float *kickoff(const State *s, uint64_t now) {
    static uint64_t start = 0;
    static float wait[8] = {1, 0, 0, 0, 0, 0, 1, 0};
    const NxCar *me = &s->car[0];
    int still = fabsf(s->ball[0]) < 10 && fabsf(s->ball[1]) < 10 &&
                fabsf(s->bvel[0]) < 10 && fabsf(s->bvel[1]) < 10;
    if (!still) { start = 0; return 0; }
    float mine = hypotf(me->pos[0], me->pos[1]);
    for (int i = 1; i < s->n; i++)                  // a clearly closer mate takes it
        if (s->car[i].team == me->team && hypotf(s->car[i].pos[0], s->car[i].pos[1]) < mine - 10)
            return 0;
    if (!start) {
        if (hypotf(me->vel[0], me->vel[1]) < 60.0f) return wait;    // countdown
        start = now;
    }
    int tick = (int)((now - start) * 120 / 1000000);
    for (unsigned i = 0; i < sizeof(KICK) / sizeof(KICK[0]); i++) {
        if (tick < KICK[i].ticks) return KICK[i].act;
        tick -= KICK[i].ticks;
    }
    return 0;
}

// ---------- action -> controller ----------
static void apply(OrbisPadData *d, const float *a, int on_ground) {
    float thr = a[0], steer = a[1], pitch = a[2], yaw = a[3], roll = a[4];
    int jump = a[5] > 0, boost = a[6] > 0, slide = a[7] > 0;

    d->buttons &= ~(BTN_CROSS | BTN_CIRCLE | BTN_SQUARE | BTN_L2 | BTN_R2);
    d->analogButtons.l2 = d->analogButtons.r2 = 0;
    d->rightStick.x = d->rightStick.y = 128;
    if (thr > 0) { d->analogButtons.r2 = (uint8_t)(thr * 255); d->buttons |= BTN_R2; }
    if (thr < 0) { d->analogButtons.l2 = (uint8_t)(-thr * 255); d->buttons |= BTN_L2; }
    if (boost) d->buttons |= BTN_CIRCLE;
    if (jump) d->buttons |= BTN_CROSS;

    float x = on_ground && !jump ? steer : yaw;
    if (!on_ground && roll != 0) {
        if (jump) { if (x == 0) x = roll; }             // side dodge
        else if (yaw == 0) { x = roll; d->buttons |= BTN_SQUARE; }  // air roll
    }
    if (on_ground && slide && !jump) d->buttons |= BTN_SQUARE;
    d->leftStick.x = (uint8_t)(128.0f + x * 127.0f);
    d->leftStick.y = (uint8_t)(128.0f + pitch * 127.0f);        // stick down = nose up
}

// ---------- the bot: one decision every 8 physics ticks (15 per second) ----------
static float g_prev[8];
static int g_action = -1;
static uint64_t g_next = 0;

static void bot_reset(void) { memset(g_prev, 0, sizeof(g_prev)); g_action = -1; g_next = 0; }

static void bot(OrbisPadData *d, const State *s) {
    static float kv[NX_MAXE * 24], q[32], logits[NX_ACT];
    uint64_t now = sceKernelGetProcessTime();
    int think_us = 0, fresh = 0;

    if (now >= g_next) {
        int n = nx_obs(s->car, s->n, s->ball, s->bvel, s->bang, g_prev, q, kv);
        g_action = nx_forward(q, kv, n, logits);
        memcpy(g_prev, nx.actions + g_action * 8, sizeof(g_prev));
        think_us = (int)(sceKernelGetProcessTime() - now);
        g_next = now + 66667;
        fresh = 1;
    }
    const float *k = kickoff(s, now);
    if (k) memcpy(g_prev, k, sizeof(g_prev));
    apply(d, k ? k : g_prev, s->car[0].on_ground);

    if (fresh) {
        const NxCar *m = &s->car[0];
        LogRow *r = &g_log[g_logn++ % LOG_N];
        r->t = now / 1e6f;
        memcpy(r->pos, m->pos, 12); memcpy(r->vel, m->vel, 12); memcpy(r->ang, m->ang, 12);
        r->boost = m->boost; r->flags = s->flags[0];
        memcpy(r->ball, s->ball, 12); memcpy(r->bvel, s->bvel, 12);
        r->action = k ? -1 : g_action; r->us = think_us;
    }
}

static void on_pad(OrbisPadData *d) {
    static uint32_t prev = 0;
    static int on = 0, ready = 0;
    uint32_t now = d->buttons, pressed = now & ~prev;
    prev = now;

    if (pressed & BTN_TOUCH) {
        on = !on;
        bot_reset();
        if (!on) log_save();
        if (on && g_base && !ready) { nx_init(); ready = 1; }
        if (on && !g_base) Notify(TEX_ICON_SYSTEM, "Falsche Spielversion - Bot gesperrt");
        else Notify(TEX_ICON_SYSTEM, on ? "Bot AN (Nexto)" : "Bot AUS");
    }
    if (!on || !g_base) return;

    static State s;
    if (read_state(&s)) bot(d, &s);
    else bot_reset();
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
    // offsets are only valid for this exact title and version
    if (sys_sdk_proc_info(&info) == 0 &&
        strcmp(info.titleid, BUILD_TITLE) == 0 &&
        strcmp(info.version, BUILD_VERSION) == 0)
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
    Notify(TEX_ICON_SYSTEM, "rl_aim geladen\nTouchpad = Bot an/aus");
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

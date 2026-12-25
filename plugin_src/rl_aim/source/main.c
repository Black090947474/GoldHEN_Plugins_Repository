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

// ---------- data collector, stage 2: UE3 reflection + live objects ----------
// Source: rl_aim_dump.txt from CUSA01433 v02.81 (user's console).
// RVAs are module-relative; struct offsets were read from that dump.
#define BUILD_TITLE     "CUSA01433"
#define BUILD_VERSION   "02.81"
#define RVA_GOBJECTS    0x2f76298ULL   // TArray<UObject*>
#define RVA_GNAMES      0x2f762a8ULL   // TArray<FNameEntry*>
#define NAMEENTRY_TEXT  0x18           // UTF-16
#define UOBJ_OUTER      0x40
#define UOBJ_NAME       0x48           // int32 index
#define UOBJ_CLASS      0x50

typedef struct { uint64_t data; int32_t num, max; } TArr;
static TArr g_names, g_objs;

static int name_of(uint64_t obj, char *out, int cap) {
    int32_t idx;
    uint64_t entry;
    uint16_t c;
    out[0] = 0;
    if (!rd(obj + UOBJ_NAME, &idx, 4) || idx < 0 || idx >= g_names.num) return 0;
    if (!rd(g_names.data + idx * 8ULL, &entry, 8)) return 0;
    for (int i = 0; i < cap - 1; i++) {
        if (!rd(entry + NAMEENTRY_TEXT + i * 2ULL, &c, 2)) return 0;
        out[i] = (char)c;
        out[i + 1] = 0;
        if (!c) return 1;
    }
    return 1;
}

static int listed(const char *s, const char *const *list) {
    for (; *list; list++)
        if (strcmp(s, *list) == 0) return 1;
    return 0;
}

// classes/structs whose property layout we need
static const char *const OWNERS[] = {
    "Object", "Field", "Struct", "Actor", "Pawn", "Controller", "PlayerController",
    "PlayerReplicationInfo", "Info", "ZoneInfo", "WorldInfo", "TeamInfo",
    "GameReplicationInfo", "Vehicle", "SVehicle", "Vehicle_TA", "Car_TA",
    "Ball_TA", "RBActor_TA", "CarComponent_TA", "CarComponent_Boost_TA",
    "CarComponent_Jump_TA", "CarComponent_Dodge_TA", "CarComponent_DoubleJump_TA",
    "PRI_TA", "PlayerController_TA", "GameEvent_TA", "GameEvent_Team_TA",
    "GameEvent_Soccar_TA", "Team_TA", "Team_Soccar_TA", "VehicleInput",
    "Vector", "Rotator", 0};

// live objects to sample
static const char *const LIVE[] = {
    "WorldInfo", "Ball_TA", "Car_TA", "PlayerController_TA", "PRI_TA",
    "CarComponent_Boost_TA", "CarComponent_Jump_TA", "CarComponent_Dodge_TA",
    "Team_Soccar_TA", 0};

static void dump_bytes(FILE *f, uint64_t addr, int n) {
    uint8_t buf[0x100];
    for (int o = 0; o < n; o += 0x100) {
        if (!rd(addr + o, buf, sizeof(buf))) break;
        fprintf(f, " +%x:", o);
        for (int i = 0; i < 0x100; i++) fprintf(f, "%s%02x", (i % 8) ? "" : " ", buf[i]);
        fprintf(f, "\n");
    }
}

static void collect(void) {
    struct proc_info info;
    if (sys_sdk_proc_info(&info) != 0) return;
    if (strcmp(info.titleid, BUILD_TITLE) || strcmp(info.version, BUILD_VERSION)) {
        Notify(TEX_ICON_SYSTEM, "Andere Spielversion: %s %s", info.titleid, info.version);
        return;
    }
    uint64_t base = info.base_address;
    if (!rd(base + RVA_GOBJECTS, &g_objs, sizeof(g_objs)) ||
        !rd(base + RVA_GNAMES, &g_names, sizeof(g_names)) ||
        g_objs.num < 1000 || g_objs.num > 2000000 || g_names.num < 1000) {
        Notify(TEX_ICON_SYSTEM, "Objektliste nicht lesbar");
        return;
    }
    FILE *f = fopen("/data/rl_aim_dump2.txt", "w");
    if (!f) { Notify(TEX_ICON_SYSTEM, "Datei nicht schreibbar"); return; }
    Notify(TEX_ICON_SYSTEM, "Sammle Daten, bitte warten (kann dauern)");
    fprintf(f, "base=%llx objects=%d names=%d\n", (unsigned long long)base,
            g_objs.num, g_names.num);

    int props = 0, live = 0;
    int per_class[16] = {0};
    for (int i = 0; i < g_objs.num; i++) {
        uint64_t obj, cls, outer;
        char cname[64], oname[64], name[96];
        if (!rd(g_objs.data + i * 8ULL, &obj, 8) || !obj) continue;
        if (!rd(obj + UOBJ_CLASS, &cls, 8) || !name_of(cls, cname, sizeof(cname))) continue;
        if (!rd(obj + UOBJ_OUTER, &outer, 8)) continue;
        if (!name_of(obj, name, sizeof(name))) continue;

        size_t len = strlen(cname);
        if (len >= 8 && strcmp(cname + len - 8, "Property") == 0) {
            if (name_of(outer, oname, sizeof(oname)) && listed(oname, OWNERS)) {
                fprintf(f, "P %s.%s %s @%llx\n", oname, name, cname,
                        (unsigned long long)obj);
                dump_bytes(f, obj, 0x100);
                props++;
            }
        } else if ((strcmp(cname, "Class") == 0 || strcmp(cname, "ScriptStruct") == 0) &&
                   listed(name, OWNERS)) {
            fprintf(f, "S %s %s @%llx\n", name, cname, (unsigned long long)obj);
            dump_bytes(f, obj, 0x100);
        } else if (strncmp(name, "Default__", 9) != 0) {
            int k = 0;
            while (LIVE[k] && strcmp(cname, LIVE[k])) k++;
            int game = strncmp(cname, "GameEvent_", 10) == 0;
            if (game) k = 15;
            if (game || (k < 15 && LIVE[k])) {
                if (per_class[k] >= 4) continue;
                per_class[k]++;
                fprintf(f, "L %s %s @%llx index=%d\n", cname, name,
                        (unsigned long long)obj, i);
                dump_bytes(f, obj, 0x900);
                live++;
            }
        }
    }
    fprintf(f, "done props=%d live=%d\n", props, live);
    fclose(f);
    Notify(TEX_ICON_SYSTEM, "Fertig: Werte %d, Spielobjekte %d\n/data/rl_aim_dump2.txt",
           props, live);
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

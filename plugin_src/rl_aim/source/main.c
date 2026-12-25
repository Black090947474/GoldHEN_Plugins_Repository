// rl_aim - Rocket League (PS4) OFFLINE bot, GoldHEN plugin
// Touchpad = bot on/off. Runs only when the game reports standalone (offline).
// Build status: offsets taken from a live dump, bot never tested in-game.
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <orbis/_types/pad.h>
#include "plugin_common.h"
#include "Common.h"
#include <Patcher.h>

attr_public const char *g_pluginName = "rl_aim";
attr_public const char *g_pluginDesc = "Rocket League offline bot";
attr_public const char *g_pluginAuth = "prism";
attr_public u32 g_pluginVersion = 0x00000200;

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

// ---------- game constants (assumptions, standard arena / default rules) ----------
#define GRAV      650.0f
#define BALL_R    93.0f
#define SIDE_X    4096.0f
#define GOAL_Y    5120.0f     // team 0 defends -Y
#define GOAL_W    890.0f
#define GOAL_H    640.0f

#define BTN_L2     0x0100
#define BTN_R2     0x0200
#define BTN_CIRCLE 0x2000   // boost (default bindings assumed)
#define BTN_CROSS  0x4000   // jump
#define BTN_SQUARE 0x8000   // powerslide / air roll
#define BTN_TOUCH  0x100000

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
typedef struct {
    V3 pos, vel;
    float pitch, yaw, roll, boost;
    uint32_t flags;
    int team;
} Car;
typedef struct {
    Car me, opp[8];
    int nopp;
    V3 ball, bvel;
} State;

#define UU (6.2831853f / 65536.0f)

static int read_car(uint64_t c, Car *out) {
    int32_t r[3];
    if (!rd(c + ACT_LOCATION, &out->pos, 12) || !rd(c + ACT_VELOCITY, &out->vel, 12) ||
        !rd(c + ACT_ROTATION, r, 12) || !rd(c + CAR_FLAGS, &out->flags, 4))
        return 0;
    out->pitch = (int16_t)r[0] * UU;
    out->yaw   = (int16_t)r[1] * UU;
    out->roll  = (int16_t)r[2] * UU;
    uint64_t bc = ptr(c + CAR_BOOSTCOMP);
    out->boost = 0;
    if (bc) rd(bc + BOOST_AMOUNT, &out->boost, 4);
    uint64_t pri = ptr(c + CAR_PRI);
    uint64_t team = pri ? ptr(pri + PRI_TEAM) : 0;
    int32_t t = -1;
    if (team) rd(team + TEAM_INDEX, &t, 4);
    out->team = t;
    return 1;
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
    if (!ball || !rd(ball + ACT_LOCATION, &s->ball, 12) ||
        !rd(ball + ACT_VELOCITY, &s->bvel, 12)) return 0;
    if (!read_car(me, &s->me) || s->me.team < 0 || s->me.team > 1) return 0;

    s->nopp = 0;
    if (rd(ge + GE_CARS, &cars, sizeof(cars)) && cars.num > 0 && cars.num <= 16) {
        for (int i = 0; i < cars.num && s->nopp < 8; i++) {
            uint64_t c = ptr(cars.data + i * 8ULL);
            if (!c || c == me) continue;
            if (read_car(c, &s->opp[s->nopp]) && s->opp[s->nopp].team != s->me.team)
                s->nopp++;
        }
    }
    return 1;
}

// ---------- math / prediction ----------
static float clampf(float v, float lo, float hi) { return fmaxf(lo, fminf(hi, v)); }
static float wrap(float a) { return atan2f(sinf(a), cosf(a)); }
static float dist2d(V3 a, V3 b) { return hypotf(a.x - b.x, a.y - b.y); }
static uint8_t axis(float v) { return (uint8_t)(128.0f + clampf(v, -1, 1) * 127.0f); }

static void step_ball(V3 *p, V3 *v, float dt) {
    v->z -= GRAV * dt;
    p->x += v->x * dt; p->y += v->y * dt; p->z += v->z * dt;
    if (p->z < BALL_R && v->z < 0) { p->z = BALL_R; v->z *= -0.6f; v->x *= 0.98f; v->y *= 0.98f; }
    if (fabsf(p->x) > SIDE_X - BALL_R && p->x * v->x > 0) v->x *= -0.6f;
    if (fabsf(p->y) > GOAL_Y - BALL_R && p->y * v->y > 0 &&
        (fabsf(p->x) > GOAL_W || p->z > GOAL_H)) v->y *= -0.6f;
}

// first moment the car can plausibly meet the ball
static float intercept(const State *s, V3 *out) {
    V3 p = s->ball, v = s->bvel;
    float speed = hypotf(s->me.vel.x, s->me.vel.y);
    float avg = clampf(speed + 400.0f + 700.0f * s->me.boost, 1000.0f, 2200.0f);
    float maxz = s->me.boost > 0.35f ? 1500.0f : 280.0f;
    float t = 0;
    for (; t < 4.0f; t += 1.0f / 30.0f) {
        if (p.z <= maxz && dist2d(p, s->me.pos) - 130.0f <= avg * t) break;
        step_ball(&p, &v, 1.0f / 30.0f);
    }
    *out = p;
    return t;
}

// ---------- mechanic macros (timings are guesses) ----------
typedef struct { uint16_t ms; uint32_t btn; uint8_t lx, ly; } Step;
typedef struct { const Step *steps; int count; } Macro;
#define MACRO(a) { a, (int)(sizeof(a) / sizeof(a[0])) }

static const Step S_FRONT[] = {{80, BTN_CROSS, 128, 128}, {50, 0, 128, 0},
    {80, BTN_CROSS, 128, 0}, {650, 0, 128, 128}};
static const Step S_HALF[] = {{80, BTN_CROSS, 128, 255}, {60, 0, 128, 255},
    {90, BTN_CROSS, 128, 255}, {250, BTN_CIRCLE, 128, 0}, {350, BTN_SQUARE, 255, 0},
    {200, 0, 128, 128}};
static const Step S_MUSTY[] = {{120, BTN_CROSS, 128, 128}, {260, 0, 128, 0},
    {50, 0, 128, 128}, {100, BTN_CROSS, 128, 255}, {500, 0, 128, 128}};
static const Macro M_FRONT = MACRO(S_FRONT), M_HALF = MACRO(S_HALF), M_MUSTY = MACRO(S_MUSTY);

static const Macro *g_macro = 0;
static uint64_t g_macro_start = 0, g_air_start = 0;

static void start_macro(const Macro *m) {
    if (!g_macro) { g_macro = m; g_macro_start = sceKernelGetProcessTime(); }
}
static int run_macro(OrbisPadData *d) {
    if (!g_macro) return 0;
    uint64_t ms = (sceKernelGetProcessTime() - g_macro_start) / 1000, end = 0;
    for (int i = 0; i < g_macro->count; i++) {
        const Step *st = &g_macro->steps[i];
        end += st->ms;
        if (ms < end) {
            d->buttons |= st->btn | BTN_R2;
            d->analogButtons.r2 = 255;
            d->leftStick.x = st->lx;
            d->leftStick.y = st->ly;
            return 1;
        }
    }
    g_macro = 0;
    return 0;
}

// ---------- car axes (UE3 rotator convention) ----------
static void car_axes(const Car *c, V3 *f, V3 *r, V3 *u) {
    float cp = cosf(c->pitch), sp = sinf(c->pitch), cy = cosf(c->yaw), sy = sinf(c->yaw),
          cr = cosf(c->roll), sr = sinf(c->roll);
    *f = (V3){cp * cy, cp * sy, sp};
    *r = (V3){sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
    *u = (V3){-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
}
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float dist3(V3 a, V3 b) { return hypotf(dist2d(a, b), a.z - b.z); }
// steering angle toward target in the car's own plane (works on floor and walls)
static float local_angle(const Car *c, V3 tgt) {
    V3 f, r, u, w = {tgt.x - c->pos.x, tgt.y - c->pos.y, tgt.z - c->pos.z};
    car_axes(c, &f, &r, &u);
    return atan2f(dot(w, r), dot(w, f));
}

// ---------- air control ----------
static void air_control(OrbisPadData *d, const Car *c, V3 target, float t) {
    static float le = 0, lf = 0, re = 0, rf = 0;
    static uint64_t lt = 0;
    V3 f, r, u;
    car_axes(c, &f, &r, &u);
    t = clampf(t, 0.25f, 3.0f);
    // acceleration needed to be at target after t seconds
    V3 a = {2 * (target.x - c->pos.x - c->vel.x * t) / (t * t),
            2 * (target.y - c->pos.y - c->vel.y * t) / (t * t),
            2 * (target.z - c->pos.z - c->vel.z * t) / (t * t) + GRAV};
    float ep = atan2f(dot(a, u), dot(a, f));
    float ey = atan2f(dot(a, r), dot(a, f));
    uint64_t now = sceKernelGetProcessTime();
    float dt = (now - lt) / 1e6f;
    if (dt > 0.008f) {
        if (dt < 0.1f) { re = wrap(ep - le) / dt; rf = wrap(ey - lf) / dt; }
        else re = rf = 0;
        le = ep; lf = ey; lt = now;
    }
    d->leftStick.y = axis(ep * 2.5f + re * 0.35f);   // stick down = nose up
    d->leftStick.x = axis(ey * 2.0f + rf * 0.30f);
    if (fabsf(ep) < 0.5f && fabsf(ey) < 0.5f && hypotf(hypotf(a.x, a.y), a.z) > 350.0f)
        d->buttons |= BTN_CIRCLE;
}

static void recover(OrbisPadData *d, const Car *c) {
    float vyaw = hypotf(c->vel.x, c->vel.y) > 200 ? atan2f(c->vel.y, c->vel.x) : c->yaw;
    d->leftStick.y = axis(-c->pitch * 2.0f);
    if (fabsf(c->roll) > 0.35f) {
        d->buttons |= BTN_SQUARE;
        d->leftStick.x = axis(-c->roll * 1.5f);
    } else d->leftStick.x = axis(wrap(vyaw - c->yaw) * 1.5f);
    if (c->pos.z < 70.0f && c->vel.z < 0 && fabsf(c->roll) < 0.35f) {
        d->buttons |= BTN_SQUARE;                   // land in a powerslide
        d->leftStick.x = 128;
    }
}

// ---------- wavedash: ground and wall (thresholds need tuning) ----------
static uint64_t g_dash_start = 0;
static int g_dash_wall = 0;   // 0 = floor, else roll direction toward the wall
static V3 g_dash_aim;
static uint64_t g_dash_end = 0;

static float wall_gap(V3 p) { return fminf(SIDE_X - fabsf(p.x), GOAL_Y - fabsf(p.y)); }

static int run_dash(OrbisPadData *d, const Car *c) {
    static uint64_t dodge_at = 0;
    if (!g_dash_start) { dodge_at = 0; return 0; }
    uint64_t now = sceKernelGetProcessTime(), ms = (now - g_dash_start) / 1000;
    d->analogButtons.r2 = 255; d->buttons |= BTN_R2;

    if (dodge_at) {                                 // hold the dodge briefly
        if ((now - dodge_at) < 80000) { d->buttons |= BTN_CROSS; d->leftStick.y = 0; }
        else if ((now - dodge_at) > 350000) { g_dash_start = 0; dodge_at = 0; g_dash_end = now; }
        return 1;
    }
    if (ms < 50) { d->buttons |= BTN_CROSS; return 1; }

    int touch;
    if (!g_dash_wall) {
        d->leftStick.y = axis((0.28f - c->pitch) * 2.0f);       // hold nose slightly up
        d->leftStick.x = axis(wrap(atan2f(g_dash_aim.y - c->pos.y, g_dash_aim.x - c->pos.x)
                                   - c->yaw) * 1.2f);
        touch = ms > 250 && c->vel.z < 0 && c->pos.z < 48.0f;
    } else {
        if (ms < 220) { d->buttons |= BTN_SQUARE; d->leftStick.x = axis((float)g_dash_wall); }
        d->leftStick.y = 180;
        touch = ms > 230 && wall_gap(c->pos) < 55.0f;
    }
    if (touch && ms < 1100) dodge_at = now;
    else if (ms >= 1100) { g_dash_start = 0; g_dash_end = now; }
    return 1;
}

static void start_dash(int wall, V3 aim) {
    uint64_t now = sceKernelGetProcessTime();
    if (!g_dash_start && !g_macro && now - g_dash_end > 250000) {
        g_dash_start = now; g_dash_wall = wall; g_dash_aim = aim;
    }
}

// ---------- flip toward a direction (angle relative to the nose) ----------
static uint64_t g_flip_start = 0;
static float g_flip_ang = 0;
static void start_flip(float ang) {
    if (!g_flip_start && !g_macro && !g_dash_start) {
        g_flip_start = sceKernelGetProcessTime(); g_flip_ang = ang;
    }
}
static int run_flip(OrbisPadData *d) {
    if (!g_flip_start) return 0;
    uint64_t ms = (sceKernelGetProcessTime() - g_flip_start) / 1000;
    d->analogButtons.r2 = 255; d->buttons |= BTN_R2;
    if (ms < 60) d->buttons |= BTN_CROSS;
    else if (ms < 100) { }
    else if (ms < 180) {
        d->buttons |= BTN_CROSS;
        d->leftStick.x = axis(sinf(g_flip_ang));
        d->leftStick.y = axis(-cosf(g_flip_ang));
    } else if (ms > 800) { g_flip_start = 0; return 0; }
    return 1;
}

// ---------- driving ----------
static float steer_to(const Car *c, V3 tgt) {
    static float last_yaw = 0, rate = 0;
    static uint64_t last = 0;
    uint64_t now = sceKernelGetProcessTime();
    float dt = (now - last) / 1e6f;
    if (dt > 0.008f) {
        rate = dt < 0.1f ? wrap(c->yaw - last_yaw) / dt : 0;
        last_yaw = c->yaw; last = now;
    }
    float err = wrap(atan2f(tgt.y - c->pos.y, tgt.x - c->pos.x) - c->yaw);
    return clampf(err * 3.0f - rate * 0.25f, -1, 1);    // damped, less wobble
}

// throttle / brake / boost so the car has `want` speed
static void set_speed(OrbisPadData *d, const Car *c, float want, float err) {
    float fwd = c->vel.x * cosf(c->yaw) + c->vel.y * sinf(c->yaw);
    d->analogButtons.r2 = 0; d->buttons &= ~(BTN_R2 | BTN_L2 | BTN_CIRCLE);
    d->analogButtons.l2 = 0;
    if (fwd > want + 250.0f) { d->analogButtons.l2 = 255; d->buttons |= BTN_L2; return; }
    if (fwd > want + 40.0f) return;                     // coast
    d->analogButtons.r2 = 255; d->buttons |= BTN_R2;
    if (want > 1400.0f && fwd < want - 100.0f && fwd < 2200.0f &&
        c->boost > 0.02f && fabsf(err) < 0.3f)
        d->buttons |= BTN_CIRCLE;
}

// ---------- shooting geometry ----------
static V3 pick_goal_point(const State *s, V3 ball, float dir) {
    float near_x = 0, best = 1e9f;
    for (int i = 0; i < s->nopp; i++) {             // opponent closest to their goal
        float gd = fabsf(dir * GOAL_Y - s->opp[i].pos.y);
        if (gd < best) { best = gd; near_x = s->opp[i].pos.x; }
    }
    V3 g = {near_x > 0 ? -450.0f : 450.0f, dir * (GOAL_Y + 100.0f), 0};
    if (fabsf(ball.y - dir * GOAL_Y) < 1500.0f) g.x = 0;   // tight angle: middle
    return g;
}

// does the ball fly into our own goal soon?
static int threat(const State *s, float dir, V3 *where, float *when) {
    V3 p = s->ball, v = s->bvel;
    for (float t = 0; t < 3.0f; t += 1.0f / 30.0f) {
        step_ball(&p, &v, 1.0f / 30.0f);
        if (p.y * -dir > GOAL_Y - 150.0f && fabsf(p.x) < GOAL_W && p.z < GOAL_H) {
            *where = p; *when = t; return 1;
        }
    }
    return 0;
}

// nearest big boost pad (standard arena positions)
static V3 big_pad(V3 me, float dir) {
    static const float P[6][2] = {{-3584, 0}, {3584, 0}, {-3072, -4096},
                                  {3072, -4096}, {-3072, 4096}, {3072, 4096}};
    V3 best = {0, 0, 0};
    float bd = 1e9f;
    for (int i = 0; i < 6; i++) {
        if (P[i][1] * dir > 1000.0f) continue;       // don't run upfield for boost
        float d = hypotf(P[i][0] - me.x, P[i][1] - me.y);
        if (d < bd) { bd = d; best.x = P[i][0]; best.y = P[i][1]; }
    }
    return best;
}

// ---------- flight log (saved when the bot is switched off) ----------
typedef struct { float t; int mode; V3 me, vel; float yaw, pitch, roll, boost;
                 unsigned flags; V3 ball, bvel; } LogRow;
#define LOG_N 4000
static LogRow g_log[LOG_N];
static unsigned g_logn = 0;
static int g_mode = 0;   // 1 kickoff 2 save 3 clear 4 attack 5 boost 6 rotate 7 wall 8 air 9 carry

static void log_row(const State *s) {
    static uint64_t last = 0;
    uint64_t now = sceKernelGetProcessTime();
    if (now - last < 100000) return;            // 10 per second
    last = now;
    LogRow *r = &g_log[g_logn++ % LOG_N];
    *r = (LogRow){now / 1e6f, g_mode, s->me.pos, s->me.vel, s->me.yaw, s->me.pitch,
                  s->me.roll, s->me.boost, s->me.flags, s->ball, s->bvel};
}
static void log_save(void) {
    if (!g_logn) return;
    FILE *f = fopen("/data/rl_aim_log.csv", "w");
    if (!f) return;
    fprintf(f, "t,mode,x,y,z,vx,vy,vz,yaw,pitch,roll,boost,flags,bx,by,bz,bvx,bvy,bvz\n");
    for (unsigned i = g_logn > LOG_N ? g_logn - LOG_N : 0; i < g_logn; i++) {
        const LogRow *r = &g_log[i % LOG_N];
        fprintf(f, "%.2f,%d,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.2f,%.2f,%.2f,%.2f,%u,"
                   "%.0f,%.0f,%.0f,%.0f,%.0f,%.0f\n", r->t, r->mode, r->me.x, r->me.y,
                r->me.z, r->vel.x, r->vel.y, r->vel.z, r->yaw, r->pitch, r->roll, r->boost,
                r->flags, r->ball.x, r->ball.y, r->ball.z, r->bvel.x, r->bvel.y, r->bvel.z);
    }
    fclose(f);
}

static int g_air_wall = 0;

// ---------- small boost pads (RLBot wiki, standard maps) ----------
static const short PADS[28][2] = {
    {0,-4240},{-1792,-4184},{1792,-4184},{-940,-3308},{940,-3308},{0,-2816},
    {-3584,-2484},{3584,-2484},{-1788,-2300},{1788,-2300},{-2048,-1036},{0,-1024},
    {2048,-1036},{-1024,0},{1024,0},{-2048,1036},{0,1024},{2048,1036},{-1788,2300},
    {1788,2300},{-3584,2484},{3584,2484},{0,2816},{-940,3310},{940,3308},
    {-1792,4184},{1792,4184},{0,4240}};

// bend the path over a small pad that lies almost on the way
static V3 via_pad(const Car *c, V3 tgt) {
    float total = dist2d(c->pos, tgt), best = 250.0f;
    V3 out = tgt;
    if (c->boost > 0.7f || total < 1200.0f) return tgt;
    for (int i = 0; i < 28; i++) {
        V3 q = {PADS[i][0], PADS[i][1], 0};
        float a = dist2d(c->pos, q), b = dist2d(q, tgt), extra = a + b - total;
        float ang = fabsf(wrap(atan2f(q.y - c->pos.y, q.x - c->pos.x) - c->yaw));
        if (a > 250.0f && a < total - 300.0f && ang < 0.5f && extra < best) {
            best = extra; out = q;
        }
    }
    return out;
}

// ---------- the bot ----------
static void bot(OrbisPadData *d, const State *s) {
    const Car *me = &s->me;
    uint64_t now = sceKernelGetProcessTime();
    int ground = (me->flags & 0x10) != 0;
    float dir = me->team == 0 ? 1.0f : -1.0f;       // direction of the enemy goal

    d->buttons &= ~(BTN_CROSS | BTN_CIRCLE | BTN_SQUARE | BTN_L2 | BTN_R2);
    d->leftStick.x = d->leftStick.y = 128;
    d->rightStick.x = d->rightStick.y = 128;
    d->analogButtons.l2 = d->analogButtons.r2 = 0;
    if (run_macro(d)) return;
    if (run_flip(d)) return;
    if (run_dash(d, me)) return;

    V3 hit;
    float t = intercept(s, &hit);
    float opp_d = 1e9f;
    for (int i = 0; i < s->nopp; i++) opp_d = fminf(opp_d, dist2d(s->opp[i].pos, s->ball));
    float my_d = dist2d(me->pos, s->ball);
    float speed = hypotf(me->vel.x, me->vel.y);
    float height = s->ball.z - me->pos.z;

    V3 f, r, u;
    car_axes(me, &f, &r, &u);

    if (g_air_start) {                              // aerial / air dribble
        uint64_t ms = (now - g_air_start) / 1000;
        g_mode = 8;
        float fly = clampf(dist3(me->pos, s->ball) / 1100.0f, 0.2f, 1.6f);
        V3 p = s->ball, v = s->bvel;
        for (float k = 0; k < fly; k += 1.0f / 30.0f) step_ball(&p, &v, 1.0f / 30.0f);
        V3 goal = pick_goal_point(s, p, dir), tgt = p;
        float gx = goal.x - p.x, gy = goal.y - p.y, gl = hypotf(gx, gy) + 1;
        float back = p.y * dir > GOAL_Y - 1500.0f ? 40.0f : 85.0f;   // push harder near goal
        tgt.x -= gx / gl * back; tgt.y -= gy / gl * back; tgt.z -= 55.0f;
        d->analogButtons.r2 = 255; d->buttons |= BTN_R2;
        if (g_air_wall) {                           // leave the wall, then fly
            if (ms < 150) d->buttons |= BTN_CROSS;
            else air_control(d, me, tgt, fly);
        } else if (ms < 200) { d->buttons |= BTN_CROSS | BTN_CIRCLE; d->leftStick.y = 255; }
        else if (ms < 240) d->buttons |= BTN_CIRCLE;
        else if (ms < 300) d->buttons |= BTN_CROSS | BTN_CIRCLE;
        else air_control(d, me, tgt, fly);
        if (ms > 500 && (ground || me->boost < 0.02f || ms > 6000 ||
                         dist3(me->pos, s->ball) > 1600.0f)) g_air_start = 0;
        return;
    }
    if (!ground) { recover(d, me); d->analogButtons.r2 = 255; d->buttons |= BTN_R2; return; }

    if (u.z < 0.5f && me->pos.z > 100.0f) {         // driving on a wall
        float side = me->pos.x > 0 ? 1.0f : -1.0f;
        int ball_up = fabsf(s->ball.x) > SIDE_X - 900.0f && s->ball.z > 200.0f &&
                      s->ball.x * side > 0 && dist3(s->ball, me->pos) < 2200.0f;
        d->analogButtons.r2 = 255; d->buttons |= BTN_R2;
        if (ball_up) {                              // climb to the ball, then air dribble
            g_mode = 7;
            V3 aim = s->ball;
            aim.z -= 100.0f; aim.y -= dir * 150.0f;
            float a = local_angle(me, aim);
            d->leftStick.x = axis(a * 2.5f);
            if (fabsf(a) < 0.35f && me->boost > 0.02f && speed < 1800.0f) d->buttons |= BTN_CIRCLE;
            if (dist3(me->pos, s->ball) < 520.0f && me->pos.z > 250.0f) {
                if (me->boost > 0.25f) { g_air_start = now; g_air_wall = 1; }
                else d->buttons |= BTN_CROSS;
            }
        } else {                                    // get back down, wall dash on the way
            g_mode = 6;
            V3 down = {me->pos.x - side * 500.0f, me->pos.y, 0};
            d->leftStick.x = axis(local_angle(me, down) * 2.0f);
            if (f.z < -0.75f && me->pos.z > 350.0f && speed < 2000.0f)
                start_dash(r.z > 0 ? -1 : 1, down);
        }
        return;
    }

    int kickoff = fabsf(s->ball.x) < 10 && fabsf(s->ball.y) < 10 &&
                  hypotf(s->bvel.x, s->bvel.y) < 10;
    if (kickoff) {
        g_mode = 1;
        float a = local_angle(me, s->ball);
        d->leftStick.x = axis(steer_to(me, s->ball));
        set_speed(d, me, 2300.0f, 0);
        if (my_d < clampf(speed * 0.22f + 90.0f, 300.0f, 560.0f)) start_flip(a);   // flip into ball
        else if (my_d > 2200.0f && speed > 650.0f && speed < 2000.0f && fabsf(a) < 0.12f)
            start_dash(0, s->ball);                 // straight wavedash for speed
        return;
    }

    // ---- choose a tactic ----
    V3 tgt, save_p;
    float want = 2300.0f, save_t = 0;
    int shoot = 0, may_hit = 1, climb = 0;
    V3 goal = pick_goal_point(s, hit, dir);
    int goalside = (hit.y - me->pos.y) * dir > 0;     // ball is ahead of us
    int first = my_d <= opp_d * 1.25f || s->nopp == 0;

    if (ground && me->pos.z < 100.0f && height > 90.0f && height < 220.0f && my_d < 190.0f &&
        fabsf(s->ball.z - me->pos.z) < 220.0f) {      // 0. ball on the roof: carry, then flick
        g_mode = 9;
        V3 g = pick_goal_point(s, s->ball, dir);
        d->leftStick.x = axis(steer_to(me, s->ball) * 0.7f + local_angle(me, g) * 0.4f);
        set_speed(d, me, hypotf(s->bvel.x, s->bvel.y) + (my_d > 60.0f ? 120.0f : 0), 1.0f);
        if (opp_d < 900.0f || s->ball.y * dir > GOAL_Y - 2000.0f) start_macro(&M_MUSTY);
        return;
    }

    if (threat(s, dir, &save_p, &save_t)) {           // 1. save
        g_mode = 2;
        tgt = goalside ? save_p : hit;
        if (!goalside) { tgt.x = clampf(save_p.x, -700, 700); tgt.y = -dir * (GOAL_Y - 150.0f); }
    } else if (hit.y * dir < -2500.0f && goalside) {  // 2. clear sideways and away
        g_mode = 3;
        goal.x = hit.x > 0 ? SIDE_X : -SIDE_X;
        goal.y = hit.y + dir * 2000.0f;
        shoot = 1;
    } else if (first && fabsf(s->ball.x) > SIDE_X - 700.0f && s->ball.z > 250.0f &&
               me->boost > 0.3f && goalside) {       // 3a. ball on the side wall: go up
        g_mode = 7;
        climb = 1;
        tgt.x = (s->ball.x > 0 ? 1.0f : -1.0f) * (SIDE_X + 350.0f);
        tgt.y = s->ball.y + s->bvel.y * 0.5f - dir * 350.0f;
        tgt.z = 0;
        may_hit = 0;
    } else if (goalside && first) {                   // 3. attack
        g_mode = 4;
        shoot = 1;
        if (fabsf(s->ball.x) > 2200.0f && me->boost > 0.45f && opp_d > 1500.0f &&
            s->ball.z < 200.0f && s->ball.y * dir < GOAL_Y - 2500.0f) {
            goal.x = s->ball.x > 0 ? SIDE_X : -SIDE_X;   // roll it up the wall
            goal.y = s->ball.y + dir * 1400.0f;
        }
    } else if (me->boost < 0.2f && opp_d > 1500.0f && my_d > 2500.0f) {  // 4. refill
        g_mode = 5;
        tgt = big_pad(me->pos, dir);
        may_hit = 0;
    } else {                                          // 5. shadow / far post
        g_mode = 6;
        float own_y = -dir * GOAL_Y;
        int between = (s->ball.y - me->pos.y) * dir > 0;   // we are on our side of the ball
        if (!between) {                                    // rotate out to the far post
            tgt.x = s->ball.x > 0 ? -800.0f : 800.0f;
            tgt.y = own_y + dir * 350.0f;
            want = 2300.0f;
        } else {                                           // shadow: stay ball-to-goal
            float gx = -s->ball.x, gy = own_y - s->ball.y, gl = hypotf(gx, gy) + 1;
            float gap = clampf(gl * 0.45f, 500.0f, 1600.0f);
            tgt.x = s->ball.x + gx / gl * gap;
            tgt.y = s->ball.y + gy / gl * gap;
            float d_t = dist2d(me->pos, tgt);
            want = clampf(hypotf(s->bvel.x, s->bvel.y) + (d_t - 200.0f) * 1.5f, 300.0f, 2300.0f);
        }
        tgt.z = 0;
        may_hit = between;
        if (between && my_d < 900.0f && s->ball.z < 250.0f) {   // close enough: challenge
            tgt = hit; tgt.z = 0; want = 2300.0f;
        }
    }

    if (shoot) {
        float gx = goal.x - hit.x, gy = goal.y - hit.y, gl = hypotf(gx, gy) + 1;
        float ux = gx / gl, uy = gy / gl;
        V3 contact = {hit.x - ux * 140.0f, hit.y - uy * 140.0f, hit.z};
        float cd = dist2d(me->pos, contact);
        float line = fabsf(wrap(atan2f(uy, ux) - atan2f(contact.y - me->pos.y,
                                                       contact.x - me->pos.x)));
        // the worse the angle, the further behind the ball we aim first
        float off = clampf(cd * 0.55f * fminf(line, 1.3f), 0, 1300.0f);
        tgt.x = contact.x - ux * off; tgt.y = contact.y - uy * off; tgt.z = 0;
        if (line < 0.25f && cd < 500.0f) { tgt = hit; tgt.x += ux * 60; tgt.y += uy * 60; }
        float path = dist2d(me->pos, tgt) + off;
        want = 2300.0f;
        if (hit.z > 150.0f && t > 0.2f) want = clampf(path / t, 500.0f, 2300.0f);  // arrive on time
        if (line > 1.2f && cd < 700.0f) want = 900.0f;                             // room to turn
    }
    // ball is between us and the target but we are on the wrong side: drive around it
    if (!goalside && my_d < 900.0f && g_mode == 6)
        tgt.x = s->ball.x + (me->pos.x > s->ball.x ? 650.0f : -650.0f);
    if (!climb) tgt.x = clampf(tgt.x, -SIDE_X + 150, SIDE_X - 150);
    tgt.y = clampf(tgt.y, -GOAL_Y + 60, GOAL_Y - 60);

    if (!climb && (g_mode == 6 || (g_mode == 4 && my_d > 2500.0f))) tgt = via_pad(me, tgt);
    float err = wrap(atan2f(tgt.y - me->pos.y, tgt.x - me->pos.x) - me->yaw);
    float to_tgt = dist2d(me->pos, tgt);
    d->leftStick.x = axis(steer_to(me, tgt));
    if (fabsf(err) > 1.3f) want = fminf(want, 1200.0f);
    set_speed(d, me, want, err);

    if (fabsf(err) > 2.5f && to_tgt > 900 && speed < 900) { start_macro(&M_HALF); return; }
    if (fabsf(err) > 1.5f && speed > 500) { d->buttons |= BTN_SQUARE; return; }

    // ---- touches ----
    float ball_a = local_angle(me, s->ball);
    float to_ball = atan2f(s->ball.y - me->pos.y, s->ball.x - me->pos.x);
    float shot_err = fabsf(wrap(atan2f(goal.y - s->ball.y, goal.x - s->ball.x) - to_ball));
    float aim_err = fabsf(wrap(atan2f(goal.y - s->ball.y, goal.x - s->ball.x) - me->yaw));
    int save = g_mode == 2 && goalside;
    if (may_hit) {
        if (me->boost > 0.4f && s->ball.z > 300.0f && fabsf(err) < 0.3f && t < 2.5f &&
            hit.z > 320.0f && goalside && dist2d(me->pos, hit) < 1.6f * speed * t + 500) {
            g_air_start = now; g_air_wall = 0;
        } else if (me->boost > 0.55f && opp_d > 1500.0f && my_d < 550.0f && height > 90 &&
                   height < 420 && s->bvel.z > 200 && aim_err < 0.6f) {
            g_air_start = now; g_air_wall = 0;        // ball popping up: start air dribble
        } else if (my_d < 330 && height > 130 && height < 300 && fabsf(ball_a) < 0.4f &&
                   shot_err < 1.0f) {
            d->buttons |= BTN_CROSS;
        } else if (opp_d < 650.0f && my_d < 380.0f && height < 150 && fabsf(ball_a) < 0.7f &&
                   (s->ball.y - me->pos.y) * dir > 0) {
            start_flip(ball_a);                       // 50/50: go through the ball first
        } else if (my_d < clampf(speed * 0.12f + 180.0f, 220.0f, 390.0f) && height < 140 &&
                   fabsf(ball_a) < 1.3f && (shot_err < 0.55f || (save && shot_err < 1.5f))) {
            start_flip(ball_a);                       // power shot / side flip into the ball
        }
    }
    // wavedash whenever there is a straight piece of road
    if (!g_flip_start && !g_air_start && fabsf(err) < 0.12f && to_tgt > 1300.0f &&
        my_d > 900.0f && speed > 700.0f && speed < 2000.0f && want > 1800.0f &&
        me->pos.z < 30.0f && fabsf(me->pos.x) < SIDE_X - 500.0f &&
        fabsf(me->pos.y) < GOAL_Y - 700.0f)
        start_dash(0, tgt);
}

static void on_pad(OrbisPadData *d) {
    static uint32_t prev = 0;
    static int on = 0;
    uint32_t now = d->buttons, pressed = now & ~prev;
    prev = now;

    if (pressed & BTN_TOUCH) {
        on = !on;
        g_macro = 0;
        g_air_start = 0;
        g_dash_start = 0;
        g_flip_start = 0;
        if (!on) log_save();
        if (on && !g_base) Notify(TEX_ICON_SYSTEM, "Falsche Spielversion - Bot gesperrt");
        else Notify(TEX_ICON_SYSTEM, on ? "Bot AN" : "Bot AUS");
    }
    if (!on || !g_base) return;

    static State s;
    if (read_state(&s)) { bot(d, &s); log_row(&s); }
    else { g_macro = 0; g_air_start = 0; g_dash_start = 0; g_flip_start = 0; }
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

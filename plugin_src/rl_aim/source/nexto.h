// Nexto policy in plain C. Adapted from Nexto (Rolv-Arild/Necto), CC BY-NC-SA 4.0.
// Input order and scaling follow nexto_obs.py; weights are nexto.bin in data.pkl order.
#include <math.h>
#include <string.h>

#define NX_D 128
#define NX_MAXP 8
#define NX_PADS 34
#define NX_MAXE (NX_MAXP + 1 + NX_PADS)
#define NX_ACT 90

extern const unsigned char nx_blob[];
__asm__(".section .rodata\n.balign 16\n.global nx_blob\nnx_blob:\n.incbin \"" NX_BLOB "\"\n.text\n");

typedef struct {
    float pos[3], vel[3], fw[3], up[3], ang[3], boost;
    int team, on_ground, has_flip;
} NxCar;

typedef struct {
    const float *w[44], *actions;
    float emb[NX_ACT][32];
} NxNet;
static NxNet nx;

static const float NX_PAD[NX_PADS][3] = {
    {0,-4240,70},{-1792,-4184,70},{1792,-4184,70},{-3072,-4096,73},{3072,-4096,73},
    {-940,-3308,70},{940,-3308,70},{0,-2816,70},{-3584,-2484,70},{3584,-2484,70},
    {-1788,-2300,70},{1788,-2300,70},{-2048,-1036,70},{0,-1024,70},{2048,-1036,70},
    {-3584,0,73},{-1024,0,70},{1024,0,70},{3584,0,73},{-2048,1036,70},{0,1024,70},
    {2048,1036,70},{-1788,2300,70},{1788,2300,70},{-3584,2484,70},{3584,2484,70},
    {0,2816,70},{-940,3310,70},{940,3308,70},{-3072,4096,73},{3072,4096,73},
    {-1792,4184,70},{1792,4184,70},{0,4240,70}};

// y = W x + b, W is [out][in]
static void nx_linear(const float *W, const float *b, const float *x, float *y, int in, int out) {
    for (int o = 0; o < out; o++) {
        const float *row = W + (size_t)o * in;
        float s = b[o];
        for (int i = 0; i < in; i++) s += row[i] * x[i];
        y[o] = s;
    }
}
static void nx_relu(float *x, int n) { for (int i = 0; i < n; i++) if (x[i] < 0) x[i] = 0; }
static void nx_norm(const float *g, const float *b, const float *x, float *y) {
    float m = 0, v = 0;
    for (int i = 0; i < NX_D; i++) m += x[i];
    m /= NX_D;
    for (int i = 0; i < NX_D; i++) v += (x[i] - m) * (x[i] - m);
    float inv = 1.0f / sqrtf(v / NX_D + 1e-5f);
    for (int i = 0; i < NX_D; i++) y[i] = (x[i] - m) * inv * g[i] + b[i];
}

static void nx_init(void) {
    static const int sz[44] = {
        4096,128,16384,128, 3072,128,16384,128,
        49152,384,16384,128,65536,512,65536,128,128,128,128,128,128,128,
        49152,384,16384,128,65536,512,65536,128,128,128,128,128,128,128,
        256,32,1024,32,1024,32,4096,32};
    const float *p = (const float *)nx_blob;
    for (int i = 0; i < 44; i++) { nx.w[i] = p; p += sz[i]; }
    nx.actions = p;                                 // 90 x 8
    for (int a = 0; a < NX_ACT; a++) {
        float h1[32], h2[32];
        nx_linear(nx.w[36], nx.w[37], nx.actions + a * 8, h1, 8, 32); nx_relu(h1, 32);
        nx_linear(nx.w[38], nx.w[39], h1, h2, 32, 32); nx_relu(h2, 32);
        nx_linear(nx.w[40], nx.w[41], h2, nx.emb[a], 32, 32); nx_relu(nx.emb[a], 32);
    }
}

// q: 32 values, kv: n entities x 24. Returns the best action index.
static int nx_forward(const float *qin, const float *kvin, int n, float *logits) {
    static float kv[NX_MAXE][NX_D], k[NX_MAXE][NX_D], v[NX_MAXE][NX_D];
    float x[NX_D], h[NX_D], tmp[NX_D], score[NX_MAXE];
    static float big[512];

    nx_linear(nx.w[0], nx.w[1], qin, h, 32, NX_D); nx_relu(h, NX_D);
    nx_linear(nx.w[2], nx.w[3], h, x, NX_D, NX_D); nx_relu(x, NX_D);
    for (int e = 0; e < n; e++) {
        nx_linear(nx.w[4], nx.w[5], kvin + e * 24, h, 24, NX_D); nx_relu(h, NX_D);
        nx_linear(nx.w[6], nx.w[7], h, kv[e], NX_D, NX_D); nx_relu(kv[e], NX_D);
    }
    for (int bl = 0; bl < 2; bl++) {
        const float **w = nx.w + 8 + bl * 14;
        // 0 in_w 1 in_b 2 out_w 3 out_b 4 l1_w 5 l1_b 6 l2_w 7 l2_b 8.. norm1,2,3
        float q[NX_D], att[NX_D];
        nx_norm(w[8], w[9], x, tmp);
        nx_linear(w[0], w[1], tmp, q, NX_D, NX_D);
        for (int e = 0; e < n; e++) {
            nx_norm(w[10], w[11], kv[e], tmp);
            nx_linear(w[0] + NX_D * NX_D, w[1] + NX_D, tmp, k[e], NX_D, NX_D);
            nx_linear(w[0] + 2 * NX_D * NX_D, w[1] + 2 * NX_D, tmp, v[e], NX_D, NX_D);
        }
        for (int hd = 0; hd < 4; hd++) {
            int o = hd * 32;
            float mx = -1e30f, sum = 0;
            for (int e = 0; e < n; e++) {
                float s = 0;
                for (int i = 0; i < 32; i++) s += q[o + i] * k[e][o + i];
                score[e] = s / sqrtf(32.0f);
                if (score[e] > mx) mx = score[e];
            }
            for (int e = 0; e < n; e++) { score[e] = expf(score[e] - mx); sum += score[e]; }
            for (int i = 0; i < 32; i++) {
                float s = 0;
                for (int e = 0; e < n; e++) s += score[e] * v[e][o + i];
                att[o + i] = s / sum;
            }
        }
        nx_linear(w[2], w[3], att, h, NX_D, NX_D);
        for (int i = 0; i < NX_D; i++) x[i] += h[i];
        nx_norm(w[12], w[13], x, tmp);
        nx_linear(w[4], w[5], tmp, big, NX_D, 512); nx_relu(big, 512);
        nx_linear(w[6], w[7], big, h, 512, NX_D);
        for (int i = 0; i < NX_D; i++) x[i] += h[i];
    }
    float e32[32];
    nx_relu(x, NX_D);
    nx_linear(nx.w[42], nx.w[43], x, e32, NX_D, 32);
    int best = 0;
    for (int a = 0; a < NX_ACT; a++) {
        float s = 0;
        for (int i = 0; i < 32; i++) s += nx.emb[a][i] * e32[i];
        logits[a] = s;
        if (s > logits[best]) best = a;
    }
    return best;
}

// cars[0] is the bot itself. Fills q (32) and kv (n x 24), returns n.
static int nx_obs(const NxCar *cars, int nc, const float *bpos, const float *bvel,
                  const float *bang, const float *prev, float *q, float *kv) {
    int n = nc + 1 + NX_PADS, orange = cars[0].team == 1;
    memset(kv, 0, sizeof(float) * 24 * n);
    for (int i = 0; i < nc; i++) {
        float *e = kv + i * 24;
        const NxCar *c = &cars[i];
        e[0] = i == 0;
        e[c->team == cars[0].team ? 1 : 2] = 1;
        for (int j = 0; j < 3; j++) {
            e[5 + j] = c->pos[j]; e[8 + j] = c->vel[j]; e[11 + j] = c->fw[j];
            e[14 + j] = c->up[j]; e[17 + j] = c->ang[j];
        }
        e[20] = c->boost; e[22] = c->on_ground; e[23] = c->has_flip;
    }
    float *b = kv + nc * 24;
    b[3] = 1;
    for (int j = 0; j < 3; j++) { b[5 + j] = bpos[j]; b[8 + j] = bvel[j]; b[17 + j] = bang[j]; }
    for (int p = 0; p < NX_PADS; p++) {
        float *e = kv + (nc + 1 + p) * 24;
        e[4] = 1;
        for (int j = 0; j < 3; j++) e[5 + j] = NX_PAD[p][j];
        e[20] = NX_PAD[p][2] > 72 ? 1.0f : 0.12f;
        e[21] = 1;                                  // pad state unknown: assume active
    }
    for (int i = 0; i < n; i++) {
        float *e = kv + i * 24;
        if (orange) for (int c = 5; c < 20; c += 3) { e[c] = -e[c]; e[c + 1] = -e[c + 1]; }
        for (int j = 5; j < 11; j++) e[j] /= 2300.0f;
        for (int j = 17; j < 20; j++) e[j] /= 5.5f;
    }
    memcpy(q, kv, sizeof(float) * 24);
    memcpy(q + 24, prev, sizeof(float) * 8);
    float th = atan2f(q[11], q[12]), ct = cosf(th), st = sinf(th);
    for (int i = 0; i < n; i++) {
        float *e = kv + i * 24;
        for (int j = 5; j < 8; j++) e[j] -= q[j];
        for (int c = 5; c < 20; c += 3) {
            float x = e[c], y = e[c + 1];
            e[c] = ct * x - st * y;
            e[c + 1] = st * x + ct * y;
        }
    }
    return n;
}

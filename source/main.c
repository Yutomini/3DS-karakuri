// Karakuri Clock for (Old) 3DS  -- libctru / citro2d / ndsp
// SD:/Karakuri/ に OP.wav, 1..6.wav, A1..A6.wav, B1..B6.wav, C1..C6.wav, ED.wav
// (16bit PCM / 44100Hz / stereo) を置いてください。
// 無い場合はタイマーで代替して演出だけ動きます。

#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <malloc.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>

// ---------------------------------------------------------------- settings
#define TZ_OFFSET_SEC   (9 * 3600)       // NTP(UTC) -> 表示時刻(JST)
#define NTP_HOST        "ntp.nict.jp"
#define SLEEP_SEC       15.0
#define SONG_DIR        "sdmc:/Karakuri/"

#define PI_F   3.14159265f
#define D2R    (PI_F / 180.0f)
#define RGBA(r,g,b) C2D_Color32((r),(g),(b),255)

#define C_BG1    RGBA(3,5,16)
#define C_BG2    RGBA(14,22,54)
#define C_GOLD   RGBA(232,190,70)
#define C_GOLD_D RGBA(140,100,28)
#define C_DIAL   RGBA(20,28,64)
#define C_TICK   RGBA(236,236,246)
#define C_WHITE  RGBA(255,255,255)
#define C_RED    RGBA(255,70,70)
#define C_BLACK  RGBA(0,0,0)
#define C_GEAR   RGBA(176,136,52)
#define C_GEAR2  RGBA(120,92,36)

// ---------------------------------------------------------------- globals
static C3D_RenderTarget *topT, *botT;
static C2D_TextBuf tbuf;

enum { PH_IDLE, PH_OP, PH_MAIN, PH_ED };

static int    g_mode = 0;        // 0: RE582G風, 1: スモールワールド風
static int    g_group = 0;       // 0:通常 1:A 2:B 3:C
static int    g_song = 0;        // 次の曲 (0..5)
static int    g_dir = 1;         // 次回モード2方向 (+1 時計回り / -1 反時計回り)
static bool   g_hourOn = true;
static s64    g_offset = 0;      // NTP補正 (秒)
static char   g_msg[64] = "";

static int    g_phase = PH_IDLE;
static int    g_runMode = 0, g_runDir = 1;
static double g_runT0, g_mainT0, g_edT0, g_edMove = 6.0;
static float  g_pEd0 = 0;
static float  g_gear = 0, g_spin = 0, g_orn = 0;

static const double OPEN_DUR  = 1.6;   // モード1: 開く時間
static const double CLOSE_DUR = 2.5;   // モード1: 閉じる時間

static double nowsec(void) { return osGetTime() / 1000.0; }
static float clamp01(float t) { return t < 0 ? 0 : (t > 1 ? 1 : t); }
static float sm(float t) { t = clamp01(t); return t * t * (3 - 2 * t); }

// ---------------------------------------------------------------- audio (ndsp streaming)
#define NBUF       4
#define BUF_FRAMES 8192

static bool      g_audioOK = false;
static FILE     *g_f = NULL;
static u32       g_remain = 0;
static int       g_bpf = 4;
static ndspWaveBuf g_wb[NBUF];
static s16      *g_pcm[NBUF];
static bool      g_real = false;
static double    g_tT0 = 0, g_tFallback = 0, g_tDur = 0;

static bool wav_open(const char *path, u32 *rate_out, int *ch_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    u8 h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { fclose(f); return false; }
    u16 fmt = 0, chn = 0, bits = 0; u32 rate = 0, dsz = 0;
    bool gotfmt = false, gotdata = false;
    for (;;) {
        u8 ck[8];
        if (fread(ck, 1, 8, f) != 8) break;
        u32 sz = ck[4] | (ck[5] << 8) | (ck[6] << 16) | ((u32)ck[7] << 24);
        if (!memcmp(ck, "fmt ", 4) && sz >= 16) {
            u8 b[16];
            if (fread(b, 1, 16, f) != 16) break;
            fmt = b[0] | (b[1] << 8);
            chn = b[2] | (b[3] << 8);
            rate = b[4] | (b[5] << 8) | (b[6] << 16) | ((u32)b[7] << 24);
            bits = b[14] | (b[15] << 8);
            gotfmt = true;
            fseek(f, (sz - 16) + (sz & 1), SEEK_CUR);
        } else if (!memcmp(ck, "data", 4)) {
            dsz = sz; gotdata = true; break;
        } else {
            fseek(f, sz + (sz & 1), SEEK_CUR);
        }
    }
    if (!gotfmt || !gotdata || bits != 16 || (chn != 1 && chn != 2) || (fmt != 1 && fmt != 0xFFFE)) {
        fclose(f); return false;
    }
    long pos = ftell(f);
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    fseek(f, pos, SEEK_SET);
    if (end < pos) { fclose(f); return false; }
    if (dsz > (u32)(end - pos)) dsz = (u32)(end - pos);
    g_f = f; g_remain = dsz; *rate_out = rate; *ch_out = chn;
    return true;
}

static void trk_stop(void)
{
    if (g_audioOK) { ndspChnWaveBufClear(0); ndspChnReset(0); }
    if (g_f) { fclose(g_f); g_f = NULL; }
    g_remain = 0; g_real = false;
}

static void trk_pump(void)
{
    if (!g_real || !g_f) return;
    for (int i = 0; i < NBUF && g_remain > 0; i++) {
        int st = g_wb[i].status;
        if (st != NDSP_WBUF_FREE && st != NDSP_WBUF_DONE) continue;
        u32 want = BUF_FRAMES * g_bpf;
        if (want > g_remain) want = g_remain;
        size_t got = fread(g_pcm[i], 1, want, g_f);
        size_t n = got - (got % g_bpf);
        if (n == 0) { g_remain = 0; break; }
        g_remain = (got < want) ? 0 : g_remain - (u32)got;
        g_wb[i].data_vaddr = g_pcm[i];
        g_wb[i].nsamples = n / g_bpf;
        g_wb[i].looping = false;
        DSP_FlushDataCache(g_pcm[i], n);
        ndspChnWaveBufAdd(0, &g_wb[i]);
    }
}

static void trk_start(const char *name, double fallback, double now)
{
    trk_stop();
    g_tT0 = now; g_tFallback = fallback; g_tDur = 0;
    if (!g_audioOK) return;
    char p[96];
    snprintf(p, sizeof p, SONG_DIR "%s.wav", name);
    u32 rate; int ch;
    if (!wav_open(p, &rate, &ch)) return;
    g_bpf = ch * 2;
    g_tDur = (double)g_remain / g_bpf / rate;
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, (float)rate);
    ndspChnSetFormat(0, ch == 1 ? NDSP_FORMAT_MONO_PCM16 : NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = {0}; mix[0] = 1.0f; mix[1] = 1.0f;
    ndspChnSetMix(0, mix);
    memset(g_wb, 0, sizeof g_wb);
    for (int i = 0; i < NBUF; i++) g_wb[i].data_vaddr = g_pcm[i];
    g_real = true;
    trk_pump();
}

static bool trk_done(double now)
{
    if (!g_real) return (now - g_tT0) >= g_tFallback;
    if (g_remain > 0) return false;
    for (int i = 0; i < NBUF; i++)
        if (g_wb[i].status == NDSP_WBUF_QUEUED || g_wb[i].status == NDSP_WBUF_PLAYING) return false;
    return true;
}

static void audio_init(void)
{
    if (R_FAILED(ndspInit())) return;   // dspfirm.cdc が無いと失敗
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    for (int i = 0; i < NBUF; i++) {
        g_pcm[i] = (s16 *)linearAlloc(BUF_FRAMES * 4);
        if (!g_pcm[i]) return;
    }
    g_audioOK = true;
}

// ---------------------------------------------------------------- NTP
static void ntp_sync(void)
{
    u32 w = 0;
    if (R_FAILED(ACU_GetWifiStatus(&w)) || w == 0) { snprintf(g_msg, sizeof g_msg, "NTP: WiFi未接続"); return; }
    const u32 sz = 0x40000;
    void *buf = memalign(0x1000, sz);
    if (!buf) { snprintf(g_msg, sizeof g_msg, "NTP: メモリ不足"); return; }
    if (R_FAILED(socInit((u32 *)buf, sz))) { free(buf); snprintf(g_msg, sizeof g_msg, "NTP: socInit失敗"); return; }

    int ok = 0; s64 off = 0;
    struct hostent *he = gethostbyname(NTP_HOST);
    if (he && he->h_addrtype == AF_INET && he->h_addr_list[0]) {
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s >= 0) {
            struct sockaddr_in a;
            memset(&a, 0, sizeof a);
            a.sin_family = AF_INET; a.sin_port = htons(123);
            memcpy(&a.sin_addr, he->h_addr_list[0], 4);
            fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
            u8 pk[48]; memset(pk, 0, sizeof pk); pk[0] = 0x1B;
            if (sendto(s, pk, 48, 0, (struct sockaddr *)&a, sizeof a) == 48) {
                for (int i = 0; i < 60 && !ok; i++) {
                    u8 rx[48];
                    int n = recvfrom(s, rx, 48, 0, NULL, NULL);
                    if (n >= 48) {
                        u32 sec = ((u32)rx[40] << 24) | ((u32)rx[41] << 16) | ((u32)rx[42] << 8) | rx[43];
                        if (sec > 2208988800u) {
                            s64 unixt = (s64)sec - 2208988800LL;
                            off = unixt + TZ_OFFSET_SEC - (s64)time(NULL);
                            ok = 1;
                        }
                    } else {
                        svcSleepThread(50000000LL);
                    }
                }
            }
            close(s);
        }
    }
    socExit();
    free(buf);
    if (ok) { g_offset = off; snprintf(g_msg, sizeof g_msg, "NTP同期OK (補正 %+lld秒)", (long long)off); }
    else    { snprintf(g_msg, sizeof g_msg, "NTP: 取得失敗"); }
}

// ---------------------------------------------------------------- 2D transform helpers
typedef struct { float cx, cy, tx, ty, c, s; } Xf;
static Xf X = {0, 0, 0, 0, 1, 0};

// 角度ang(rad, 画面上で時計回りが正)で(cx,cy)まわりに回し、(tx,ty)だけ平行移動
static void xf_set(float cx, float cy, float tx, float ty, float ang)
{
    X.cx = cx; X.cy = cy; X.tx = tx; X.ty = ty; X.c = cosf(ang); X.s = sinf(ang);
}
static void T(float x, float y, float *ox, float *oy)
{
    float dx = x - X.cx, dy = y - X.cy;
    *ox = X.cx + X.tx + dx * X.c - dy * X.s;
    *oy = X.cy + X.ty + dx * X.s + dy * X.c;
}
static void tline(float x1, float y1, float x2, float y2, u32 c, float th)
{
    float a, b, d, e;
    T(x1, y1, &a, &b); T(x2, y2, &d, &e);
    C2D_DrawLine(a, b, c, d, e, c, th, 0);
}
static void tcircle(float x, float y, float r, u32 c)
{
    float a, b; T(x, y, &a, &b);
    C2D_DrawCircleSolid(a, b, 0, r, c);
}
// 半円 (right=1: 右半分, 0: 左半分)
static void thalf(float cx, float cy, float r, int right, u32 c)
{
    const int N = 24;
    float a0 = right ? -PI_F / 2 : PI_F / 2;
    float ox, oy, px = 0, py = 0;
    T(cx, cy, &ox, &oy);
    for (int k = 0; k <= N; k++) {
        float a = a0 + PI_F * k / N, x, y;
        T(cx + r * cosf(a), cy + r * sinf(a), &x, &y);
        if (k > 0) C2D_DrawTriangle(ox, oy, c, px, py, c, x, y, c, 0);
        px = x; py = y;
    }
}

// ---------------------------------------------------------------- vector digits (7 segment)
static const u8 SEG[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
static void tdigit(float x, float y, int d, float hw, float hh, u32 c)
{
    float px[6] = {-hw, hw, -hw, hw, -hw, hw};
    float py[6] = {-hh, -hh, 0, 0, hh, hh};
    static const int sg[7][2] = {{0,1},{1,3},{3,5},{4,5},{2,4},{0,2},{2,3}};
    for (int k = 0; k < 7; k++)
        if (SEG[d] & (1 << k))
            tline(x + px[sg[k][0]], y + py[sg[k][0]], x + px[sg[k][1]], y + py[sg[k][1]], c, 1.8f);
}
static void tnum(float x, float y, int n, float hw, float hh, u32 c)
{
    if (n >= 10) { tdigit(x - hw * 1.4f, y, n / 10, hw, hh, c); tdigit(x + hw * 1.4f, y, n % 10, hw, hh, c); }
    else tdigit(x, y, n, hw, hh, c);
}

// part: 0=全体, 1=左半分, 2=右半分
static void dial_face(int part, float cx, float cy, float R)
{
    if (part == 0) { tcircle(cx, cy, R, C_GOLD); tcircle(cx, cy, R - 4, C_DIAL); }
    else { int r = (part == 2); thalf(cx, cy, R, r, C_GOLD); thalf(cx, cy, R - 4, r, C_DIAL); }

    for (int i = 0; i < 60; i++) {
        int half = (i >= 1 && i <= 30) ? 2 : 1;   // 12時は左, 6時は右に所属
        if (part && half != part) continue;
        float a = i * 6 * D2R, s = sinf(a), c = cosf(a);
        float r1 = R - 5, r2 = (i % 5 == 0) ? R - 14 : R - 9;
        tline(cx + r1 * s, cy - r1 * c, cx + r2 * s, cy - r2 * c, C_TICK, (i % 5 == 0) ? 2.5f : 1.0f);
    }
    float hh = R * 0.07f, hw = hh * 0.55f, rn = R * 0.70f;
    for (int h = 1; h <= 12; h++) {
        int i = (h * 5) % 60;
        int half = (i >= 1 && i <= 30) ? 2 : 1;
        if (part && half != part) continue;
        float a = h * 30 * D2R;
        tnum(cx + rn * sinf(a), cy - rn * cosf(a), h, hw, hh, C_WHITE);
    }
}

// ---------------------------------------------------------------- gears / hands (screen coords, no transform)
static void gear(float x, float y, float r, int n, float rot, u32 c, u32 hole, int flower)
{
    if (flower) {
        for (int i = 0; i < n; i++) {
            float a = rot + i * 2 * PI_F / n;
            C2D_DrawCircleSolid(x + r * 0.62f * cosf(a), y + r * 0.62f * sinf(a), 0, r * 0.38f, c);
        }
        C2D_DrawCircleSolid(x, y, 0, r * 0.65f, c);
        C2D_DrawCircleSolid(x, y, 0, r * 0.30f, hole);
        C2D_DrawCircleSolid(x, y, 0, r * 0.12f, c);
    } else {
        C2D_DrawCircleSolid(x, y, 0, r * 0.82f, c);
        float h = PI_F / n * 0.5f;
        for (int i = 0; i < n; i++) {
            float a = rot + i * 2 * PI_F / n;
            float b1x = x + r * 0.78f * cosf(a - h), b1y = y + r * 0.78f * sinf(a - h);
            float b2x = x + r * 0.78f * cosf(a + h), b2y = y + r * 0.78f * sinf(a + h);
            float t1x = x + r * cosf(a - h * 0.6f),  t1y = y + r * sinf(a - h * 0.6f);
            float t2x = x + r * cosf(a + h * 0.6f),  t2y = y + r * sinf(a + h * 0.6f);
            C2D_DrawTriangle(b1x, b1y, c, b2x, b2y, c, t2x, t2y, c, 0);
            C2D_DrawTriangle(b1x, b1y, c, t2x, t2y, c, t1x, t1y, c, 0);
        }
        C2D_DrawCircleSolid(x, y, 0, r * 0.55f, hole);
        C2D_DrawCircleSolid(x, y, 0, r * 0.20f, c);
    }
}

static void gold_disc(float x, float y, float r, float rot)
{
    if (r < 2) return;
    gear(x, y, r, 18, rot, C_GOLD, C_GOLD_D, 0);
    C2D_DrawCircleSolid(x, y, 0, r * 0.62f, C_GOLD_D);
    C2D_DrawCircleSolid(x, y, 0, r * 0.50f, C_GOLD);
    for (int i = 0; i < 8; i++) {
        float a = rot * 1.0f + i * PI_F / 4;
        C2D_DrawLine(x, y, C_GOLD_D, x + r * 0.62f * cosf(a), y + r * 0.62f * sinf(a), C_GOLD_D, 2.0f, 0);
    }
    C2D_DrawCircleSolid(x, y, 0, r * 0.28f, C_GOLD_D);
    C2D_DrawCircleSolid(x, y, 0, r * 0.14f, C_GOLD);
}

static void hand(float cx, float cy, float a, float len, float tail, float th, u32 c)
{
    float s = sinf(a), co = cosf(a);
    float x0 = cx - tail * s, y0 = cy + tail * co, x1 = cx + len * s, y1 = cy - len * co;
    C2D_DrawLine(x0, y0, C_BLACK, x1, y1, C_BLACK, th + 2.5f, 0);   // 視認性用の縁取り
    C2D_DrawLine(x0, y0, c, x1, y1, c, th, 0);
}
static void hands(float cx, float cy, float R, float extra, const struct tm *t)
{
    float sec = (float)t->tm_sec;
    float min = t->tm_min + sec / 60.0f;
    float hr  = (t->tm_hour % 12) + min / 60.0f;
    hand(cx, cy, hr * 30 * D2R + extra,  R * 0.50f, 6, 5.0f, C_GOLD);
    hand(cx, cy, min * 6 * D2R + extra,  R * 0.78f, 8, 3.5f, C_WHITE);
    hand(cx, cy, sec * 6 * D2R + extra,  R * 0.88f, 12, 1.5f, C_RED);
    C2D_DrawCircleSolid(cx, cy, 0, 5, C_GOLD);
    C2D_DrawCircleSolid(cx, cy, 0, 2.5f, C_RED);
}

// ---------------------------------------------------------------- karakuri state machine
static void song_name(char *out, size_t n)
{
    static const char *pre[4] = {"", "A", "B", "C"};
    snprintf(out, n, "%s%d", pre[g_group], g_song + 1);
}

static float m2_main(float tm)
{
    const float mv = 3.0f, wt = 3.0f;
    if (tm < mv) return 90 * sm(tm / mv);          tm -= mv;
    if (tm < wt) return 90;                        tm -= wt;
    if (tm < mv) return 90 + 90 * sm(tm / mv);     tm -= mv;
    if (tm < wt) return 180;                       tm -= wt;
    if (tm < mv) return 180 + 90 * sm(tm / mv);
    return 270;                                    // メイン曲終了まで待機
}

static float m2_p(double now)
{
    if (g_phase == PH_MAIN) return m2_main((float)(now - g_mainT0));
    if (g_phase == PH_ED) {
        float k = sm((float)((now - g_edT0) / g_edMove));
        return g_pEd0 + (360 - g_pEd0) * k;
    }
    return 0;
}

static float m1_open(double now)
{
    if (g_phase == PH_IDLE) return 0;
    float o = sm((float)((now - g_runT0) / OPEN_DUR));
    float c = (g_phase == PH_ED) ? sm((float)((now - g_edT0) / CLOSE_DUR)) : 0;
    return o * (1 - c);
}

static void run_start(double now)
{
    if (g_phase != PH_IDLE) return;
    g_runMode = g_mode; g_runDir = g_dir;
    g_phase = PH_OP; g_runT0 = now;
    trk_start("OP", 3.0, now);
}
static void to_main(double now)
{
    char n[8]; song_name(n, sizeof n);
    g_phase = PH_MAIN; g_mainT0 = now;
    trk_start(n, 20.0, now);
}
static void to_ed(double now)
{
    g_pEd0 = m2_p(now);                       // PH_MAIN中に計算
    g_phase = PH_ED; g_edT0 = now;
    trk_start("ED", 6.0, now);
    g_edMove = (g_tDur > 0) ? (g_tDur < 3 ? 3 : (g_tDur > 12 ? 12 : g_tDur)) : 6.0;
}
static void run_end(void)
{
    trk_stop();
    g_phase = PH_IDLE;
    g_song = (g_song + 1) % 6;
    g_dir = -g_dir;                           // 1回ごとに回転方向を交互に
}

static void karakuri_update(double now, int monitor)
{
    if (monitor) {
        if (g_phase == PH_IDLE) run_start(now);
        else if (g_phase == PH_OP) { trk_stop(); to_main(now); }   // OPスキップ
    }
    if (g_phase != PH_IDLE) trk_pump();
    switch (g_phase) {
    case PH_OP:   if (trk_done(now)) to_main(now); break;
    case PH_MAIN: if (trk_done(now)) to_ed(now); break;
    case PH_ED: {
        double need = (g_runMode == 0) ? CLOSE_DUR : g_edMove;
        if (trk_done(now) && (now - g_edT0) >= need) run_end();
        break; }
    default: break;
    }
}

// ---------------------------------------------------------------- top screen
static void draw_mode1(const struct tm *t, double now)
{
    const float CX = 200, CY = 125, R = 85, PX = 200, PY = 34;
    float o = m1_open(now);
    float phi = o * 75.0f * D2R;

    // 奥の金色円盤
    if (o > 0.02f) {
        float r = 58 * sm(o);
        gold_disc(135, 150, r,  g_spin);
        gold_disc(265, 150, r, -g_spin);
    }
    // 下の小さな回転飾り
    gear(200, 226, 10, 8, g_orn, C_GEAR, C_BG1, 0);

    xf_set(PX, PY, 0, 0,  phi); dial_face(1, CX, CY, R);   // 左: 時計回り
    xf_set(PX, PY, 0, 0, -phi); dial_face(2, CX, CY, R);   // 右: 反時計回り
    xf_set(0, 0, 0, 0, 0);

    C2D_DrawCircleSolid(PX, PY, 0, 4, C_GOLD);             // 支点
    hands(CX, CY, R, 0, t);
}

static void draw_mode2(const struct tm *t, double now)
{
    const float R = 68, D = 50, HX = 200, HY = 70;
    float th = g_runDir * m2_p(now) * D2R;
    if (g_phase == PH_IDLE) th = 0;

    // 背景の装飾ギア
    gear(200,  55, 45, 14,  g_gear,        C_GEAR,  C_BG1, 0);   // 上の大ギア(通常は文字盤の裏)
    gear( 52, 120, 40,  8, -g_gear * 0.8f, C_GEAR2, C_BG1, 1);   // 左 (花形)
    gear(348, 120, 40,  8, -g_gear * 0.8f, C_GEAR2, C_BG1, 1);   // 右 (花形)
    gear(200, 212, 28, 12,  g_gear * 1.2f, C_GEAR,  C_BG1, 0);   // 下
    gear( 40,  30, 20, 10,  g_gear * 1.5f, C_GEAR2, C_BG1, 0);
    gear(360,  30, 20, 10, -g_gear * 1.5f, C_GEAR2, C_BG1, 0);

    // 文字盤: 時計中心(200,120)から D だけずれた位置で公転 + 自転
    float dx = 200 + D * sinf(th);
    float dy = 120 - D * cosf(th);
    xf_set(HX, HY, dx - HX, dy - HY, th);
    dial_face(0, HX, HY, R);
    xf_set(0, 0, 0, 0, 0);

    hands(dx, dy, R, th, t);                             // 針はダイヤルと一緒に回り常に正しい時刻を指す
}

static void draw_top(const struct tm *t, double now)
{
    C2D_TargetClear(topT, C_BG1);
    C2D_SceneBegin(topT);
    C2D_DrawRectangle(0, 0, 0, 400, 240, C_BG1, C_BG1, C_BG2, C_BG2);
    int m = (g_phase == PH_IDLE) ? g_mode : g_runMode;
    if (m == 0) draw_mode1(t, now); else draw_mode2(t, now);
}

// ---------------------------------------------------------------- bottom screen
typedef struct { int x, y, w, h; } Rect;
static const Rect R_MON = {10, 84, 300, 34};
static const Rect R_M1  = {10, 124, 148, 34}, R_M2 = {162, 124, 148, 34};
static const Rect R_G[4] = {{10,162,72,34},{86,162,72,34},{162,162,72,34},{238,162,72,34}};
static const Rect R_HR  = {10, 200, 148, 34}, R_NTP = {162, 200, 148, 34};

static bool hit(Rect r, touchPosition p)
{
    return p.px >= r.x && p.px < r.x + r.w && p.py >= r.y && p.py < r.y + r.h;
}

static void text_l(const char *s, float x, float y, float sc, u32 c)
{
    C2D_Text t;
    C2D_TextParse(&t, tbuf, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, x, y, 0, sc, sc, c);
}
static void text_c(const char *s, float x, float y, float w, float h, float sc, u32 c)
{
    C2D_Text t; float tw, th;
    C2D_TextParse(&t, tbuf, s);
    C2D_TextOptimize(&t);
    C2D_TextGetDimensions(&t, sc, sc, &tw, &th);
    C2D_DrawText(&t, C2D_WithColor, x + (w - tw) / 2, y + (h - th) / 2, 0, sc, sc, c);
}
static void btn(Rect r, const char *s, int on, float sc)
{
    C2D_DrawRectSolid(r.x, r.y, 0, r.w, r.h, on ? C_GOLD : RGBA(90, 100, 140));
    C2D_DrawRectSolid(r.x + 2, r.y + 2, 0, r.w - 4, r.h - 4, on ? RGBA(78, 58, 14) : RGBA(30, 38, 72));
    text_c(s, r.x, r.y, r.w, r.h, sc, on ? RGBA(255, 232, 140) : C_WHITE);
}

static void draw_bottom(const struct tm *t, bool sleeping)
{
    C2D_TargetClear(botT, C_BLACK);
    C2D_SceneBegin(botT);
    if (sleeping) return;                       // 擬似スリープ: 真っ黒
    C2D_DrawRectSolid(0, 0, 0, 320, 240, RGBA(10, 14, 30));

    static const char *grpL[4] = {"通常[1〜6]", "A[A1〜A6]", "B[B1〜B6]", "C[C1〜C6]"};
    static const char *grpB[4] = {"通常", "A", "B", "C"};
    static const char *pre[4]  = {"", "A", "B", "C"};
    static const char *phs[4]  = {"待機中", "OP再生中", "メイン曲", "ED"};
    char b[96];

    snprintf(b, sizeof b, "モード: %s", g_mode == 0 ? "1 RE582G風" : "2 スモールワールド風");
    text_l(b, 6, 2, 0.5f, C_WHITE);
    snprintf(b, sizeof b, "%02d:%02d:%02d", t->tm_hour, t->tm_min, t->tm_sec);
    text_l(b, 250, 2, 0.5f, C_GOLD);
    snprintf(b, sizeof b, "曲グループ: %s", grpL[g_group]);
    text_l(b, 6, 17, 0.5f, C_WHITE);
    snprintf(b, sizeof b, "次の曲: %s%d.wav", pre[g_group], g_song + 1);
    text_l(b, 6, 32, 0.5f, C_WHITE);
    snprintf(b, sizeof b, "次回モード2回転: %s", g_dir > 0 ? "時計回り" : "反時計回り");
    text_l(b, 6, 47, 0.5f, C_WHITE);
    snprintf(b, sizeof b, "毎正時: %s   状態: %s", g_hourOn ? "ON" : "OFF", phs[g_phase]);
    text_l(b, 6, 62, 0.5f, C_WHITE);
    if (g_msg[0]) text_l(g_msg, 160, 17, 0.42f, RGBA(150, 220, 150));
    if (!g_audioOK) text_l("音声無効(dspfirm.cdc無し)", 6, 74, 0.38f, C_RED);

    const char *ml = (g_phase == PH_OP) ? "OPスキップ" : (g_phase == PH_IDLE ? "モニター(テスト再生)" : "動作中...");
    btn(R_MON, ml, g_phase == PH_OP, 0.6f);
    btn(R_M1, "1:RE582G風", g_mode == 0, 0.5f);
    btn(R_M2, "2:スモールワールド風", g_mode == 1, 0.46f);
    for (int i = 0; i < 4; i++) btn(R_G[i], grpB[i], g_group == i, 0.6f);
    btn(R_HR, g_hourOn ? "毎正時: ON" : "毎正時: OFF", g_hourOn, 0.55f);
    btn(R_NTP, "NTP時刻同期", 0, 0.55f);
}

// ---------------------------------------------------------------- main
int main(void)
{
    gfxInitDefault();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
    topT = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    botT = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    tbuf = C2D_TextBufNew(4096);
    acInit();
    audio_init();
    ntp_sync();                                  // 起動時に一度試す (未接続なら本体RTCのまま)

    double lastAct = nowsec(), last = lastAct;
    bool sleeping = false;
    s64 lastHour = ((s64)time(NULL) + g_offset) / 3600;

    while (aptMainLoop()) {
        hidScanInput();
        u32 down = hidKeysDown(), held = hidKeysHeld();
        double now = nowsec();
        float dt = (float)(now - last); last = now;
        if (dt > 0.1f) dt = 0.1f;

        if (down & KEY_START) break;

        int monitor = 0;
        if (held & KEY_TOUCH) lastAct = now;
        if (down) lastAct = now;

        if (sleeping) {
            if (down) sleeping = false;           // タップ/キーで復帰 (操作は消費)
        } else {
            if (down & KEY_A) monitor = 1;
            if (down & KEY_TOUCH) {
                touchPosition tp; hidTouchRead(&tp);
                if (hit(R_MON, tp)) monitor = 1;
                else if (hit(R_M1, tp)) g_mode = 0;
                else if (hit(R_M2, tp)) g_mode = 1;
                else if (hit(R_HR, tp)) g_hourOn = !g_hourOn;
                else if (hit(R_NTP, tp)) {
                    if (g_phase == PH_IDLE) {
                        ntp_sync();
                        lastHour = ((s64)time(NULL) + g_offset) / 3600;
                        lastAct = nowsec(); last = lastAct;
                    } else snprintf(g_msg, sizeof g_msg, "動作中は同期できません");
                } else {
                    for (int i = 0; i < 4; i++) if (hit(R_G[i], tp)) g_group = i;
                }
            }
            if (now - lastAct > SLEEP_SEC) sleeping = true;
        }

        // 時刻
        time_t tt = (time_t)((s64)time(NULL) + g_offset);
        struct tm tmv = *localtime(&tt);
        s64 hkey = (s64)tt / 3600;
        if (hkey != lastHour) {
            lastHour = hkey;
            if (g_hourOn && g_phase == PH_IDLE) monitor = 1;   // 毎正時 (待機中のみ)
        }

        karakuri_update(now, monitor);

        // アニメーション
        g_orn += dt * 1.0f;
        if (g_phase != PH_IDLE) { g_gear += dt * 0.9f; g_spin += dt * 2.2f; }

        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        draw_top(&tmv, now);
        C2D_TextBufClear(tbuf);
        draw_bottom(&tmv, sleeping);
        C3D_FrameEnd(0);
    }

    trk_stop();
    if (g_audioOK) {
        for (int i = 0; i < NBUF; i++) if (g_pcm[i]) linearFree(g_pcm[i]);
        ndspExit();
    }
    acExit();
    C2D_TextBufDelete(tbuf);
    C2D_Fini(); C3D_Fini(); gfxExit();
    return 0;
}

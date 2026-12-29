/* MotorStorm port: the performance panel (PS3RECOMP_VK_FPS_HUD=2) and its log (PS3RECOMP_BENCH_LOG=<file>).
 *
 * The present thread only writes down when each picture was shown (bench_shown). A thread of its own
 * works out the numbers and paints, four times a second, so measuring does not cost a picture.
 * fps, average, lows and stutters cover the last minute, or the test between two presses of F10.
 *  - 1% low: fps over the slowest hundredth of the pictures; 0.1% low likewise.
 *  - stutter: a picture that took 33.3 ms or more AND 1.8 times the usual time of its neighbours, so a
 *    scene that is slow all along does not count as one long row of stutters.
 *  - bars: game = its busiest PPU thread, of one core; render likewise; SPU = all of them, in cores.
 * The log gets one line a second, one per stutter and one per test. */
#pragma once
#include "rsx_vk_bench_font.h"
#include <dirent.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { BENCH_RING = 1 << 16, BENCH_W = 700, BENCH_H = 452, BENCH_R = 24, BENCH_BINS = 5000, BENCH_BUFS = 4 };

typedef struct {
    float fps, game, avg, low1, low01, worst;     /* worst: longest picture of the last second, ms */
    float cores, main, render, spu, gpu, watts, mhz;   /* main, render, gpu: 0..100 */
    int cpus, stutters, gpu_ok;
    float graph[300]; int graph_n;                /* ms, oldest first */
    int testing, test_s, done_s;                  /* done_s: length of the test just finished, 0 = none */
} bench_view;

static struct {
    uint64_t at[BENCH_RING];                      /* ns, monotonic */
    uint64_t n;                                   /* pictures shown so far */
    uint64_t test_from, test_to;                  /* pictures, 0 = none */
    uint32_t key;                                 /* presses of F10 */
    uint32_t (*game_frames)(void);
    FILE* log;
    int started, visible;                         /* visible: the panel is on screen */
    uint32_t* paint;                              /* BENCH_W x BENCH_H, 0xAARRGGBB */
    void (*painted)(const uint32_t* px);
    uint32_t accent;
} s_bench;

static uint64_t bench_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void bench_shown(void)
{
    if (!s_bench.started) return;
    const uint64_t n = s_bench.n;
    s_bench.at[n % BENCH_RING] = bench_now();
    __atomic_store_n(&s_bench.n, n + 1, __ATOMIC_RELEASE);
}
static void bench_key(void) { __atomic_add_fetch(&s_bench.key, 1, __ATOMIC_RELEASE); }

/* ---- numbers ---------------------------------------------------------- */
static float bench_ms(uint64_t i) { return (float)((double)(s_bench.at[i % BENCH_RING] - s_bench.at[(i - 1) % BENCH_RING]) / 1e6); }
static float bench_usual(uint64_t i, uint64_t from)          /* median of the up to 31 before picture i */
{
    float v[31]; int n = 0;
    for (uint64_t k = i; k-- > from && n < 31;) {
        const float x = bench_ms(k); int j = n++;
        while (j > 0 && v[j - 1] > x) { v[j] = v[j - 1]; j--; }
        v[j] = x;
    }
    return n < 5 ? 0.0f : v[n / 2];
}
static int bench_is_stutter(uint64_t i, uint64_t from)
{
    const float x = bench_ms(i);
    if (x < 33.3f) return 0;
    const float u = bench_usual(i, from);
    return u > 0.0f && x >= 1.8f * u;
}
/* pictures from..to-1; picture i took bench_ms(i), so from >= 1 */
static void bench_range(uint64_t from, uint64_t to, float* avg, float* low1, float* low01, int* stutters)
{
    static uint32_t bin[BENCH_BINS + 1]; static double sum[BENCH_BINS + 1];
    memset(bin, 0, sizeof bin); memset(sum, 0, sizeof sum);
    double all = 0; uint64_t n = 0; int st = 0;
    for (uint64_t i = from; i < to; i++) {
        const float x = bench_ms(i);
        int b = (int)(x * 10.0f); if (b < 0) b = 0; if (b > BENCH_BINS) b = BENCH_BINS;
        bin[b]++; sum[b] += x; all += x; n++;
        if (x >= 33.3f) st += bench_is_stutter(i, from);
    }
    *stutters = st; *avg = *low1 = *low01 = 0;
    if (!n || all <= 0) return;
    *avg = (float)(n * 1000.0 / all);
    for (int k = 0; k < 2; k++) {
        const uint64_t want = (n + (k ? 999 : 99)) / (k ? 1000 : 100);
        uint64_t have = 0; double t = 0;
        for (int b = BENCH_BINS; b >= 0 && have < want; b--)
            if (bin[b]) {
                const uint64_t take = bin[b] < want - have ? bin[b] : want - have;
                t += sum[b] / bin[b] * (double)take; have += take;
            }
        *(k ? low01 : low1) = (float)(have * 1000.0 / t);
    }
}

#ifdef PS3_MINGW
#include <windows.h>
#include <tlhelp32.h>
#define BENCH_NVML "nvml.dll"
#else
#define BENCH_NVML "libnvidia-ml.so.1"
#endif
typedef struct { int tid; uint64_t ticks; } bench_task;
static void bench_threads(bench_view* v, double secs)
{
    static bench_task was[512]; static int was_n;
    bench_task now[512]; int n = 0;
    float main = 0, render = 0, spu = 0, all = 0;
    const int pid = (int)getpid();
    const double hz = (double)sysconf(_SC_CLK_TCK);
#ifdef PS3_MINGW
    typedef HRESULT (WINAPI *name_fn)(HANDLE, PWSTR*);
    static name_fn name_of; if (!name_of) name_of = (name_fn)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 te = { .dwSize = sizeof te }; int first = 1;
    if (snap == INVALID_HANDLE_VALUE) return;
    for (BOOL more = Thread32First(snap, &te); more && n < 512; more = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != (DWORD)pid) continue;
        const int tid = (int)te.th32ThreadID; HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!t) continue;
        char name[33] = " "; PWSTR w = NULL; FILETIME c, x, k, u;
        if (name_of && SUCCEEDED(name_of(t, &w)) && w) { for (int i = 0; i < 31 && w[i]; i++) name[i + 1] = (char)w[i], name[i + 2] = 0; LocalFree(w); }
        const BOOL got = GetThreadTimes(t, &c, &x, &k, &u); CloseHandle(t); if (!got) continue;
        now[n].tid = tid; now[n].ticks = ((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime);
        const int mine = first; first = 0;                   /* the process's first thread is the game's */
#else
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    for (struct dirent* e; (e = readdir(d)) && n < 512;) {
        const int tid = atoi(e->d_name);
        if (tid <= 0) continue;
        char path[64], buf[512];
        snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        const size_t got = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[got] = 0;
        char* const name = strchr(buf, '('); char* const end = strrchr(buf, ')');
        unsigned long long u = 0, k = 0;
        if (!name || !end || sscanf(end + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &u, &k) != 2) continue;
        *end = 0;
        now[n].tid = tid; now[n].ticks = u + k; const int mine = tid == pid;
#endif
        uint64_t before = now[n].ticks;
        for (int i = 0; i < was_n; i++) if (was[i].tid == tid) { before = was[i].ticks; break; }
        const float busy = secs > 0 ? (float)((double)(now[n].ticks - before) / hz / secs * 100.0) : 0;
        n++;
        all += busy;
        if (!strncmp(name + 1, "spu", 3) || !strncmp(name + 1, "raw spu", 7)) spu += busy;
        else if (!strncmp(name + 1, "rsx-", 4)) { if (busy > render) render = busy; }
        else if (mine || !strncmp(name + 1, "ppu", 3)) { if (busy > main) main = busy; }
    }
#ifdef PS3_MINGW
    CloseHandle(snap);
#else
    closedir(d);
#endif
    memcpy(was, now, (size_t)n * sizeof *now); was_n = n;
    v->main = main > 100 ? 100 : main; v->render = render > 100 ? 100 : render;
    v->spu = spu / 100.0f; v->cores = all / 100.0f;
}
static float bench_clock(int cpus)                          /* MHz of the fourth fastest core: past the idle ones */
{
    float top[4] = { 0 };
    for (int c = 0; c < cpus; c++) {
        char path[80]; float x = 0;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c);
        FILE* f = fopen(path, "r");
        if (!f) break;
        if (fscanf(f, "%f", &x) != 1) x = 0;
        fclose(f);
        for (int i = 0; i < 4; i++) if (x > top[i]) { const float t = top[i]; top[i] = x; x = t; }
    }
    return top[3] / 1000.0f;
}
static void bench_gpu(bench_view* v)
{
    static int (*util)(void*, unsigned[2]); static int (*power)(void*, unsigned*); static void* dev; static int tried;
    if (!tried) {
        tried = 1;
        void* const lib = dlopen(BENCH_NVML, RTLD_NOW);
        int (*init)(void) = lib ? (int (*)(void))dlsym(lib, "nvmlInit_v2") : NULL;
        int (*get)(unsigned, void**) = lib ? (int (*)(unsigned, void**))dlsym(lib, "nvmlDeviceGetHandleByIndex_v2") : NULL;
        if (init && get && !init() && !get(0, &dev)) {
            util = (int (*)(void*, unsigned[2]))dlsym(lib, "nvmlDeviceGetUtilizationRates");
            power = (int (*)(void*, unsigned*))dlsym(lib, "nvmlDeviceGetPowerUsage");
        } else dev = NULL;
    }
    unsigned u[2] = { 0 }, mw = 0;
    v->gpu_ok = dev && util && !util(dev, u);
    v->gpu = (float)u[0];
    v->watts = dev && power && !power(dev, &mw) ? mw / 1000.0f : 0;
}

/* ---- painting --------------------------------------------------------- */
static void bench_dot(uint32_t* p, uint32_t c, unsigned a)
{
    const uint32_t d = *p; uint32_t o = 0xFF000000u;
    for (int s = 0; s < 24; s += 8) { const int x = (int)(d >> s & 255), y = (int)(c >> s & 255); o |= (uint32_t)(x + (y - x) * (int)a / 255) << s; }
    *p = o;
}
static void bench_box(uint32_t* px, int x, int y, int w, int h, int r, uint32_t c)
{
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        const float dx = i < r ? r - i - 0.5f : i >= w - r ? i - (w - r) + 0.5f : 0, dy = j < r ? r - j - 0.5f : j >= h - r ? j - (h - r) + 0.5f : 0;
        float a = 1;
        if (dx > 0 && dy > 0) { a = r + 0.5f - sqrtf(dx * dx + dy * dy); a = a < 0 ? 0 : a > 1 ? 1 : a; }
        const int X = x + i, Y = y + j;
        if (a > 0 && X >= 0 && Y >= 0 && X < BENCH_W && Y < BENCH_H) bench_dot(px + Y * BENCH_W + X, c, (unsigned)(a * 255));
    }
}
typedef struct { const rsx_bench_glyph* g; int n; const uint8_t* px; } bench_font;
#define BENCH_FONT(name) ((bench_font){ rsx_bench_##name, (int)(sizeof rsx_bench_##name / sizeof *rsx_bench_##name), rsx_bench_##name##_px })
/* y is the base line; px NULL only measures. Returns the x after the text. */
static int bench_text(uint32_t* px, bench_font f, int x, int y, uint32_t c, const char* s)
{
    while (*s) {
        unsigned ch = (uint8_t)*s++;
        if (ch >= 0xE0) { ch = (ch & 15u) << 12 | ((uint8_t)s[0] & 63u) << 6 | ((uint8_t)s[1] & 63u); s += 2; }
        else if (ch >= 0xC0) { ch = (ch & 31u) << 6 | ((uint8_t)*s++ & 63u); }
        for (int i = 0; i < f.n; i++) {
            const rsx_bench_glyph* const g = f.g + i;
            if (g->ch != ch) continue;
            const int stride = (g->w + 1) / 2;
            if (px) for (int j = 0; j < g->h; j++) for (int k = 0; k < g->w; k++) {
                const unsigned v = f.px[g->at + (unsigned)(j * stride + k / 2)], a = (k & 1 ? v & 15u : v >> 4) * 17u;
                const int X = x + g->x + k, Y = y + g->y + j;
                if (a && X >= 0 && Y >= 0 && X < BENCH_W && Y < BENCH_H) bench_dot(px + Y * BENCH_W + X, c, a);
            }
            x += g->adv;
            break;
        }
    }
    return x;
}
static void bench_paint(uint32_t* px, const bench_view* v, uint32_t accent)
{
    enum { BG = 0x16171A, LINE = 0x34363C, DIM = 0x9A9DA6, INK = 0xFFFFFF, X0 = 30, X1 = BENCH_W - 30 };
    const bench_font big = BENCH_FONT(big), mid = BENCH_FONT(mid), text = BENCH_FONT(text);
    char s[64];
    for (int i = 0; i < BENCH_W * BENCH_H; i++) px[i] = 0xFF000000u | BG;

    bench_box(px, X0, 28, 14, 14, 7, v->testing ? 0xFF4B4Bu : accent);
    if (v->testing) snprintf(s, sizeof s, "Тест идёт %d:%02d", v->test_s / 60, v->test_s % 60);
    else if (v->done_s) snprintf(s, sizeof s, "Тест записан, %d:%02d", v->done_s / 60, v->done_s % 60);
    else snprintf(s, sizeof s, "MotorStorm Apocalypse");
    bench_text(px, text, X0 + 26, 44, INK, s);
    snprintf(s, sizeof s, v->testing ? "F10 стоп" : "F10 тест");
    bench_text(px, text, X1 - bench_text(NULL, text, 0, 0, 0, s), 44, DIM, s);

    snprintf(s, sizeof s, "%d", (int)(v->fps + 0.5f));
    int x = bench_text(px, big, X0, 140, accent, v->fps > 0 ? s : "-");
    bench_text(px, text, x + 12, 140, DIM, "fps");
    if (v->game > 0 && v->fps - v->game > 3) { snprintf(s, sizeof s, "игра %d", (int)(v->game + 0.5f)); bench_text(px, text, x + 12, 104, DIM, s); }
    snprintf(s, sizeof s, v->testing || v->done_s ? "статтеры за тест" : "статтеры за минуту");
    bench_text(px, text, X1 - bench_text(NULL, text, 0, 0, 0, s), 96, DIM, s);
    snprintf(s, sizeof s, "%d", v->stutters);
    bench_text(px, mid, X1 - bench_text(NULL, mid, 0, 0, 0, s), 140, INK, s);

    enum { GY = 166, GH = 92, GX1 = X1 - 74 };              /* graph: 0..50 ms */
    const float lines[2] = { 33.3f, 16.7f };
    for (int k = 0; k < 2; k++) {
        const int y = GY + GH - (int)(lines[k] / 50.0f * GH);
        for (int i = X0; i < GX1; i += 10) bench_box(px, i, y, 5, 1, 0, 0x5A5D66);
        bench_text(px, text, GX1 + 10, y + 9, DIM, k ? "17 мс" : "33 мс");
    }
    float last = -1;
    for (int i = 0; i < v->graph_n; i++) {
        float t = v->graph[i] > 50 ? 50 : v->graph[i];
        const float y = GY + GH - t / 50.0f * GH, a = last < 0 ? y : last;
        const int gx = GX1 - 2 * (v->graph_n - i);
        const int lo = (int)(a < y ? a : y), hi = (int)(a > y ? a : y);
        if (gx >= X0) bench_box(px, gx, lo - 1, 2, hi - lo + 3, 0, v->graph[i] >= 33.3f ? 0xFF8A5Bu : INK);
        last = y;
    }

    const struct { const char* name; float x; } n3[3] = { { "средний", v->avg }, { "1% low", v->low1 }, { "0.1% low", v->low01 } };
    x = X0;
    for (int k = 0; k < 3; k++) {
        x = bench_text(px, text, x, 306, DIM, n3[k].name) + 10;
        snprintf(s, sizeof s, "%.0f", n3[k].x);
        x = bench_text(px, mid, x, 308, INK, s) + 26;
    }
    bench_box(px, X0, 330, X1 - X0, 2, 0, LINE);

    char val[5][16]; float part[5];
    const char* const name[5] = { "CPU", "Игра", "Рендер", "SPU", "GPU" };
    part[0] = v->cpus ? v->cores / v->cpus * 100.0f : 0; part[1] = v->main; part[2] = v->render; part[3] = v->spu / 6.0f * 100.0f; part[4] = v->gpu;
    for (int k = 0; k < 5; k++) snprintf(val[k], sizeof val[k], "%.0f%%", part[k]);
    snprintf(val[3], sizeof val[3], "%.1f", v->spu);
    if (!v->gpu_ok) snprintf(val[4], sizeof val[4], "-");
    for (int k = 0; k < 5; k++) {
        const int w = 110, bx = X0 + k * (X1 - X0 - w) / 4;
        bench_text(px, text, bx, 366, DIM, name[k]);
        bench_text(px, mid, bx, 406, INK, val[k]);
        bench_box(px, bx, 420, w, 8, 4, LINE);
        const float p = part[k] < 0 ? 0 : part[k] > 100 ? 100 : part[k];
        const int fw = (int)(p / 100.0f * w);
        if (fw >= 8) bench_box(px, bx, 420, fw, 8, 4, p >= 90 ? 0xFF8A5Bu : accent);
    }
}

/* ---- the thread ------------------------------------------------------- */
static void* bench_thread(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "bench");
    bench_view v = { .cpus = (int)sysconf(_SC_NPROCESSORS_ONLN) };
    const uint64_t born = bench_now();
    uint64_t second = born, told = 1, done_at = 0;
    uint32_t key = 0, game = s_bench.game_frames ? s_bench.game_frames() : 0;
    int tests = 0;
    if (s_bench.log) fprintf(s_bench.log, "# seconds, fps on screen, fps of the game, longest ms, cpu cores, game thread %%, render thread %%, spu cores, gpu %%, gpu W, cpu MHz\n");
    for (;;) {
        const struct timespec nap = { 0, 250000000 };
        nanosleep(&nap, NULL);
        const uint64_t now = bench_now(), n = __atomic_load_n(&s_bench.n, __ATOMIC_ACQUIRE);
        const uint64_t oldest = n > BENCH_RING - 1000 ? n - (BENCH_RING - 1000) : 1;
        const uint32_t k = __atomic_load_n(&s_bench.key, __ATOMIC_ACQUIRE);
        if (n < 3 || !(s_bench.log || __atomic_load_n(&s_bench.visible, __ATOMIC_RELAXED))) { key = k; second = now; continue; }
        uint64_t from = n, sec = n;
        while (from > oldest && now - s_bench.at[(from - 1) % BENCH_RING] < 60000000000ull) from--;
        while (sec > oldest && now - s_bench.at[(sec - 1) % BENCH_RING] < 1000000000ull) sec--;
        if (from < 1) from = 1;
        if (sec < 1) sec = 1;
        if (k != key) {
            key = k;
            if (v.testing) { v.testing = 0; s_bench.test_to = n; v.done_s = (int)((now - done_at) / 1000000000ull); }
            else { v.testing = 1; v.done_s = 0; s_bench.test_from = n; done_at = now; }
            if (!v.testing) {
                const uint64_t a = s_bench.test_from > oldest ? s_bench.test_from : oldest;
                bench_range(a, n, &v.avg, &v.low1, &v.low01, &v.stutters);
                char line[200];
                snprintf(line, sizeof line, "# test %d: %.1f s, average %.1f, 1%% low %.1f, 0.1%% low %.1f, stutters %d", ++tests, (now - done_at) / 1e9, v.avg, v.low1, v.low01, v.stutters);
                fprintf(stderr, "[bench] %s\n", line + 2);
                if (s_bench.log) { fprintf(s_bench.log, "%s\n", line); fflush(s_bench.log); }
                done_at = now;
            } else if (s_bench.log) fprintf(s_bench.log, "# test %d starts at %.1f\n", tests + 1, (now - born) / 1e9);
        }
        if (v.done_s && now - done_at > 20000000000ull) v.done_s = 0;       /* back to the last minute */
        if (v.testing) { v.test_s = (int)((now - done_at) / 1000000000ull); from = s_bench.test_from > oldest ? s_bench.test_from : oldest; }
        if (!v.done_s) bench_range(from, n, &v.avg, &v.low1, &v.low01, &v.stutters);
        v.graph_n = 0;
        for (uint64_t i = n > 300 + oldest ? n - 300 : oldest; i < n; i++) v.graph[v.graph_n++] = bench_ms(i);
        if (now - second >= 1000000000ull) {
            const double secs = (now - second) / 1e9;
            v.fps = 0; v.worst = 0;
            for (uint64_t i = sec; i < n; i++) if (bench_ms(i) > v.worst) v.worst = bench_ms(i);
            if (n - sec > 1) v.fps = (float)((n - sec - 1) * 1e9 / (double)(s_bench.at[(n - 1) % BENCH_RING] - s_bench.at[sec % BENCH_RING]));
            if (s_bench.game_frames) { const uint32_t g = s_bench.game_frames(); v.game = (float)((g - game) / secs); game = g; }
            bench_threads(&v, secs);
            bench_gpu(&v);
            v.mhz = bench_clock(v.cpus);
            second = now;
            if (s_bench.log) {
                if (told < oldest) told = oldest;
                for (; told < n; told++) if (bench_is_stutter(told, oldest))
                    fprintf(s_bench.log, "# stutter at %.2f: %.1f ms\n", (s_bench.at[told % BENCH_RING] - born) / 1e9, bench_ms(told));
                fprintf(s_bench.log, "%.1f,%.1f,%.1f,%.1f,%.2f,%.0f,%.0f,%.2f,%.0f,%.1f,%.0f\n", (now - born) / 1e9, v.fps, v.game, v.worst, v.cores, v.main, v.render, v.spu, v.gpu, v.watts, v.mhz);
                fflush(s_bench.log);
            }
        }
        if (s_bench.painted && __atomic_load_n(&s_bench.visible, __ATOMIC_RELAXED)) { bench_paint(s_bench.paint, &v, s_bench.accent); s_bench.painted(s_bench.paint); }
    }
    return NULL;
}
static void bench_start(uint32_t (*game_frames)(void), void (*painted)(const uint32_t*), uint32_t accent)
{
    if (s_bench.started) return;
    const char* const path = getenv("PS3RECOMP_BENCH_LOG");
    s_bench.game_frames = game_frames; s_bench.painted = painted; s_bench.accent = accent;
    if (path && *path && !(s_bench.log = fopen(path, "w"))) fprintf(stderr, "[bench] cannot write %s\n", path);
    if (!s_bench.log && !painted) return;
    if (painted && !(s_bench.paint = (uint32_t*)malloc(BENCH_W * BENCH_H * 4u))) return;
    pthread_t t;
    s_bench.started = 1;
    if (pthread_create(&t, NULL, bench_thread, NULL)) s_bench.started = 0; else pthread_detach(t);
}

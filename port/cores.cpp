/* Which core each busy thread runs on (Linux).
 *
 * A race keeps nine threads busy: the game's main thread, the reader of the GCM command stream, the Vulkan
 * thread, two that prepare vertices, five or six SPUs of SPURS and the sound engine's own SPU. On a CPU with
 * two kinds of cores the scheduler moved them about freely: the main thread spent 30 % of its time on a slow
 * core and shared a fast one with another busy thread for 37 %. Measured on an i7-12650H (6 fast + 4 slow),
 * the same standing scene, layouts switched every 4 s: free 42-45 fps, this one 47-49; the main thread's
 * own time 13.4-14.1 -> 10.7-11 ms a frame.
 *
 * The last three fast cores belong to the main thread, the GCM reader and the Vulkan thread, the first one to
 * the sound (on a slow core it is 95 % busy, on the edge of dropping out); everybody else shares what is left.
 * Affinity is inherited, so a thread the main thread starts would stay on its core: new threads are looked
 * for four times a second. PS3_CORES=0 leaves it all to the scheduler.
 *
 * SPUs share fast and slow cores, and a job of 8 ms that began on a slow one stayed there while the fast ones
 * went idle, with the main thread waiting for just that job. So an SPU that goes to sleep on a fast core hands
 * it to the SPU that has been busy the longest on a slow one (a move takes 0.05-0.1 ms). PS3_CORES_LIFT=0: off,
 * =<seconds>: on and off in turns, to compare (off while CLOCK_MONOTONIC / seconds is odd);
 * =<seconds>:<us>: move jobs that have run for that long. */
#if defined(__linux__)
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#if __has_include(<sys/rseq.h>)
#include <sys/rseq.h>
#endif
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <chrono>
#include <vector>

static std::string slurp(const char* path)
{
    char b[256]; FILE* f = fopen(path, "r"); if (!f) return "";
    const size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0; b[strcspn(b, "\n")] = 0; return b;
}
static cpu_set_t cpu_list(const std::string& s)            /* "0-3,8" */
{
    cpu_set_t c; CPU_ZERO(&c);
    for (const char* p = s.c_str(); *p;) {
        char* e; const long a = strtol(p, &e, 10); long b = a; if (e == p) break;
        if (*e == '-') b = strtol(e + 1, &e, 10);
        for (long i = a; i <= b && i < CPU_SETSIZE; i++) CPU_SET((int)i, &c);
        p = *e == ',' ? e + 1 : e;
    }
    return c;
}
static void take(cpu_set_t* from, const cpu_set_t& c) { for (int i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &c)) CPU_CLR(i, from); }

enum { MAIN, FIFO, RENDER, SOUND, REST, ROLES };
static cpu_set_t s_set[ROLES];
static int role_of(int tid, const std::string& n)
{
    if (tid == (int)getpid()) return MAIN;
    if (n == "gcm-fifo") return FIFO;
    if (n == "rsx-backend") return RENDER;
    if (!n.compare(0, 9, "spu Multi")) return SOUND;
    return REST;
}
static void layout_loop()
{
    struct seen { int role, looks; bool here; };
    std::map<int, seen> known;
    /* PS3_CORES_TRY=<seconds>:<letters>: SPUs and vertex threads may in turns also use the cores of the GCM reader (f),
     * Vulkan (r), the main thread (m), the sound (s); off while CLOCK_MONOTONIC / seconds is odd. */
    const char* const t = getenv("PS3_CORES_TRY"); const char* const with = t ? strchr(t, ':') : nullptr;
    const double turn = with ? atof(t) : 0; const cpu_set_t plain = s_set[REST]; cpu_set_t wide = plain; int was = -1;
    if (turn > 0) for (int r = MAIN; r <= SOUND; r++) if (strchr(with, "mfrs"[r])) CPU_OR(&wide, &wide, &s_set[r]);
    for (;; std::this_thread::sleep_for(std::chrono::milliseconds(turn > 0 ? 20 : 250))) {
        if (turn > 0) {
            timespec n; clock_gettime(CLOCK_MONOTONIC, &n);
            const int now = (int)((long long)((double)n.tv_sec + n.tv_nsec * 1e-9) / (long long)turn & 1);
            if (now != was) {
                was = now; s_set[REST] = now ? plain : wide;
                for (auto& k : known) if (k.second.role == REST) sched_setaffinity(k.first, sizeof s_set[REST], &s_set[REST]);
            }
        }
        DIR* d = opendir("/proc/self/task"); if (!d) return;
        for (auto& k : known) k.second.here = false;
        while (dirent* e = readdir(d)) {
            const int tid = atoi(e->d_name); if (tid <= 0) continue;
            seen& s = known.try_emplace(tid, seen{ -1, 0, true }).first->second; s.here = true;
            if (s.looks >= 8) continue;                    /* a thread gets its name a little after its start */
            s.looks++;
            char p[64]; snprintf(p, sizeof p, "/proc/self/task/%d/comm", tid);
            const int r = role_of(tid, slurp(p));
            if (r != s.role && !sched_setaffinity(tid, sizeof s_set[r], &s_set[r])) s.role = r;
        }
        closedir(d);
        for (auto i = known.begin(); i != known.end();) i = i->second.here ? std::next(i) : known.erase(i);
    }
}

#if defined(RSEQ_SIG)
struct alignas(64) lane {
    std::atomic<uint64_t> since{0};                         /* when it got back to work, 0 asleep or not seen */
    std::atomic<int> moving{0};
    const volatile uint32_t* cpu = nullptr;                 /* the kernel keeps the thread's cpu number here */
    int tid = 0;
};
static lane s_lane[16];
static std::atomic<int> s_lanes{0};
static uint8_t s_kind[CPU_SETSIZE];                         /* 1 a fast cpu the SPUs may use, 2 a slow one */
static int s_twin[CPU_SETSIZE];                             /* the other thread of the same core, or -1 */
static uint64_t s_turns, s_long = 1000000;
static uint64_t now_ns() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void rest_hook(int resting)
{
    static thread_local lane* me = nullptr; static thread_local bool no = false;
    if (!me) {
        if (no) return;
        char name[32] = ""; pthread_getname_np(pthread_self(), name, sizeof name);
        const int i = role_of(gettid(), name) == REST ? s_lanes.fetch_add(1) : 16;
        if (i >= 16) { no = true; return; }
        lane& l = s_lane[i]; l.tid = gettid();
        l.cpu = &reinterpret_cast<struct rseq*>(static_cast<char*>(__builtin_thread_pointer()) + __rseq_offset)->cpu_id;
        me = &l;
    }
    const uint64_t t = now_ns();
    if (!resting) { me->since.store(t, std::memory_order_release); return; }
    me->since.store(0, std::memory_order_relaxed);
    const uint32_t at = *me->cpu;
    if (at >= CPU_SETSIZE || s_kind[at] != 1) return;
    if (s_turns && (t / s_turns & 1)) return;
    lane* best = nullptr; uint64_t longest = s_long;        /* shorter jobs are over before the move pays */
    const int n = std::min(s_lanes.load(std::memory_order_acquire), 16);
    for (int i = 0; i < n; i++) {
        lane& l = s_lane[i]; const uint64_t b = l.since.load(std::memory_order_acquire);
        if (&l == me || !b) continue;
        const uint32_t c = *l.cpu;
        if (c >= CPU_SETSIZE) continue;
        if ((int)c == s_twin[at]) return;                   /* half a fast core is no better than a slow one */
        if (s_kind[c] == 2 && t > b && t - b > longest) { longest = t - b; best = &l; }
    }
    if (!best || best->moving.exchange(1)) return;
    /* There, and free to go again at once: tied to this cpu it would have to share it with whoever wakes up here. */
    cpu_set_t one; CPU_ZERO(&one); CPU_SET((int)at, &one);
    if (!sched_setaffinity(best->tid, sizeof one, &one)) sched_setaffinity(best->tid, sizeof s_set[REST], &s_set[REST]);
    best->moving.store(0, std::memory_order_release);
}
extern "C" void (*g_spu_rest_hook)(int);
static void lift_start(const cpu_set_t& quick)
{
    if (const char* e = getenv("PS3_CORES_LIFT"); e && *e) { if (*e == '0') return; s_turns = (uint64_t)(atof(e) * 1e9); if (const char* c = strchr(e, ':')) s_long = (uint64_t)atoi(c + 1) * 1000; }
    if (!__rseq_size) return;                               /* no cpu numbers from the kernel */
    for (int i = 0; i < CPU_SETSIZE; i++) {
        s_twin[i] = -1; if (!CPU_ISSET(i, &s_set[REST])) continue;
        s_kind[i] = CPU_ISSET(i, &quick) ? 1 : 2;
        char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", i);
        const cpu_set_t c = cpu_list(slurp(p));
        for (int k = 0; k < CPU_SETSIZE; k++) if (k != i && CPU_ISSET(k, &c)) s_twin[i] = k;
    }
    g_spu_rest_hook = rest_hook;
}
#else
static void lift_start(const cpu_set_t&) {}
#endif
void port_cores_start()
{
    if (const char* e = getenv("PS3_CORES"); e && *e == '0') return;
    const int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    cpu_set_t all; if (sched_getaffinity(0, sizeof all, &all) || CPU_COUNT(&all) != cpus) return;   /* somebody chose already */
    const std::string fast = slurp("/sys/devices/cpu_core/cpus");
    const cpu_set_t quick = fast.empty() ? all : cpu_list(fast);
    std::vector<cpu_set_t> P; int slow = 0; cpu_set_t left = all;
    for (int i = 0; i < CPU_SETSIZE; i++) {
        if (!CPU_ISSET(i, &left)) continue;
        char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", i);
        cpu_set_t c = cpu_list(slurp(p)); if (!CPU_ISSET(i, &c)) return;
        take(&left, c); if (CPU_ISSET(i, &quick)) P.push_back(c); else slow++;
    }
    if (P.size() < 6 || P.size() + slow < 10) return;      /* fewer cores than busy threads: not measured, left alone */
    const size_t n = P.size();
    s_set[MAIN] = P[n - 1]; s_set[FIFO] = P[n - 2]; s_set[RENDER] = P[n - 3]; s_set[SOUND] = P[0]; s_set[REST] = all;
    for (int r = MAIN; r <= SOUND; r++) take(&s_set[REST], s_set[r]);
    fprintf(stderr, "[cores] %zu fast and %d slow cores: the main thread, the GCM reader, Vulkan and the sound get a fast one each\n", n, slow);
    if (slow) lift_start(quick);
    std::thread t(layout_loop); pthread_setname_np(t.native_handle(), "cores"); t.detach();
}
#else
void port_cores_start() {}
#endif

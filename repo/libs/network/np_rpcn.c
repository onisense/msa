/* Sign-in to an RPCN server. See np_rpcn.h.
 *
 * The protocol, little-endian, over TLS: a packet is u8 kind (0 request, 1 reply, 2 notification, 3 server info),
 * u16 command, u32 size with this header, u64 id, then the body. The server speaks first and names its version. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "np_rpcn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
int  np_rpcn_configured(void) { return 0; }
int  np_rpcn_online(void) { return 0; }
const char* np_rpcn_name(void) { return NULL; }
void np_rpcn_start(void) {}
int  np_rpcn_request_ticket(const char* s, const void* c, uint32_t n) { (void)s; (void)c; (void)n; return -1; }
uint32_t np_rpcn_ticket(void* o, uint32_t c) { (void)o; (void)c; return 0; }
uint32_t np_rpcn_ticket_param(int i, void* o, uint32_t c) { (void)i; (void)o; (void)c; return 0; }
void np_rpcn_handlers(void (*a)(int), void (*b)(uint32_t)) { (void)a; (void)b; }
void np_rpcn_pump(void) {}
#else
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { RPCN_VERSION = 34, HEAD = 15, BODY_MAX = 1 << 20, TICKET_MAX = 65536, WAIT_MS = 10000 };
enum { CMD_LOGIN = 0, CMD_TERMINATE = 1, CMD_TICKET = 28 };
enum { K_REQUEST, K_REPLY, K_NOTE, K_SERVER };

/* OpenSSL, only if the player goes online */
static struct {
    void* (*TLS_client_method)(void); void* (*SSL_CTX_new)(const void*); void (*SSL_CTX_free)(void*);
    void* (*SSL_new)(void*); void (*SSL_free)(void*); int (*SSL_set_fd)(void*, int); int (*SSL_connect)(void*);
    int (*SSL_read)(void*, void*, int); int (*SSL_write)(void*, const void*, int); int (*SSL_pending)(const void*);
    int (*SSL_get_error)(const void*, int); long (*SSL_ctrl)(void*, int, long, void*);
} T;
static int tls_load(void)
{
    static const char* const lib[] = { "libssl.so.4", "libssl.so.3", "libssl.so" };
    void* h = NULL;
    for (unsigned i = 0; i < 3 && !h; i++) h = dlopen(lib[i], RTLD_NOW | RTLD_LOCAL);
    if (!h) return -1;
    #define GET(f) if (!(*(void**)&T.f = dlsym(h, #f))) return -1
    GET(TLS_client_method); GET(SSL_CTX_new); GET(SSL_CTX_free); GET(SSL_new); GET(SSL_free); GET(SSL_set_fd); GET(SSL_connect);
    GET(SSL_read); GET(SSL_write); GET(SSL_pending); GET(SSL_get_error); GET(SSL_ctrl);
    #undef GET
    return 0;
}

static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static int s_loaded, s_started, s_online, s_told = -1, s_wake[2] = { -1, -1 };
static char s_host[256], s_npid[17], s_password[256], s_token[64];
static int s_port = 31313;
static struct { int want, sent; uint64_t id; uint32_t len; char service[64]; uint8_t cookie[1024]; } s_ask;
static uint8_t s_ticket[TICKET_MAX]; static uint32_t s_ticket_len;
static int s_answer = -1;                        /* a ticket's answer waits for the title: its size, 0 for none */
static void (*s_on_state)(int); static void (*s_on_ticket)(uint32_t);

static void load(void)
{
    if (s_loaded) return;
    s_loaded = 1;
    const char* path = getenv("PS3_RPCN");
    if (!path || !*path || !getenv("PS3_NET_ONLINE")) return;
    FILE* f = fopen(path, "r");
    if (!f) { fprintf(stderr, "[rpcn] cannot read the account file\n"); return; }
    char l[512];
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char* v = strchr(l, '='); if (!v) continue;
        *v++ = 0;
        if (!strcmp(l, "host")) snprintf(s_host, sizeof s_host, "%s", v);
        else if (!strcmp(l, "npid")) snprintf(s_npid, sizeof s_npid, "%s", v);
        else if (!strcmp(l, "password")) snprintf(s_password, sizeof s_password, "%s", v);
        else if (!strcmp(l, "token")) snprintf(s_token, sizeof s_token, "%s", v);
    }
    memset(l, 0, sizeof l);
    fclose(f);
    char* c = strchr(s_host, ':');
    if (c) { *c = 0; s_port = atoi(c + 1); }
    if (!s_host[0] || !s_npid[0] || !s_password[0] || s_port < 1 || s_port > 65535) { fprintf(stderr, "[rpcn] the account file is not complete\n"); s_npid[0] = 0; }
}
int np_rpcn_configured(void)
{
    pthread_mutex_lock(&s_mu); load(); const int r = s_npid[0] != 0; pthread_mutex_unlock(&s_mu);
    return r;
}
const char* np_rpcn_name(void) { return np_rpcn_configured() ? s_npid : NULL; }
int np_rpcn_online(void) { return __atomic_load_n(&s_online, __ATOMIC_ACQUIRE); }

/* ---- the connection: only its own thread touches it ---- */
static int c_fd = -1; static void *c_ssl, *c_ctx; static uint64_t c_id;
static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static void put(uint8_t* p, uint64_t v, int n) { while (n--) { *p++ = (uint8_t)v; v >>= 8; } }
static uint64_t get(const uint8_t* p, int n) { uint64_t v = 0; while (n--) v = v << 8 | p[n]; return v; }

static void hang_up(void)
{
    if (c_ssl) T.SSL_free(c_ssl);
    if (c_ctx) T.SSL_CTX_free(c_ctx);
    if (c_fd >= 0) close(c_fd);
    c_ssl = c_ctx = NULL; c_fd = -1;
}
/* waits until the call r of the library may be tried again; 0, or -1 when it failed for good or time is up */
static int again(int r, uint64_t until)
{
    const int e = T.SSL_get_error(c_ssl, r);
    if (e != 2 && e != 3) return -1;             /* WANT_READ, WANT_WRITE */
    const uint64_t n = now_ms();
    if (n >= until) return -1;
    struct pollfd p = { c_fd, (short)(e == 2 ? POLLIN : POLLOUT), 0 };
    return poll(&p, 1, (int)(until - n)) < 0 && errno != EINTR ? -1 : 0;
}
static int move(int out, void* buf, uint32_t len)
{
    uint8_t* p = buf; const uint64_t until = now_ms() + WAIT_MS;
    while (len) {
        const int r = out ? T.SSL_write(c_ssl, p, (int)len) : T.SSL_read(c_ssl, p, (int)len);
        if (r > 0) { p += r; len -= (uint32_t)r; }
        else if (again(r, until)) return -1;
    }
    return 0;
}
static int say(int cmd, const uint8_t* body, uint32_t len, uint64_t* id)
{
    uint8_t* b = malloc(HEAD + len); if (!b) return -1;
    b[0] = K_REQUEST; put(b + 1, (uint64_t)cmd, 2); put(b + 3, HEAD + len, 4); put(b + 7, *id = 0x100000000ull + ++c_id, 8);
    if (len) memcpy(b + HEAD, body, len);
    const int r = move(1, b, HEAD + len);
    memset(b, 0, HEAD + len); free(b);
    return r;
}
/* one packet; the body is the caller's to free */
static int hear(int* kind, int* cmd, uint64_t* id, uint8_t** body, uint32_t* len)
{
    uint8_t h[HEAD];
    *body = NULL;
    if (move(0, h, HEAD)) return -1;
    const uint32_t n = (uint32_t)get(h + 3, 4);
    if (n < HEAD || n > BODY_MAX) return -1;
    *kind = h[0]; *cmd = (int)get(h + 1, 2); *id = get(h + 7, 8); *len = n - HEAD;
    *body = malloc(*len + 1); if (!*body) return -1;
    if (*len && move(0, *body, *len)) { free(*body); *body = NULL; return -1; }
    return 0;
}
static int reach(void)
{
    char port[8]; snprintf(port, sizeof port, "%d", s_port);
    struct addrinfo want = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *found = NULL;
    if (getaddrinfo(s_host, port, &want, &found)) { printf("[rpcn] no address for the server\n"); return -1; }
    for (struct addrinfo* a = found; a && c_fd < 0; a = a->ai_next) {
        const int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        int bad = connect(fd, a->ai_addr, a->ai_addrlen);
        if (bad && errno == EINPROGRESS) {
            struct pollfd p = { fd, POLLOUT, 0 }; int e = 1; socklen_t l = sizeof e;
            bad = poll(&p, 1, WAIT_MS) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l) || e;
        }
        if (bad) close(fd); else c_fd = fd;
    }
    freeaddrinfo(found);
    if (c_fd < 0) { printf("[rpcn] the server does not answer\n"); return -1; }
    c_ctx = T.SSL_CTX_new(T.TLS_client_method()); c_ssl = c_ctx ? T.SSL_new(c_ctx) : NULL;
    if (!c_ssl || T.SSL_set_fd(c_ssl, c_fd) != 1) return -1;
    T.SSL_ctrl(c_ssl, 55, 0, s_host);            /* SSL_set_tlsext_host_name. RPCN's certificate is its own: nothing to check it against */
    const uint64_t until = now_ms() + WAIT_MS;
    int r;
    while ((r = T.SSL_connect(c_ssl)) != 1) if (again(r, until)) { printf("[rpcn] no secure connection\n"); return -1; }
    int kind, cmd; uint64_t id; uint8_t* b; uint32_t n;
    if (hear(&kind, &cmd, &id, &b, &n)) return -1;
    const uint32_t v = kind == K_SERVER && n >= 4 ? (uint32_t)get(b, 4) : 0;
    free(b);
    if (v != RPCN_VERSION) { printf("[rpcn] the server speaks version %u, this port %d\n", v, RPCN_VERSION); return -2; }
    return 0;
}
/* 0 signed in, -1 try again later, -2 no use trying */
static int sign_in(void)
{
    uint8_t b[600]; uint32_t n = 0;
    const char* const part[3] = { s_npid, s_password, s_token };
    for (int i = 0; i < 3; i++) { const uint32_t l = (uint32_t)strlen(part[i]) + 1; memcpy(b + n, part[i], l); n += l; }
    uint64_t id, got; int kind, cmd; uint8_t* r = NULL; uint32_t len;
    const int bad = say(CMD_LOGIN, b, n, &id);
    memset(b, 0, sizeof b);
    if (bad) return -1;
    for (;;) {
        if (hear(&kind, &cmd, &got, &r, &len)) return -1;
        if (kind == K_REPLY && got == id) break;
        free(r);
    }
    const int e = len ? r[0] : -1;
    free(r);
    if (!e) return 0;
    printf("[rpcn] sign-in refused: %s\n", e == 6 ? "this account is still signed in elsewhere" : e == 7 ? "no such name" : e == 8 ? "wrong password" :
           e == 9 ? "the code from the letter is missing or wrong" : "the server gave no reason");
    return e == 6 ? -1 : -2;
}
static void answer(const uint8_t* b, uint32_t len)
{
    pthread_mutex_lock(&s_mu);
    s_ticket_len = 0;
    if (len >= 5 && !b[0]) {
        const uint32_t n = (uint32_t)get(b + 1, 4);
        if (n && n <= len - 5 && n <= TICKET_MAX) { memcpy(s_ticket, b + 5, n); s_ticket_len = n; }
    }
    s_answer = (int)s_ticket_len; s_ask.want = s_ask.sent = 0;
    pthread_mutex_unlock(&s_mu);
    printf("[rpcn] ticket: %u bytes\n", s_ticket_len);
}
/* until the connection ends */
static void serve(void)
{
    for (;;) {
        struct pollfd p[2] = { { c_fd, POLLIN, 0 }, { s_wake[0], POLLIN, 0 } };
        if (!T.SSL_pending(c_ssl) && poll(p, 2, 5000) < 0 && errno != EINTR) return;
        char junk[16]; while (read(s_wake[0], junk, sizeof junk) > 0) {}
        pthread_mutex_lock(&s_mu);
        uint8_t* q = NULL; uint32_t qn = 0;
        if (s_ask.want && !s_ask.sent && (q = malloc(sizeof s_ask.service + 4 + sizeof s_ask.cookie))) {
            qn = (uint32_t)strlen(s_ask.service) + 1;
            memcpy(q, s_ask.service, qn); put(q + qn, s_ask.len, 4); memcpy(q + qn + 4, s_ask.cookie, s_ask.len); qn += 4 + s_ask.len;
            s_ask.sent = 1;
        }
        pthread_mutex_unlock(&s_mu);
        if (q) { const int bad = say(CMD_TICKET, q, qn, &s_ask.id); free(q); if (bad) return; }
        while (T.SSL_pending(c_ssl) || (poll(p, 1, 0) == 1 && p[0].revents)) {
            int kind, cmd; uint64_t id; uint8_t* b; uint32_t n;
            if (hear(&kind, &cmd, &id, &b, &n)) return;
            if (kind == K_REPLY && cmd == CMD_TICKET && s_ask.sent && id == s_ask.id) answer(b, n);
            free(b);
        }
    }
}
static void* worker(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "rpcn");
    sigset_t s; sigemptyset(&s); sigaddset(&s, SIGPIPE); pthread_sigmask(SIG_BLOCK, &s, NULL);   /* the library writes to a socket that may be gone */
    unsigned pause_s = 5;
    int give_up = 0;
    if (tls_load()) { printf("[rpcn] no OpenSSL library: playing without a sign-in\n"); give_up = 1; }
    while (!give_up) {
        int r = reach();
        if (!r) r = sign_in();
        if (!r) {
            printf("[rpcn] signed in as \"%s\"\n", s_npid);
            __atomic_store_n(&s_online, 1, __ATOMIC_RELEASE);
            pause_s = 5;
            serve();
            __atomic_store_n(&s_online, 0, __ATOMIC_RELEASE);
            printf("[rpcn] connection lost\n");
        }
        hang_up();
        pthread_mutex_lock(&s_mu);
        if (s_ask.want) { s_ask.want = s_ask.sent = 0; s_ticket_len = 0; s_answer = 0; }     /* no title waits forever */
        pthread_mutex_unlock(&s_mu);
        if (r == -2) break;
        sleep(pause_s);
        if (pause_s < 60) pause_s *= 2;
    }
    return NULL;
}
void np_rpcn_start(void)
{
    if (!np_rpcn_configured()) return;
    pthread_mutex_lock(&s_mu);
    const int first = !s_started; s_started = 1;
    pthread_mutex_unlock(&s_mu);
    if (!first) return;
    pthread_t t;
    if (pipe2(s_wake, O_NONBLOCK | O_CLOEXEC) || pthread_create(&t, NULL, worker, NULL)) { fprintf(stderr, "[rpcn] could not start\n"); return; }
    pthread_detach(t);
}
int np_rpcn_request_ticket(const char* service, const void* cookie, uint32_t n)
{
    if (!np_rpcn_online() || n > sizeof s_ask.cookie || strlen(service) >= sizeof s_ask.service) return -1;
    pthread_mutex_lock(&s_mu);
    const int free_ = !s_ask.want;
    if (free_) {
        strcpy(s_ask.service, service); s_ask.len = n; if (n) memcpy(s_ask.cookie, cookie, n);
        s_ask.want = 1; s_ask.sent = 0; s_answer = -1;
    }
    pthread_mutex_unlock(&s_mu);
    if (free_ && write(s_wake[1], "t", 1) < 0) { /* full: it is awake already */ }
    return 0;                                    /* one is on its way: that answer serves both */
}
uint32_t np_rpcn_ticket(void* out, uint32_t cap)
{
    pthread_mutex_lock(&s_mu);
    const uint32_t n = s_ticket_len;
    if (out && n && cap >= n) memcpy(out, s_ticket, n);
    pthread_mutex_unlock(&s_mu);
    return n;
}
uint32_t np_rpcn_ticket_param(int want, void* out, uint32_t cap)
{
    uint32_t r = 0;
    pthread_mutex_lock(&s_mu);
    #define BE16(p) ((uint32_t)(p)[0] << 8 | (p)[1])
    /* version, size, then the player's blob: nodes of u16 type, u16 length, value, in the order of the parameters */
    if (s_ticket_len >= 12 && BE16(s_ticket + 8) == 0x3000) {
        uint32_t at = 12, end = 12 + BE16(s_ticket + 10);
        if (end > s_ticket_len) end = s_ticket_len;
        if (want >= 10) { if (cap >= 8) { memset(out, 0, 8); r = 8; } }      /* status duration, date of birth: not told */
        else for (int i = 0; at + 4 <= end; i++) {
            const uint32_t n = BE16(s_ticket + at + 2);
            if (at + 4 + n > end) break;
            if (i == want) { if (n <= cap) { memcpy(out, s_ticket + at + 4, n); r = n; } break; }
            at += 4 + n;
        }
    }
    #undef BE16
    pthread_mutex_unlock(&s_mu);
    return r;
}
void np_rpcn_handlers(void (*on_state)(int), void (*on_ticket)(uint32_t)) { s_on_state = on_state; s_on_ticket = on_ticket; }
void np_rpcn_pump(void)
{
    if (!s_started) return;
    const int on = np_rpcn_online();
    if (on != s_told && (on || s_told == 1)) { s_told = on; if (s_on_state) s_on_state(on); }
    pthread_mutex_lock(&s_mu);
    const int a = s_answer; s_answer = -1;
    pthread_mutex_unlock(&s_mu);
    if (a >= 0 && s_on_ticket) s_on_ticket((uint32_t)a);
}
#endif

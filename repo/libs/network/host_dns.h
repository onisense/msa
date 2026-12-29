/*
 * host_dns.h - names looked up at a DNS server of the player's choice
 *
 * PS3_NET_DNS=<ip>[:port][,<ip>[:port]] is the console's "DNS settings: manual": community servers answer the
 * title's own host names with their address. Unset: the host's resolver. Set: only these servers are asked.
 */
#ifndef PS3RECOMP_HOST_DNS_H
#define PS3RECOMP_HOST_DNS_H

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    typedef SOCKET ps3_dns_socket;
    #define PS3_DNS_BAD   INVALID_SOCKET
    #define ps3_dns_close closesocket
#else
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <sys/select.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    typedef int ps3_dns_socket;
    #define PS3_DNS_BAD   (-1)
    #define ps3_dns_close close
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The question for a name's A records. Returns its length, 0 for a name DNS cannot hold. */
static inline int ps3_dns_question(const char* host, uint16_t id, uint8_t out[300])
{
    size_t n = strlen(host);
    if (n && host[n - 1] == '.') n--;
    if (!n || n > 253) return 0;
    memset(out, 0, 12);
    out[0] = (uint8_t)(id >> 8); out[1] = (uint8_t)id; out[2] = 1; out[5] = 1;   /* recursion wanted, one question */
    int at = 12;
    for (size_t i = 0; i < n;) {
        size_t e = i;
        while (e < n && host[e] != '.') e++;
        if (e == i || e - i > 63) return 0;
        out[at++] = (uint8_t)(e - i);
        memcpy(out + at, host + i, e - i); at += (int)(e - i);
        i = e + 1;
    }
    out[at++] = 0; out[at++] = 0; out[at++] = 1; out[at++] = 0; out[at++] = 1;   /* A, IN */
    return at;
}

/* Past a name at `at`, -1 when it runs out of the packet. */
static inline int ps3_dns_skip(const uint8_t* p, int len, int at)
{
    while (at < len) {
        uint8_t c = p[at];
        if (c >= 0xC0) return at + 2 <= len ? at + 2 : -1;
        if (c > 63) return -1;
        at += 1 + c;
        if (!c) return at <= len ? at : -1;
    }
    return -1;
}

/* 1 = address found, 0 = the server knows no address, -1 = not an answer to this question. */
static inline int ps3_dns_answer(const uint8_t* p, int len, const uint8_t* q, int qlen, uint8_t ip[4])
{
    if (len < qlen || memcmp(p, q, 2) || !(p[2] & 0x80) || p[4] || p[5] != 1 || memcmp(p + 12, q + 12, (size_t)(qlen - 12))) return -1;
    if (p[3] & 0x0F) return 0;
    int at = qlen;
    for (int left = p[6] << 8 | p[7]; left > 0; left--) {
        at = ps3_dns_skip(p, len, at);
        if (at < 0 || at + 10 > len) return 0;
        int type = p[at] << 8 | p[at + 1], cls = p[at + 2] << 8 | p[at + 3], size = p[at + 8] << 8 | p[at + 9];
        at += 10;
        if (at + size > len) return 0;
        if (type == 1 && cls == 1 && size == 4) { memcpy(ip, p + at, 4); return 1; }
        at += size;
    }
    return 0;
}

static inline int ps3_dns_ask(const struct sockaddr_in* server, const char* host, uint8_t ip[4])
{
    static uint32_t seed;
    uint8_t q[300], a[1500];
    ps3_dns_socket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == PS3_DNS_BAD) return -1;
    int got = -1;
    if (connect(s, (const struct sockaddr*)server, sizeof *server) == 0)       /* packets from others are dropped */
        for (int turn = 0; turn < 2 && got < 0; turn++) {
            if (!seed) seed = (uint32_t)time(NULL) ^ (uint32_t)(uintptr_t)&seed;
            seed = seed * 1664525u + 1013904223u;
            int n = ps3_dns_question(host, (uint16_t)(seed >> 16), q);
            if (!n) { got = 0; break; }
            if (send(s, (const char*)q, n, 0) != n) continue;
            time_t end = time(NULL) + 3;
            while (got < 0 && time(NULL) < end) {
                fd_set r; FD_ZERO(&r); FD_SET(s, &r);
                struct timeval wait = { 1, 500000 };
                if (select((int)s + 1, &r, NULL, NULL, &wait) <= 0) break;
                int len = (int)recv(s, (char*)a, sizeof a, 0);
                if (len <= 0) break;
                got = ps3_dns_answer(a, len, q, n, ip);
            }
        }
    ps3_dns_close(s);
    return got;
}

/* The n-th server of PS3_NET_DNS. 0 = there is none. */
static inline int ps3_dns_server(int n, struct sockaddr_in* server)
{
    const char* list = getenv("PS3_NET_DNS");
    while (list && *list) {
        char one[32];
        size_t len = strcspn(list, ",");
        snprintf(one, sizeof one, "%.*s", (int)(len < 31 ? len : 31), list);
        list += len + (list[len] == ',');
        memset(server, 0, sizeof *server);
        server->sin_family = AF_INET; server->sin_port = htons(53);
        char* colon = strchr(one, ':');
        if (colon) { *colon = 0; server->sin_port = htons((uint16_t)atoi(colon + 1)); }
        if (inet_pton(AF_INET, one, &server->sin_addr) != 1) continue;     /* not an address: skipped */
        if (n-- == 0) return 1;
    }
    return 0;
}

/* A title that brings its own resolver asks port 53 of the address cellNetCtl gave it. Going out (out = 1) that
 * becomes the port in PS3_NET_DNS, coming in it becomes 53 again. */
static inline void ps3_dns_port(struct sockaddr_in* a, int out)
{
    struct sockaddr_in server;
    for (int i = 0; ps3_dns_server(i, &server); i++)
        if (server.sin_addr.s_addr == a->sin_addr.s_addr && a->sin_port == (out ? htons(53) : server.sin_port)) {
            a->sin_port = out ? server.sin_port : htons(53);
            return;
        }
}

/* This machine's address on the way to that server, as text. Nothing is sent. 0 = no way there. */
static inline int ps3_dns_own_ip(char* buf, size_t len)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    if (!ps3_dns_server(0, &a)) return 0;
    ps3_dns_socket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == PS3_DNS_BAD) return 0;
    int ok = connect(s, (struct sockaddr*)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr*)&a, &al) == 0
             && inet_ntop(AF_INET, &a.sin_addr, buf, (socklen_t)len) != NULL;
    ps3_dns_close(s);
    return ok;
}

/* What to give getaddrinfo for `host`: the name itself, its address as text (in buf) when PS3_NET_DNS answers,
 * NULL when those servers do not know it. */
static inline const char* ps3_dns_host(const char* host, char buf[16])
{
    struct sockaddr_in server;
    struct in_addr number;
    if (!host || inet_pton(AF_INET, host, &number) == 1 || !ps3_dns_server(0, &server)) return host;
    for (int i = 0; ps3_dns_server(i, &server); i++) {
        char one[16] = "";
        uint8_t ip[4];
        inet_ntop(AF_INET, &server.sin_addr, one, sizeof one);
        int got = ps3_dns_ask(&server, host, ip);
        if (got > 0) {
            snprintf(buf, 16, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
            printf("[dns] %s says %s is %s\n", one, host, buf);
            return buf;
        }
        printf("[dns] %s %s %s\n", one, got ? "does not answer about" : "does not know", host);
        if (!got) return NULL;
    }
    return NULL;
}
#endif

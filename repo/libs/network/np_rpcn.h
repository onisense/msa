/*
 * Sign-in to an RPCN server (the network RPCS3 players use), for titles whose own servers only want an NP ticket.
 *
 *   PS3_NET_ONLINE=1
 *   PS3_RPCN=<file>    lines host=<name[:port]>, npid=<online ID>, password=<as RPCN stores it>, token=<from the letter>
 *
 * The file keeps the password out of the environment and the command line. What is sent as the password is never the
 * player's own words: the launcher derives it the way RPCS3 does. Nothing of it is ever printed.
 *
 * One thread of its own connects, signs in and fetches tickets; np_rpcn_pump(), on the title's polling thread, reports.
 * Rooms, scores and friends of RPCN are not here.
 */
#ifndef PS3RECOMP_NP_RPCN_H
#define PS3RECOMP_NP_RPCN_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int  np_rpcn_configured(void);
int  np_rpcn_online(void);                       /* signed in */
const char* np_rpcn_name(void);                  /* the account's online ID, or NULL */
void np_rpcn_start(void);                        /* sign in, in the background; again is harmless */
/* Ask for a ticket. 0: asked; the answer comes to on_ticket. */
int  np_rpcn_request_ticket(const char* service, const void* cookie, uint32_t cookie_len);
uint32_t np_rpcn_ticket(void* out, uint32_t cap);   /* its size; copied only if it fits */
/* One value of the ticket (SCE_NP_TICKET_PARAM_*), as the title reads it: big-endian. Its size, or 0. */
uint32_t np_rpcn_ticket_param(int id, void* out, uint32_t cap);
void np_rpcn_handlers(void (*on_state)(int online), void (*on_ticket)(uint32_t size));     /* size 0: no ticket */
void np_rpcn_pump(void);
#ifdef __cplusplus
}
#endif
#endif

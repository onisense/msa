/* ps3recomp - AC-3 for cellAdec. ac3_open() is NULL without libavcodec: cellAdec then hands out silence, as before. */
#ifndef PS3RECOMP_ADEC_AC3_H
#define PS3RECOMP_ADEC_AC3_H
#include "ps3emu/ps3types.h"
#define AC3_SAMPLES  1536u      /* of every AC-3 frame */
#define AC3_CHANNELS 6u         /* always handed out in cellAdec's numbering: L C R Ls Rs LFE */
typedef struct Ac3Dec Ac3Dec;
Ac3Dec* ac3_open(void);
void    ac3_close(Ac3Dec* d);
void    ac3_reset(Ac3Dec* d);
/* One AU. Which channels it had, a bit each; 0: it did not decode, silence. */
int     ac3_decode(Ac3Dec* d, const u8* au, u32 size, float out[AC3_CHANNELS][AC3_SAMPLES]);
#endif

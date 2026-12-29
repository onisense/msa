/*
 * ps3recomp - AC-3 for cellAdec, through the host's libavcodec (see adec_ac3.h)
 */
#include "adec_ac3.h"
#include "ffmpeg_runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PS3RECOMP_FFMPEG_RUNTIME

struct Ac3Dec { const PS3FFmpeg* ff; AVCodecContext* ctx; AVPacket* pkt; AVFrame* frame; u8* buf; u32 cap; };

Ac3Dec* ac3_open(void)
{
    const PS3FFmpeg* ff = ps3_ffmpeg_get();
    const AVCodec* codec = ff ? ff->avcodec_find_decoder(AV_CODEC_ID_AC3) : NULL;
    if (!codec) return NULL;
    Ac3Dec* d = (Ac3Dec*)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->ff = ff;
    d->ctx = ff->avcodec_alloc_context3(codec);
    d->pkt = ff->av_packet_alloc();
    d->frame = ff->av_frame_alloc();
    if (!d->ctx || !d->pkt || !d->frame || ff->avcodec_open2(d->ctx, codec, NULL) < 0) { ac3_close(d); return NULL; }
    return d;
}

void ac3_close(Ac3Dec* d)
{
    if (!d) return;
    if (d->ctx) d->ff->avcodec_free_context(&d->ctx);
    if (d->pkt) d->ff->av_packet_free(&d->pkt);
    if (d->frame) d->ff->av_frame_free(&d->frame);
    free(d->buf);
    free(d);
}

void ac3_reset(Ac3Dec* d) { if (d) d->ff->avcodec_flush_buffers(d->ctx); }

int ac3_decode(Ac3Dec* d, const u8* au, u32 size, float out[AC3_CHANNELS][AC3_SAMPLES])
{
    if (size + AV_INPUT_BUFFER_PADDING_SIZE > d->cap) {
        u8* nb = (u8*)realloc(d->buf, size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!nb) return 0;
        d->buf = nb;
        d->cap = size + AV_INPUT_BUFFER_PADDING_SIZE;
    }
    memcpy(d->buf, au, size);
    memset(d->buf + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    d->pkt->data = d->buf;
    d->pkt->size = (int)size;
    int r = size ? d->ff->avcodec_send_packet(d->ctx, d->pkt) : -1;
    d->pkt->data = NULL;
    d->pkt->size = 0;
    memset(out, 0, sizeof(float) * AC3_CHANNELS * AC3_SAMPLES);
    if (r < 0 || d->ff->avcodec_receive_frame(d->ctx, d->frame) < 0) return 0;
    AVFrame* f = d->frame;
    const int n = f->ch_layout.nb_channels;
    int given = 0;
    if (f->format == AV_SAMPLE_FMT_FLTP && f->nb_samples == (int)AC3_SAMPLES) {
        /* libavcodec's planes, in the order of the layout's bits */
        static const u64 bit[AC3_CHANNELS] = { AV_CH_FRONT_LEFT, AV_CH_FRONT_CENTER, AV_CH_FRONT_RIGHT, AV_CH_SIDE_LEFT | AV_CH_BACK_LEFT,
                                               AV_CH_SIDE_RIGHT | AV_CH_BACK_RIGHT, AV_CH_LOW_FREQUENCY };
        const u64 mask = f->ch_layout.order == AV_CHANNEL_ORDER_NATIVE ? f->ch_layout.u.mask : n == 1 ? AV_CH_FRONT_CENTER : AV_CH_LAYOUT_STEREO;
        for (int c = 0; c < (int)AC3_CHANNELS; c++) {
            const u64 b = mask & bit[c];
            if (!b) continue;
            const int plane = __builtin_popcountll(mask & ((b & -b) - 1));
            if (plane < n) { memcpy(out[c], f->extended_data[plane], sizeof(float) * AC3_SAMPLES); given |= 1 << c; }
        }
    }
    d->ff->av_frame_unref(f);
    return given;
}

#else
Ac3Dec* ac3_open(void) { return NULL; }
void ac3_close(Ac3Dec* d) { (void)d; }
void ac3_reset(Ac3Dec* d) { (void)d; }
int  ac3_decode(Ac3Dec* d, const u8* au, u32 size, float out[AC3_CHANNELS][AC3_SAMPLES]) { (void)d; (void)au; (void)size; (void)out; return 0; }
#endif

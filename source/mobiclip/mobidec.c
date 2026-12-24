// The player's side of the Clownsec MobiClip decoder (mobiclip.c): its standalone entry points behind a small API.
#include "mobicompat.h"
#include "mobidec.h"

int    mobi_init(AVCodecContext* avctx);
int    mobi_decode(AVCodecContext* avctx, AVFrame* frame, int* got, AVPacket* pkt);
void   mobi_flush(AVCodecContext* avctx);
int    mobi_close(AVCodecContext* avctx);
size_t mobi_ctx_size(void);

struct MobiDec {
    AVCodecContext ctx;
    AVFrame* out;
};

MobiDec* mobidec_open(int w, int h) {
    MobiDec* d = (MobiDec*)calloc(1, sizeof(MobiDec));
    if (!d) return NULL;
    d->ctx.width = w;
    d->ctx.height = h;
    d->ctx.priv_data = calloc(1, mobi_ctx_size());
    d->out = av_frame_alloc();
    if (!d->ctx.priv_data || !d->out || mobi_init(&d->ctx) < 0) {
        mobidec_close(d);
        return NULL;
    }
    return d;
}

int mobidec_decode(MobiDec* d, const uint8_t* data, int size, MobiPicture* out) {
    AVPacket pkt = {(uint8_t*)data, size};
    int got = 0;
    int r = mobi_decode(&d->ctx, d->out, &got, &pkt);
    if (r < 0) return r;
    if (!got) return 0;
    for (int i = 0; i < 3; i++) {
        out->data[i] = d->out->data[i];
        out->linesize[i] = d->out->linesize[i];
    }
    return 1;
}

void mobidec_flush(MobiDec* d) {
    if (d) mobi_flush(&d->ctx);
}

void mobidec_close(MobiDec* d) {
    if (!d) return;
    if (d->ctx.priv_data) {
        mobi_close(&d->ctx);
        free(d->ctx.priv_data);
    }
    if (d->out) av_frame_free(&d->out);
    free(d);
}

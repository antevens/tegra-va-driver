/*
 * av1_cdf_age: make an AV1 stream in which one frame loads its entropy
 * context (CDFs, via primary_ref_frame) from a reference written N shown
 * frames earlier.
 *
 * NVDEC on Jetson Orin (L4T r36.x) fails such a frame when N >= 49: the
 * hardware reports an MB syntax error (decode_error=2, ErrorStatus 0xd) and
 * every following frame repeats the last good picture until the next
 * keyframe. Late-2026 YouTube AV1 encodes hit this, because each GOP's
 * alt-ref inherits the previous alt-ref's context about 50 frames back.
 *
 *   av1_cdf_age WIDTH HEIGHT AGE TAIL in.yuv out.ivf
 *
 * Reads I420 frames from in.yuv (needs AGE + TAIL + 1 frames). Layout:
 *   frame 0              keyframe (writes every slot, GOLDEN = slot 3)
 *   frames 1 .. AGE-1    reference LAST only, refresh slot 0
 *   frame AGE            references GOLDEN only, so libaom sets
 *                        primary_ref_frame = GOLDEN: CDFs from frame 0,
 *                        AGE shown frames earlier. Refreshes slot 0.
 *   TAIL frames          LAST only again (these show the freeze)
 *
 * Build against libaom >= 3.0 (realtime encoder):
 *   cc -O2 -o av1_cdf_age av1_cdf_age.c -I<aom-src> -L<aom-build> -laom -lm -lpthread
 */
#include <aom/aom_encoder.h>
#include <aom/aomcx.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void die(const char *what, aom_codec_ctx_t *c) {
    fprintf(stderr, "av1_cdf_age: %s%s%s\n", what, c ? ": " : "", c ? aom_codec_error_detail(c) ? aom_codec_error_detail(c) : aom_codec_error(c) : "");
    exit(1);
}

static void put32(FILE *f, uint32_t v) { fputc(v, f); fputc(v >> 8, f); fputc(v >> 16, f); fputc(v >> 24, f); }
static void put16(FILE *f, uint16_t v) { fputc(v, f); fputc(v >> 8, f); }

int main(int argc, char **argv) {
    if (argc != 7) {
        fprintf(stderr, "usage: av1_cdf_age WIDTH HEIGHT AGE TAIL in.yuv out.ivf\n");
        return 2;
    }
    const int w = atoi(argv[1]), h = atoi(argv[2]), age = atoi(argv[3]), tail = atoi(argv[4]);
    if (w <= 0 || h <= 0 || age < 2 || tail < 0) die("bad arguments", NULL);
    FILE *in = fopen(argv[5], "rb"), *out = fopen(argv[6], "wb");
    if (!in || !out) die("cannot open input/output", NULL);

    aom_codec_iface_t *iface = aom_codec_av1_cx();
    aom_codec_enc_cfg_t cfg;
    if (aom_codec_enc_config_default(iface, &cfg, AOM_USAGE_REALTIME)) die("config", NULL);
    cfg.g_w = w;
    cfg.g_h = h;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 30;
    cfg.rc_end_usage = AOM_CBR;
    cfg.rc_target_bitrate = (unsigned)((uint64_t)w * h * 30 / 10000);  /* ~0.1 bit/pixel */
    cfg.g_lag_in_frames = 0;
    cfg.g_error_resilient = 0;
    cfg.kf_mode = AOM_KF_DISABLED;
    cfg.g_threads = 4;
    aom_codec_ctx_t enc;
    if (aom_codec_enc_init(&enc, iface, &cfg, 0)) die("encoder init", &enc);
    aom_codec_control(&enc, AOME_SET_CPUUSED, 8);
    aom_codec_control(&enc, AV1E_SET_ENABLE_ORDER_HINT, 1);

    aom_image_t img;
    if (!aom_img_alloc(&img, AOM_IMG_FMT_I420, w, h, 1)) die("image alloc", NULL);

    /* IVF header; frame count patched at the end. */
    fwrite("DKIF", 1, 4, out);
    put16(out, 0); put16(out, 32);
    fwrite("AV01", 1, 4, out);
    put16(out, w); put16(out, h);
    put32(out, 30); put32(out, 1); put32(out, 0); put32(out, 0);

    const int total = age + 1 + tail;
    const size_t ysz = (size_t)w * h, csz = (size_t)((w + 1) / 2) * ((h + 1) / 2);
    int written = 0;
    for (int i = 0; i < total; i++) {
        if (fread(img.planes[0], 1, ysz, in) != ysz ||   /* stride == w for align 1 */
            fread(img.planes[1], 1, csz, in) != csz ||
            fread(img.planes[2], 1, csz, in) != csz)
            die("input ended early (need AGE + TAIL + 1 frames)", NULL);

        aom_svc_ref_frame_config_t rf;
        memset(&rf, 0, sizeof(rf));
        /* LAST->slot 0, LAST2..LAST3->0, GOLDEN->slot 3, BWD/ALT2/ALT->0 */
        for (int r = 0; r < 7; r++) rf.ref_idx[r] = 0;
        rf.ref_idx[3] = 3;  /* GOLDEN_FRAME - LAST_FRAME = 3 */
        aom_enc_frame_flags_t flags = 0;
        if (i == 0) {
            flags = AOM_EFLAG_FORCE_KF;
        } else if (i == age) {
            rf.reference[3] = 1;   /* GOLDEN only -> primary_ref_frame = GOLDEN */
            rf.refresh[0] = 1;
        } else {
            rf.reference[0] = 1;   /* LAST only */
            rf.refresh[0] = 1;
        }
        if (i > 0 && aom_codec_control(&enc, AV1E_SET_SVC_REF_FRAME_CONFIG, &rf)) die("ref config", &enc);
        if (aom_codec_encode(&enc, &img, i, 1, flags)) die("encode", &enc);
        const aom_codec_cx_pkt_t *pkt;
        aom_codec_iter_t it = NULL;
        while ((pkt = aom_codec_get_cx_data(&enc, &it))) {
            if (pkt->kind != AOM_CODEC_CX_FRAME_PKT) continue;
            put32(out, (uint32_t)pkt->data.frame.sz);
            put32(out, (uint32_t)pkt->data.frame.pts); put32(out, 0);
            fwrite(pkt->data.frame.buf, 1, pkt->data.frame.sz, out);
            written++;
        }
    }
    if (aom_codec_encode(&enc, NULL, 0, 1, 0)) die("flush", &enc);
    fseek(out, 24, SEEK_SET);
    put32(out, written);
    fclose(out);
    aom_img_free(&img);
    aom_codec_destroy(&enc);
    return 0;
}

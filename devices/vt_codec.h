#ifndef HENGEVM_VT_CODEC_H
#define HENGEVM_VT_CODEC_H

#include <stdint.h>

/* The host's own video decoder, as devices/virtio_vt.c uses it (android/host/vt_android.c: MediaCodec). */
typedef struct HvVtCodec HvVtCodec;

typedef struct HvVtPicture { /* 8-bit 4:2:0, chroma as CbCr pairs, or as two planes when v is set */
    const uint8_t *y, *uv, *v;
    uint32_t width, height, y_row, uv_row;
} HvVtPicture;

/* A finished frame: `pic` is NULL if there is none (error, or dropped). On the codec's own thread; pic is good until it returns. */
typedef void (*HvVtOutput)(void *ctx, int64_t key, const HvVtPicture *pic);

/* Whether the phone has a hardware decoder for this kind of video ('avc1', 'hvc1', 'vp09', 'av01'). */
int hv_vt_codec_supported(uint32_t fourcc);
/* config: the avcC, hvcC, vpcC or av1C record. NULL if the phone will not take it. */
HvVtCodec *hv_vt_codec_open(uint32_t fourcc, const uint8_t *config, uint32_t len, uint32_t width, uint32_t height, HvVtOutput out, void *ctx);
/* Whether the video says its levels are 0-255 (and not 16-235). */
int hv_vt_codec_full_range(const HvVtCodec *c);
/* One frame as the container has it (H.264 and HEVC: each NAL after its length). It may wait for room. 0 if the decoder took it. */
int hv_vt_codec_decode(HvVtCodec *c, int64_t key, const uint8_t *data, uint32_t len);
/* No output callback runs any more once this returns. */
void hv_vt_codec_close(HvVtCodec *c);

#endif

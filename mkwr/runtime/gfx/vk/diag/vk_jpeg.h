// A small baseline JPEG encoder for MKW_VIDEO (vk_video.c): 8-bit RGBA or BGRA in, YCbCr 4:2:0 out, the standard
// (Annex K) quantisation and Huffman tables. Ours (D-079), no dependencies: tests/vk_jpeg/ checks it against ffmpeg.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct JpegEnc {
    float fdtbl[2][64];      // 1 / (quantiser x AAN scale), natural order: luma, chroma
    uint8_t qzz[2][64];      // the quantisers in zigzag order (the DQT segment)
} JpegEnc;

void jpeg_init(JpegEnc *e, int quality);   // quality 1..100 (IJG scaling)
// w x h pixels of 4 bytes, rows stride bytes apart; bgra: byte 0 is blue. Writes at most cap bytes to out; returns the
// size, 0 when cap was too small (w * h * 2 + 8192 is always enough at quality <= 95).
size_t jpeg_encode(const JpegEnc *e, const uint8_t *px, int w, int h, size_t stride, int bgra, uint8_t *out, size_t cap);

// tests/vk_jpeg: vk_jpeg.c (MKW_VIDEO's encoder) on a raw RGBA picture: writes out.jpg, prints the time per frame.
//   jpeg_test in.rgba W H quality out.jpg [bgra]
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "vk_jpeg.h"

int main(int argc, char **argv) {
    if (argc < 6) return 2;
    int w = atoi(argv[2]), h = atoi(argv[3]), q = atoi(argv[4]), bgra = argc > 6;
    size_t n = (size_t)w * h * 4, cap = (size_t)w * h * 2 + 8192;
    uint8_t *px = malloc(n), *out = malloc(cap);
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(px, 1, n, f) != n) return 3;
    fclose(f);
    JpegEnc e;
    jpeg_init(&e, q);
    size_t sz = 0;
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 20; i++) sz = jpeg_encode(&e, px, w, h, 4ull * w, bgra, out, cap);
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("%dx%d q%d: %zu bytes, %.2f ms\n", w, h, q, sz, ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / 20);
    if (!sz) return 4;
    f = fopen(argv[5], "wb");
    fwrite(out, 1, sz, f);
    fclose(f);
    return 0;
}

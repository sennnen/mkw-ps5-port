/* The Apple GPU's own ASTC decoding, as the reference for nvtex_decode_astc: upload ASTC
 * blocks to a Metal texture, sample every texel (nearest, at texel centres) in a compute
 * kernel, read back RGBA float. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *kernel_src =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void fetch(texture2d<float, access::sample> t [[texture(0)]], device float4 *o [[buffer(0)]],\n"
    "                  constant uint2 &sz [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "    if (g.x >= sz.x || g.y >= sz.y) return;\n"
    "    constexpr sampler s(coord::pixel, filter::nearest, address::clamp_to_edge);\n"
    "    o[g.y * sz.x + g.x] = t.sample(s, float2(g) + 0.5);\n"
    "}\n";

static MTLPixelFormat astc_format(uint32_t bw, uint32_t bh, int srgb) {
#define F(w, h) if (bw == w && bh == h) return srgb ? MTLPixelFormatASTC_##w##x##h##_sRGB : MTLPixelFormatASTC_##w##x##h##_LDR;
    F(4, 4) F(5, 4) F(5, 5) F(6, 5) F(6, 6) F(8, 5) F(8, 6) F(8, 8) F(10, 5) F(10, 6) F(10, 8) F(10, 10) F(12, 10) F(12, 12)
#undef F
    return MTLPixelFormatInvalid;
}

int metal_astc_decode(const uint8_t *blocks, uint32_t w, uint32_t h, uint32_t bw, uint32_t bh, int srgb, float *rgba,
                      char *err, size_t errsz) {
    @autoreleasepool {
        static id<MTLDevice> dev;
        static id<MTLComputePipelineState> pipe;
        static id<MTLCommandQueue> queue;
        if (!dev) {
            dev = MTLCreateSystemDefaultDevice();
            if (!dev) { snprintf(err, errsz, "no Metal device"); return -1; }
            NSError *e = nil;
            id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kernel_src] options:nil error:&e];
            if (!lib) { snprintf(err, errsz, "%s", e.localizedDescription.UTF8String); return -1; }
            pipe = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fetch"] error:&e];
            if (!pipe) { snprintf(err, errsz, "%s", e.localizedDescription.UTF8String); return -1; }
            queue = [dev newCommandQueue];
        }
        MTLPixelFormat pf = astc_format(bw, bh, srgb);
        if (pf == MTLPixelFormatInvalid) { snprintf(err, errsz, "no ASTC %ux%u format", bw, bh); return -1; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) { snprintf(err, errsz, "texture creation failed (%ux%u)", w, h); return -1; }
        uint32_t nx = (w + bw - 1) / bw;
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:blocks bytesPerRow:nx * 16];
        size_t n = (size_t)w * h * 16;
        id<MTLBuffer> out = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
        uint32_t sz[2] = {w, h};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pipe];
        [enc setTexture:tex atIndex:0];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc setBytes:sz length:sizeof sz atIndex:1];
        [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.error) { snprintf(err, errsz, "%s", cb.error.localizedDescription.UTF8String); return -1; }
        memcpy(rgba, out.contents, n);
    }
    return 0;
}

#pragma once
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#include <emberwave.h>
#include <errno.h>
#include "capture.h"

static inline EmberwaveContext *pyroContext(void) {
    EmberwaveContextOptions options = {sizeof options, EMBERWAVE_BACKEND_METAL, 0};
    EmberwaveContext *context = NULL;
    if (emberwave_context_create(&options, &context)) return NULL;
    return context;
}

static inline EmberwaveEncoder *pyroEncoder(EmberwaveContext *context, unsigned width, unsigned height) {
    if (!context || ((width | height) & 1)) return NULL;
    EmberwaveSignalling color = {sizeof color, EMBERWAVE_MATRIX_BT709, EMBERWAVE_RANGE_LIMITED,
        EMBERWAVE_SITING_LEFT, EMBERWAVE_PRIMARIES_SRGB, EMBERWAVE_TRANSFER_SRGB};
    EmberwaveEncoder *encoder = NULL;
    if (emberwave_encoder_create(context, width, height, EMBERWAVE_CHROMA_420, &color, &encoder)) return NULL;
    return encoder;
}

static inline size_t pyroBudget(uint64_t bitrate, unsigned fps) {
    if (!fps) return 0;
    uint64_t bytes = bitrate / fps / 8;
    return bytes && bytes <= 65535u * 1000u ? bytes : 0;
}

static inline CVMetalTextureCacheRef pyroCache(EmberwaveContext *context) {
    id<MTLDevice> device = (__bridge id<MTLDevice>)emberwave_context_metal_device(context);
    NSDictionary *usage = @{(__bridge NSString *)kCVMetalTextureUsage:@(MTLTextureUsageShaderRead)};
    CVMetalTextureCacheRef cache = NULL;
    if (!device || CVMetalTextureCacheCreate(NULL, NULL, device, (__bridge CFDictionaryRef)usage, &cache)) return NULL;
    return cache;
}

static inline int pyroEncode(EmberwaveEncoder *encoder, CVMetalTextureCacheRef cache, CVPixelBufferRef image,
    uint8_t *buffer, size_t budget, MIOSWireFrame *wire) {
    if (CVPixelBufferGetWidth(image) != wire->width || CVPixelBufferGetHeight(image) != wire->height ||
        CVPixelBufferGetPlaneCount(image) != 2) return EINVAL;
    CVMetalTextureRef views[2] = {};
    EmberwaveTexture *planes[2] = {};
    int result = EIO;
    for (unsigned i = 0; i < 2; ++i) {
        if (CVMetalTextureCacheCreateTextureFromImage(NULL, cache, image, NULL,
                i ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm, wire->width >> i, wire->height >> i, i, &views[i])) goto done;
        if (emberwave_texture_from_metal_source(encoder, i ? EMBERWAVE_PLANE_CBCR : EMBERWAVE_PLANE_Y,
                (__bridge void *)CVMetalTextureGetTexture(views[i]), &planes[i])) goto done;
    }
    size_t size;
    if (!emberwave_encoder_encode_textures(encoder, planes[0], planes[1], NULL, buffer, budget, &size) && size && size <= budget) {
        wire->bytes = (uint32_t)size;
        wire->keyframe = 1;
        result = 0;
    }
done:
    // The synchronous encode has finished reading both planes before releasing the views.
    for (unsigned i = 0; i < 2; ++i) {
        if (planes[i]) emberwave_texture_destroy(planes[i]);
        if (views[i]) CFRelease(views[i]);
    }
    return result;
}

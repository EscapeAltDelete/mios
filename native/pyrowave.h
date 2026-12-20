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

typedef struct {
    VTPixelTransferSessionRef transfer;
    CVPixelBufferRef output;
} MIOSPyroScale;

static inline void pyroScaleRelease(MIOSPyroScale *scale) {
    if (scale->transfer) {
        VTPixelTransferSessionInvalidate(scale->transfer);
        CFRelease(scale->transfer);
    }
    if (scale->output) CVPixelBufferRelease(scale->output);
    *scale = (MIOSPyroScale){0};
}

// Display writeback can deliver compositor dimensions even when a different
// size was requested. The synchronous encoder finishes before the next reuse.
static inline OSStatus pyroSource(MIOSPyroScale *scale, CVPixelBufferRef *image, unsigned width, unsigned height) {
    if (CVPixelBufferGetPlaneCount(*image) != 2) return kCVReturnInvalidPixelFormat;
    CGRect full = CGRectMake(0, 0, CVPixelBufferGetWidth(*image), CVPixelBufferGetHeight(*image));
    CGRect clean = CVImageBufferGetCleanRect(*image);
    if (width == full.size.width && height == full.size.height && CGRectEqualToRect(clean, full)) return noErr;
    if (!scale->transfer) {
        NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{},
            (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
        OSStatus status = CVPixelBufferCreate(NULL, width, height, MIOS_SOURCE_FORMAT,
            (__bridge CFDictionaryRef)attributes, &scale->output);
        if (!status) status = VTPixelTransferSessionCreate(NULL, &scale->transfer);
        if (!status) status = VTSessionSetProperty(scale->transfer, kVTPixelTransferPropertyKey_ScalingMode,
            kVTScalingMode_CropSourceToCleanAperture);
        if (status) { pyroScaleRelease(scale); return status; }
        fprintf(stderr, "MIOS_INFO PyroWave capture %.0fx%.0f clean %.0fx%.0f to %ux%u\n",
            full.size.width, full.size.height, clean.size.width, clean.size.height, width, height);
    }
    OSStatus status = VTPixelTransferSessionTransferImage(scale->transfer, *image, scale->output);
    if (!status) *image = scale->output;
    return status;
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

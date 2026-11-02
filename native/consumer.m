#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

bool consumeSurface(id<MTLCommandQueue> queue, id<MTLTexture> texture,
                    id<MTLComputePipelineState> pipeline, id<MTLBuffer> rows,
                    id<MTLBuffer> reference, uint64_t *gpuNanoseconds) {
    @autoreleasepool {
        id<MTLCommandBuffer> command = [queue commandBuffer];
        for (unsigned i = 0; i < (reference ? 2u : 1u); ++i) {
            id<MTLComputeCommandEncoder> compute = [command computeCommandEncoder];
            if (!compute) { fprintf(stderr, "GPU consumer allocation failed\n"); return false; }
            [compute setComputePipelineState:pipeline];
            [compute setTexture:texture atIndex:0];
            [compute setBuffer:rows offset:i * texture.height * sizeof(uint32_t) atIndex:0];
            [compute dispatchThreads:MTLSizeMake(texture.height, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(pipeline.threadExecutionWidth, 1, 1)];
            [compute endEncoding];
        }
        if (reference) {
            id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
            if (!blit) { fprintf(stderr, "GPU reference allocation failed\n"); return false; }
            [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(texture.width, texture.height, 1) toBuffer:reference destinationOffset:0
                destinationBytesPerRow:texture.width * 4 destinationBytesPerImage:texture.width * texture.height * 4];
            [blit endEncoding];
        }
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "GPU consumer failed: %s\n", command.error.description.UTF8String);
            return false;
        }
        *gpuNanoseconds = (uint64_t)((command.GPUEndTime - command.GPUStartTime) * 1e9);
        if (reference) {
            const uint32_t *hashes = rows.contents;
            const uint32_t *pixels = reference.contents;
            for (size_t y = 0; y < texture.height; ++y) {
                uint32_t hash = 2166136261u;
                for (size_t x = 0; x < texture.width; ++x) hash = (hash ^ pixels[y * texture.width + x]) * 16777619u;
                if (hashes[y] != hash || hashes[y + texture.height] != hash) {
                    fprintf(stderr, "Direct GPU consumer and native reference differ at row %zu\n", y);
                    return false;
                }
            }
        }
        return true;
    }
}

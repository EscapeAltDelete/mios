#import "../native/capture.h"
#import <VideoToolbox/VideoToolbox.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <errno.h>
#import <signal.h>
#import <stdlib.h>
#import <string.h>
#import <unistd.h>

extern size_t IOSurfaceGetAllocSize(IOSurfaceRef);
extern size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef,size_t);
extern size_t IOSurfaceGetBytesPerElementOfPlane(IOSurfaceRef,size_t);

static bool trialCopy, trialScaled, trialLowLatency, trialPending;
static struct Measurement {
    uint64_t arrival, start, returned, output, queryBefore, queryAfter;
    unsigned credits;
    int before, after;
} measurements[512];

static void describe(CVPixelBufferRef buffer, const char *role) {
    if (!buffer) return;
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(buffer);
    size_t l, r, t, b;
    CVPixelBufferGetExtendedPixels(buffer, &l, &r, &t, &b);
    CVReturn lock = CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    fprintf(stderr, "LAYOUT role=%s w=%zu h=%zu fmt=%u planes=%zu extended=%zu,%zu,%zu,%zu surface_bytes=%zu lock=%d\n",
        role, CVPixelBufferGetWidth(buffer), CVPixelBufferGetHeight(buffer), CVPixelBufferGetPixelFormatType(buffer),
        CVPixelBufferGetPlaneCount(buffer), l,r,t,b,surface ? IOSurfaceGetAllocSize(surface) : 0, lock);
    for (size_t p=0; p<CVPixelBufferGetPlaneCount(buffer) && p<2; ++p) {
        uintptr_t base = lock ? 0 : (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(buffer,p);
        fprintf(stderr, "PLANE role=%s p=%zu w=%zu h=%zu stride=%zu alignment=%zu surface_stride=%zu element_bytes=%zu\n",
            role,p,CVPixelBufferGetWidthOfPlane(buffer,p),CVPixelBufferGetHeightOfPlane(buffer,p),
            CVPixelBufferGetBytesPerRowOfPlane(buffer,p),(size_t)(base & (0-base)),
            surface ? IOSurfaceGetBytesPerRowOfPlane(surface,p) : 0, surface ? IOSurfaceGetBytesPerElementOfPlane(surface,p) : 0);
    }
    if (!lock) CVPixelBufferUnlockBaseAddress(buffer,kCVPixelBufferLock_ReadOnly);
}

static void trialLayout(VTCompressionSessionRef session, CVPixelBufferRef input) {
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
    CFDictionaryRef requirements = NULL;
    OSStatus status = VTSessionCopyProperty(session,kVTCompressionPropertyKey_VideoEncoderPixelBufferAttributes,NULL,&requirements);
    CFDictionaryRef poolAttributes = pool ? CVPixelBufferPoolGetPixelBufferAttributes(pool) : NULL;
    const CFStringRef keys[] = {kCVPixelBufferWidthKey,kCVPixelBufferHeightKey,kCVPixelBufferBytesPerRowAlignmentKey,
        kCVPixelBufferPlaneAlignmentKey,kCVPixelBufferExtendedPixelsLeftKey,kCVPixelBufferExtendedPixelsRightKey,
        kCVPixelBufferExtendedPixelsTopKey,kCVPixelBufferExtendedPixelsBottomKey};
    bool (*compatible)(CVPixelBufferRef, CFDictionaryRef) = dlsym(RTLD_DEFAULT,"CVPixelBufferIsCompatibleWithAttributes");
    fprintf(stderr,"ATTRIBUTES status=%d pool=%u encoder_match=%d pool_match=%d\n",status,(unsigned)(pool!=NULL),
        compatible && requirements ? (int)compatible(input,requirements) : -1,
        compatible && poolAttributes ? (int)compatible(input,poolAttributes) : -1);
    for (unsigned i=0; i<sizeof keys/sizeof *keys; ++i) {
        int32_t values[] = {-1,-1};
        CFDictionaryRef dictionaries[] = {requirements,poolAttributes};
        for (unsigned d=0; d<2; ++d) {
            CFTypeRef value = dictionaries[d] ? CFDictionaryGetValue(dictionaries[d],keys[i]) : NULL;
            if (value && CFGetTypeID(value)==CFNumberGetTypeID()) CFNumberGetValue(value,kCFNumberSInt32Type,&values[d]);
        }
        fprintf(stderr,"ATTRIBUTE key=%u encoder=%d pool=%d\n",i,values[0],values[1]);
    }
    if (requirements) CFRelease(requirements);
    describe(input,"source");
    CVPixelBufferRef preferred = NULL;
    CVReturn allocated = pool ? CVPixelBufferPoolCreatePixelBuffer(NULL,pool,&preferred) : kCVReturnInvalidArgument;
    fprintf(stderr,"POOL_ALLOC status=%d\n",allocated);
    if (preferred) { describe(preferred,"preferred"); CVPixelBufferRelease(preferred); }
}

static CVReturn trialCopyBuffer(VTCompressionSessionRef session, CVPixelBufferRef source, CVPixelBufferRef *out) {
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
    if (!pool) return kCVReturnInvalidArgument;
    CVReturn error = CVPixelBufferPoolCreatePixelBuffer(NULL,pool,out);
    if (error) return error;
    CVPixelBufferRef destination = *out;
    size_t w=CVPixelBufferGetWidth(source),h=CVPixelBufferGetHeight(source);
    if ((w|h)&1 || CVPixelBufferGetPixelFormatType(source)!=CVPixelBufferGetPixelFormatType(destination) ||
        CVPixelBufferGetWidth(destination)!=w || CVPixelBufferGetHeight(destination)!=h ||
        CVPixelBufferGetPlaneCount(source)!=2 || CVPixelBufferGetPlaneCount(destination)!=2) return kCVReturnInvalidArgument;
    for (unsigned p=0;p<2;++p) {
        if (CVPixelBufferGetWidthOfPlane(source,p)!=(w>>p) || CVPixelBufferGetWidthOfPlane(destination,p)!=(w>>p) ||
            CVPixelBufferGetHeightOfPlane(source,p)!=(h>>p) || CVPixelBufferGetHeightOfPlane(destination,p)!=(h>>p) ||
            CVPixelBufferGetBytesPerRowOfPlane(source,p)<w || CVPixelBufferGetBytesPerRowOfPlane(destination,p)<w) return kCVReturnInvalidArgument;
    }
    error=CVPixelBufferLockBaseAddress(source,kCVPixelBufferLock_ReadOnly);
    if (error) return error;
    error=CVPixelBufferLockBaseAddress(destination,0);
    if (!error) {
        for (unsigned p=0;p<2;++p) {
            const uint8_t *src=CVPixelBufferGetBaseAddressOfPlane(source,p);
            uint8_t *dst=CVPixelBufferGetBaseAddressOfPlane(destination,p);
            if (!src || !dst) { error=kCVReturnInvalidArgument; break; }
            size_t ss=CVPixelBufferGetBytesPerRowOfPlane(source,p),ds=CVPixelBufferGetBytesPerRowOfPlane(destination,p);
            for (size_t y=0;y<(h>>p);++y) memcpy(dst+y*ds,src+y*ss,w);
        }
        CVReturn unlocked=CVPixelBufferUnlockBaseAddress(destination,0);
        if (!error) error=unlocked;
    }
    CVReturn unlocked=CVPixelBufferUnlockBaseAddress(source,kCVPixelBufferLock_ReadOnly);
    if (error || unlocked) return error ? error : unlocked;
    CVBufferRemoveAllAttachments(destination);
    CVBufferPropagateAttachments(source,destination);
    return CVPixelBufferFillExtendedPixels(destination);
}

static int pending(VTCompressionSessionRef session) {
    CFNumberRef value = NULL;
    OSStatus result=VTSessionCopyProperty(session,kVTCompressionPropertyKey_NumberOfPendingFrames,NULL,&value);
    int count=-1;
    if (value) {
        if (!result && CFGetTypeID(value)==CFNumberGetTypeID()) CFNumberGetValue(value,kCFNumberIntType,&count);
        CFRelease(value);
    }
    return result ? result : count;
}


static bool trialQuality;
static unsigned geometryChecks, geometryErrors, lumaError, chromaError;
static void checkDecoded(void *context, void *frame, OSStatus status, VTDecodeInfoFlags flags,
    CVImageBufferRef pixels, CMTime pts, CMTime duration) {
    (void)context; (void)frame; (void)flags; (void)pts; (void)duration;
    if (status || !pixels || CVPixelBufferGetPlaneCount(pixels)!=2 ||
        CVPixelBufferLockBaseAddress(pixels,kCVPixelBufferLock_ReadOnly)) return;
    size_t w=CVPixelBufferGetWidth(pixels), h=CVPixelBufferGetHeight(pixels);
    size_t ys=CVPixelBufferGetBytesPerRowOfPlane(pixels,0), cs=CVPixelBufferGetBytesPerRowOfPlane(pixels,1);
    const uint8_t *y=CVPixelBufferGetBaseAddressOfPlane(pixels,0), *uv=CVPixelBufferGetBaseAddressOfPlane(pixels,1);
    if (y && uv && w==1080 && h==1440) {
        bool invert=y[h/8*ys+w/8]>125;
        for (size_t r=0;r<4;++r) for (size_t c=0;c<4;++c)
            for (size_t j=1;j<=3;++j) for (size_t i=1;i<=3;++i) {
                size_t x=w*(4*c+i)/16, line=h*(4*r+j)/16;
                unsigned v=y[line*ys+x], expect=((r+c+invert)&1) ? 235 : 16;
                ++geometryChecks;
                geometryErrors+=(v>125)!=(expect>125);
                lumaError+=abs((int)v-(int)expect);
                const uint8_t *chroma=uv+(line/2)*cs+(x&~(size_t)1);
                chromaError+=abs(chroma[0]-128)+abs(chroma[1]-128);
            }
    }
    CVPixelBufferUnlockBaseAddress(pixels,kCVPixelBufferLock_ReadOnly);
}

static void verifyFixture(CMSampleBufferRef sample) {
    if (geometryChecks && !geometryErrors) return;
    geometryChecks=geometryErrors=lumaError=chromaError=0;
    VTDecompressionOutputCallbackRecord callback={checkDecoded,NULL};
    NSDictionary *attrs=@{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    VTDecompressionSessionRef decoder=NULL;
    OSStatus status=VTDecompressionSessionCreate(NULL,CMSampleBufferGetFormatDescription(sample),NULL,
        (__bridge CFDictionaryRef)attrs,&callback,&decoder);
    if (!status) {
        status=VTDecompressionSessionDecodeFrame(decoder,sample,0,NULL,NULL);
        if (!status) status=VTDecompressionSessionWaitForAsynchronousFrames(decoder);
        VTDecompressionSessionInvalidate(decoder);
        CFRelease(decoder);
    }
    if (status) geometryChecks=geometryErrors=lumaError=chromaError=0;
}
#include "device_encoder_capture.inc"

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc!=3) return 2;
        const char *mode=argv[1];
        trialCopy=!strcmp(mode,"copy");
        trialScaled=!strcmp(mode,"scaled-direct") || !strcmp(mode,"quality-direct");
        trialQuality=!strncmp(mode,"quality-",8);
        trialLowLatency=!strcmp(mode,"hevc-ll");
        trialPending=!strcmp(mode,"pending") || !strcmp(mode,"hevc-pending");
        bool scaled=trialScaled || trialQuality || !strcmp(mode,"scaled");
        bool hevc=trialLowLatency || !strcmp(mode,"hevc") || !strcmp(mode,"hevc-pending");
        if (!(trialCopy||trialScaled||trialLowLatency||trialPending||scaled||hevc||!strcmp(mode,"baseline"))) return 2;
        char *end=NULL;
        unsigned long rate=strtoul(argv[2],&end,10);
        if (!end || *end || rate<1000000 || rate>100000000) return 2;
        int control[2];
        if (pipe(control) || dup2(control[0],STDIN_FILENO)<0) return 2;
        close(control[0]);
        signal(SIGPIPE,SIG_IGN);
        const MIOSNativeDisplay *display=nativeDisplay();
        if (!display) return 2;
        unsigned height=scaled ? (display->height*2/3)&~1u : display->height;
        MIOSCaptureSettings settings={.height=height,.fps=display->maximumFPS,.bitrate=(unsigned)rate,.hevc=hevc};
        const int writer=control[1];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,6*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_DEFAULT,0), ^{
            const uint64_t stop=CFSwapInt64HostToLittle(MIOS_CONSUMER_STOP);
            ssize_t result=write(writer,&stop,sizeof stop);
            (void)result;
        });
        int result=captureSession(&settings);
        close(control[1]);
        if (trialQuality) {
            fprintf(stderr,"QUALITY checks=%u geometry_errors=%u luma_abs=%u chroma_abs=%u\n",
                geometryChecks,geometryErrors,lumaError,chromaError);
            if (!geometryChecks || geometryErrors) result=1;
        }
        for (unsigned i=0;i<sizeof measurements/sizeof *measurements && measurements[i].arrival;++i) {
            const struct Measurement *m=&measurements[i];
            unsigned long long total=m->output>=m->arrival ? m->output-m->arrival : 0;
            unsigned long long submit=m->returned>=m->start ? m->returned-m->start : 0;
            fprintf(stderr,"SAMPLE i=%u total_ns=%llu prep_ns=%llu submit_ns=%llu credits=%u pending_before=%d pending_after=%d probe_ns=%llu\n",
                i,total,(unsigned long long)(m->start-m->arrival),submit,m->credits,m->before,m->after,
                (unsigned long long)(m->queryBefore+m->queryAfter));
        }
        return result;
    }
}

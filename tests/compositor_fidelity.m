#import "../native/capture.h"
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <notify.h>
#include <unistd.h>
#include "compositor_fixture.h"

unsigned miosBurstTrial;
enum { Width = 1620, Height = 2160, Frames = 150 };
static CMSampleBufferRef samples[Frames];
static unsigned outputs, decoded, invalid;
static uint64_t bytes, errors[2], values[2];
static bool texture;
static uint64_t strokes, strokesCorrect, background, falseStrokes;
static unsigned sizes[Frames];
static bool syncSamples[Frames];
static uint64_t lateErrors[2], lateValues[2];

static uint8_t expected(unsigned plane,unsigned x,unsigned y,unsigned frame) {
    unsigned px=x+4*frame, py=y+2*frame;
    if (plane) {
        unsigned tile=((px/48)^(py/32))&3;
        return (uint8_t)(x&1 ? 83+tile*27 : 163-tile*23);
    }
    if (texture) {
        unsigned fine=((px*17+py*83)^((px>>3)*71+(py>>3)*29)) & 127;
        return (uint8_t)(32+fine+((px/72+py/64)&1)*64);
    }
    const uint8_t glyphs[4][7]={{14,17,17,17,17,17,14},{4,12,4,4,4,4,14},{14,17,1,2,4,8,31},{30,1,1,14,1,1,30}};
    bool stroke=px%16<10 && py%23<14 && ((glyphs[(px/16)%4][(py%23)/2]>>(4-(px%16)/2))&1);
    return (uint8_t)(stroke ? 225 : 41+((px/136+py/87)&3)*34);
}

static void compressed(void *context,void *frame,OSStatus status,VTEncodeInfoFlags flags,CMSampleBufferRef sample) {
    (void)context;
    unsigned index=(unsigned)(uintptr_t)frame;
    if (status || flags&kVTEncodeInfo_FrameDropped || !sample || index>=Frames || samples[index]) { ++invalid; return; }
    samples[index]=(CMSampleBufferRef)CFRetain(sample);
    sizes[index]=(unsigned)CMSampleBufferGetTotalSampleSize(sample);
    bytes+=sizes[index];
    CFArrayRef attachments=CMSampleBufferGetSampleAttachmentsArray(sample,false);
    CFDictionaryRef flagsAtSample=attachments && CFArrayGetCount(attachments) ? CFArrayGetValueAtIndex(attachments,0) : NULL;
    syncSamples[index]=!flagsAtSample || !CFDictionaryContainsKey(flagsAtSample,kCMSampleAttachmentKey_NotSync) ||
        CFDictionaryGetValue(flagsAtSample,kCMSampleAttachmentKey_NotSync)!=kCFBooleanTrue;
    ++outputs;
}

static void reconstructed(void *context,void *frame,OSStatus status,VTDecodeInfoFlags flags,
    CVImageBufferRef image,CMTime time,CMTime duration) {
    (void)context; (void)flags; (void)duration;
    unsigned index=(unsigned)(uintptr_t)frame;
    if (status || !image || index>=Frames || CMTimeCompare(time,CMTimeMake(index,60)) ||
        CVPixelBufferGetWidth(image)!=Width || CVPixelBufferGetHeight(image)!=Height ||
        CVPixelBufferGetPixelFormatType(image)!=MIOS_SOURCE_FORMAT ||
        CVPixelBufferGetPlaneCount(image)!=2 || CVPixelBufferLockBaseAddress(image,kCVPixelBufferLock_ReadOnly)) { ++invalid; return; }
    for (unsigned plane=0;plane<2;++plane) {
        size_t stride=CVPixelBufferGetBytesPerRowOfPlane(image,plane);
        const uint8_t *base=CVPixelBufferGetBaseAddressOfPlane(image,plane);
        unsigned height=Height>>plane;
        for (unsigned y=index%7;y<height;y+=7) for (unsigned x=index%11;x<Width;x+=11) {
            unsigned ref=expected(plane,x,y,index), actual=base[y*stride+x];
            int diff=(int)actual-(int)ref;
            if (!plane && !texture) {
                if (ref==225) { ++strokes; strokesCorrect+=actual>=183; }
                else { ++background; falseStrokes+=actual>=183; }
            }
            errors[plane]+=(unsigned)(diff*diff);
            ++values[plane];
            if (index>=120) {
                lateErrors[plane]+=(unsigned)(diff*diff);
                ++lateValues[plane];
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(image,kCVPixelBufferLock_ReadOnly);
    ++decoded;
}

static int sampleEncode(VTCompressionSessionRef session) {
    CVPixelBufferPoolRef pool=VTCompressionSessionGetPixelBufferPool(session);
    if (!pool) return 1;
    const size_t referenceStride=Width+4*Frames;
    const unsigned referenceHeight=Height+2*Frames;
    NSMutableData *source=[NSMutableData dataWithLength:referenceStride*(referenceHeight+Height/2+2*Frames)];
    uint8_t *reference=source.mutableBytes;
    for (unsigned plane=0;plane<2;++plane) {
        uint8_t *base=reference+plane*referenceStride*referenceHeight;
        for (unsigned y=0;y<(Height>>plane)+2*Frames;++y) for (unsigned x=0;x<referenceStride;++x)
            base[y*referenceStride+x]=expected(plane,x,y,0);
    }
    uint64_t start=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned index=0;index<Frames;++index) {
        CVPixelBufferRef image=NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(NULL,pool,&image)) return 1;
        if (CVPixelBufferGetPlaneCount(image)!=2 || CVPixelBufferLockBaseAddress(image,0)) {
            CVPixelBufferRelease(image); return 1;
        }
        for (unsigned plane=0;plane<2;++plane) {
            size_t stride=CVPixelBufferGetBytesPerRowOfPlane(image,plane);
            uint8_t *base=CVPixelBufferGetBaseAddressOfPlane(image,plane);
            const uint8_t *view=reference+(plane*referenceHeight+2*index)*referenceStride+4*index;
            for (unsigned y=0;y<(Height>>plane);++y)
                memcpy(base+y*stride,view+y*referenceStride,Width);
        }
        CVPixelBufferUnlockBaseAddress(image,0);
        uint64_t target=start+index*UINT64_C(1000000000)/60, now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (target>now) { struct timespec delay={0,(long)(target-now)}; nanosleep(&delay,NULL); }
        OSStatus status=VTCompressionSessionEncodeFrame(session,image,CMTimeMake(index,60),CMTimeMake(1,60),NULL,(void *)(uintptr_t)index,NULL);
        CVPixelBufferRelease(image);
        if (status) return 1;
    }
    return VTCompressionSessionCompleteFrames(session,kCMTimeInvalid)!=noErr;
}

int main(int argc,char **argv) {
    @autoreleasepool {
        if (argc==3 && (!strcmp(argv[1],"scene") || !strcmp(argv[1],"visible"))) {
            unsigned workload=(unsigned)strtoul(argv[2],NULL,10);
            if (workload>2) return 2;
            int active;
            if (notify_register_check(FIXTURE_ACTIVE,&active)) return 1;
            if (!strcmp(argv[1],"scene")) {
                int scene;
                if (notify_register_check(FIXTURE_SCENE,&scene)) return 1;
                return notify_set_state(scene,workload) || notify_set_state(active,0);
            }
            for (unsigned attempt=0;attempt<20;++attempt) {
                uint64_t value=0;
                if (!notify_get_state(active,&value) && (value>>52)==workload+1 &&
                    (fixtureNow()&FIXTURE_CLOCK_MASK)-(value&FIXTURE_CLOCK_MASK)<UINT64_C(2500000000)) return 0;
                usleep(30000);
            }
            return 1;
        }
        if (argc!=4) return 2;
        miosBurstTrial=(unsigned)strtoul(argv[1],NULL,10);
        texture=!strcmp(argv[2],"texture");
        unsigned rate=(unsigned)strtoul(argv[3],NULL,10);
        if (miosBurstTrial>4 || (!texture && strcmp(argv[2],"ui")) || !rate) return 2;
        alarm(7);
        VTCompressionSessionRef encoder=NULL;
        if (!createHardwareEncoder(Width,Height,(MIOSWireMode){MIOS_CODEC_H264,Height,60,rate},compressed,NULL,&encoder)) return 1;
        const void *colour[]={kCVImageBufferColorPrimaries_ITU_R_709_2,kCVImageBufferTransferFunction_ITU_R_709_2,kCVImageBufferYCbCrMatrix_ITU_R_709_2};
        const CFStringRef keys[]={kVTCompressionPropertyKey_ColorPrimaries,kVTCompressionPropertyKey_TransferFunction,kVTCompressionPropertyKey_YCbCrMatrix};
        for (unsigned i=0;i<3;++i) if (VTSessionSetProperty(encoder,keys[i],colour[i])) return 1;
        if (sampleEncode(encoder)) return 1;
        VTCompressionSessionInvalidate(encoder);
        CFRelease(encoder);
        if (invalid || outputs!=Frames || !samples[0]) { fprintf(stderr,"QUALITY_COUNT %u %u\n",outputs,invalid); return 1; }
        NSDictionary *attributes=@{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(MIOS_SOURCE_FORMAT)};
        VTDecompressionOutputCallbackRecord callback={reconstructed,NULL};
        VTDecompressionSessionRef decoder=NULL;
        CMFormatDescriptionRef format=CMSampleBufferGetFormatDescription(samples[0]);
        bool colourMatch=
            CFEqual(CMFormatDescriptionGetExtension(format,kCMFormatDescriptionExtension_ColorPrimaries) ?: kCFNull,colour[0]) &&
            CFEqual(CMFormatDescriptionGetExtension(format,kCMFormatDescriptionExtension_TransferFunction) ?: kCFNull,colour[1]) &&
            CFEqual(CMFormatDescriptionGetExtension(format,kCMFormatDescriptionExtension_YCbCrMatrix) ?: kCFNull,colour[2]);
        if (VTDecompressionSessionCreate(NULL,format,NULL,(__bridge CFDictionaryRef)attributes,&callback,&decoder)) return 1;
        for (unsigned i=0;i<Frames;++i) {
            if (VTDecompressionSessionDecodeFrame(decoder,samples[i],0,(void *)(uintptr_t)i,NULL)) return 1;
            CFRelease(samples[i]);
        }
        if (VTDecompressionSessionWaitForAsynchronousFrames(decoder)) return 1;
        VTDecompressionSessionInvalidate(decoder); CFRelease(decoder);
        if (invalid || decoded!=Frames || !colourMatch) { fprintf(stderr,"QUALITY_INVALID %u %u %u\n",decoded,invalid,colourMatch); return 1; }
        uint64_t maximum=0, shortMax=0, mediumMax=0;
        for (unsigned i=0;i<Frames;++i) {
            uint64_t window=0;
            if (sizes[i]>maximum) maximum=sizes[i];
            for (unsigned j=i;j<Frames && j<i+15;++j) {
                window+=sizes[j];
                if (j<i+6 && window>shortMax) shortMax=window;
                if (window>mediumMax) mediumMax=window;
            }
        }
        printf("BURSTS %llu %llu %llu %llu %llu %llu %llu\n",(unsigned long long)maximum,(unsigned long long)shortMax,
            (unsigned long long)mediumMax,(unsigned long long)strokes,(unsigned long long)strokesCorrect,
            (unsigned long long)background,(unsigned long long)falseStrokes);
        printf("QUALITY %u %llu %llu %llu %llu %llu\n",decoded,(unsigned long long)bytes,
            (unsigned long long)errors[0],(unsigned long long)values[0],(unsigned long long)errors[1],(unsigned long long)values[1]);
        printf("QUALITY_LATE %llu %llu %llu %llu\n",(unsigned long long)lateErrors[0],(unsigned long long)lateValues[0],
            (unsigned long long)lateErrors[1],(unsigned long long)lateValues[1]);
        printf("QUALITY_KEYS");
        for (unsigned i=0;i<Frames;++i) if (syncSamples[i]) printf(" %u",i);
        putchar('\n');
        return 0;
    }
}

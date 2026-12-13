#import "../native/capture.h"
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>

bool miosTrialStandardH264;
enum { Width = 1620, Height = 2160, Frames = 60 };
static CMSampleBufferRef samples[Frames];
static unsigned outputs, decoded, invalid;
static uint64_t bytes, errors[2], values[2];
static bool texture;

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
    bool line=px%136<3 || py%87<2;
    return (uint8_t)(line ? 225 : 41+((px/136+py/87)&3)*45);
}

static void compressed(void *context,void *frame,OSStatus status,VTEncodeInfoFlags flags,CMSampleBufferRef sample) {
    (void)context;
    unsigned index=(unsigned)(uintptr_t)frame;
    if (status || flags&kVTEncodeInfo_FrameDropped || !sample || index>=Frames || samples[index]) { ++invalid; return; }
    samples[index]=(CMSampleBufferRef)CFRetain(sample);
    bytes+=CMSampleBufferGetTotalSampleSize(sample);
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
        for (unsigned y=0;y<height;++y) for (unsigned x=0;x<Width;++x) {
            int diff=base[y*stride+x]-expected(plane,x,y,index);
            errors[plane]+=(unsigned)(diff*diff);
        }
        values[plane]+=(uint64_t)Width*height;
    }
    CVPixelBufferUnlockBaseAddress(image,kCVPixelBufferLock_ReadOnly);
    ++decoded;
}

static int sampleEncode(VTCompressionSessionRef session) {
    CVPixelBufferPoolRef pool=VTCompressionSessionGetPixelBufferPool(session);
    if (!pool) return 1;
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
            for (unsigned y=0;y<(Height>>plane);++y) for (unsigned x=0;x<Width;++x)
                base[y*stride+x]=expected(plane,x,y,index);
        }
        CVPixelBufferUnlockBaseAddress(image,0);
        uint64_t target=start+index*UINT64_C(1000000000)/60, now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (target>now) { struct timespec delay={0,(long)(target-now)}; nanosleep(&delay,NULL); }
        OSStatus status=VTCompressionSessionEncodeFrame(session,image,CMTimeMake(index,60),kCMTimeInvalid,NULL,(void *)(uintptr_t)index,NULL);
        CVPixelBufferRelease(image);
        if (status) return 1;
    }
    return VTCompressionSessionCompleteFrames(session,kCMTimeInvalid)!=noErr;
}

int main(int argc,char **argv) {
    @autoreleasepool {
        if (argc!=4) return 2;
        miosTrialStandardH264=!strcmp(argv[1],"standard");
        texture=!strcmp(argv[2],"texture");
        unsigned rate=(unsigned)strtoul(argv[3],NULL,10);
        if ((!miosTrialStandardH264 && strcmp(argv[1],"low")) || (!texture && strcmp(argv[2],"ui")) || !rate) return 2;
        alarm(14);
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
        printf("QUALITY %u %llu %llu %llu %llu %llu\n",decoded,(unsigned long long)bytes,
            (unsigned long long)errors[0],(unsigned long long)values[0],(unsigned long long)errors[1],(unsigned long long)values[1]);
        return 0;
    }
}

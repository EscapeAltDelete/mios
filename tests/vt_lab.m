#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <errno.h>
#include <time.h>
#include "protocol.h"

static FILE *wireFile;
static int writeVectors(struct iovec *vectors, int count) {
    for (int i=0;i<count;++i)
        if (fwrite(vectors[i].iov_base,1,vectors[i].iov_len,wireFile)!=vectors[i].iov_len) return EIO;
    return 0;
}
#include "export.inc"

enum { Frames=120, Rate=60 };
typedef struct {
    uint64_t start,returned,end,ready;
    CMSampleBufferRef sample;
    OSStatus status;
    VTEncodeInfoFlags flags;
    size_t bytes;
    atomic_bool done;
} Frame;
typedef struct { atomic_uint pending; dispatch_semaphore_t completed; bool keep; } Encode;
static uint64_t ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void output(void *context, void *reference, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    Encode *e=context; Frame *f=reference;
    f->end=ns(); f->status=status; f->flags=flags;
    f->bytes=sample?CMSampleBufferGetTotalSampleSize(sample):0;
    if(e->keep&&sample) f->sample=(CMSampleBufferRef)CFRetain(sample);
    atomic_store_explicit(&f->done,true,memory_order_release);
    atomic_fetch_sub_explicit(&e->pending,1,memory_order_acq_rel);
    if(e->keep) dispatch_semaphore_signal(e->completed);
}
static NSDictionary *attrs(unsigned w,unsigned h,OSType format) {
    return @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(format),
        (__bridge NSString *)kCVPixelBufferWidthKey:@(w),(__bridge NSString *)kCVPixelBufferHeightKey:@(h),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
}
static void color(CVPixelBufferRef b,unsigned variant) {
    CVBufferSetAttachment(b,kCVImageBufferColorPrimariesKey,
        variant==2?kCVImageBufferColorPrimaries_SMPTE_C:kCVImageBufferColorPrimaries_ITU_R_709_2,kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(b,kCVImageBufferTransferFunctionKey,
        variant==1?kCVImageBufferTransferFunction_sRGB:kCVImageBufferTransferFunction_ITU_R_709_2,kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(b,kCVImageBufferYCbCrMatrixKey,
        variant==2?kCVImageBufferYCbCrMatrix_ITU_R_601_4:kCVImageBufferYCbCrMatrix_ITU_R_709_2,kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(b,kCVImageBufferChromaLocationTopFieldKey,kCVImageBufferChromaLocation_Left,kCVAttachmentMode_ShouldPropagate);
}
static bool metadata(CVPixelBufferRef a,CVPixelBufferRef b) {
    const CFStringRef keys[]={kCVImageBufferColorPrimariesKey,kCVImageBufferTransferFunctionKey,kCVImageBufferYCbCrMatrixKey,kCVImageBufferChromaLocationTopFieldKey};
    bool match=true;
    for(unsigned i=0;i<sizeof(keys)/sizeof(*keys);++i) {
        CFTypeRef x=CVBufferCopyAttachment(a,keys[i],NULL),y=CVBufferCopyAttachment(b,keys[i],NULL);
        if((x!=NULL)!=(y!=NULL)||(x&&y&&!CFEqual(x,y))) match=false;
        if(x)CFRelease(x); if(y)CFRelease(y);
    }
    return match;
}
static bool layout(CVPixelBufferRef b,unsigned w,unsigned h,OSType fmt) {
    return b&&CVPixelBufferGetWidth(b)==w&&CVPixelBufferGetHeight(b)==h&&
        CVPixelBufferGetPixelFormatType(b)==fmt&&CVPixelBufferGetPlaneCount(b)==2&&
        CVPixelBufferGetBytesPerRowOfPlane(b,0)>=w&&CVPixelBufferGetBytesPerRowOfPlane(b,1)>=w&&
        CVPixelBufferGetHeightOfPlane(b,0)==h&&CVPixelBufferGetHeightOfPlane(b,1)==h/2;
}
static bool fill(CVPixelBufferRef b,unsigned i,unsigned variant,FILE *raw) {
    unsigned w=(unsigned)CVPixelBufferGetWidth(b),h=(unsigned)CVPixelBufferGetHeight(b);
    if(CVPixelBufferLockBaseAddress(b,0))return false;
    bool ok=true;
    unsigned char *y=CVPixelBufferGetBaseAddressOfPlane(b,0),*uv=CVPixelBufferGetBaseAddressOfPlane(b,1);
    size_t ys=CVPixelBufferGetBytesPerRowOfPlane(b,0),us=CVPixelBufferGetBytesPerRowOfPlane(b,1);
    unsigned char *row=raw?malloc(w/2):NULL;
    if(raw&&!row)ok=false;
    for(unsigned r=0;r<h;++r) {
        for(unsigned x=0;x<w;++x) {
            unsigned moving=(x+i*7)%w;
            unsigned v=(moving/8+r/8)%2?30:205;
            if(r<h/3)v=16+(moving*3+r*2+i*5)%220;
            if(r>=2*h/3)v=16+(moving/3+r/2+i*3)%220;
            y[r*ys+x]=(unsigned char)(variant==3?(v-16)*255/219:v);
        }
        if(raw&&fwrite(y+r*ys,1,w,raw)!=w)ok=false;
    }
    for(unsigned r=0;r<h/2;++r)for(unsigned x=0;x<w/2;++x) {
        unsigned u=48+(x*3+r+i*2)%160,v=48+(x+r*3+i*5)%160;
        uv[r*us+2*x]=(unsigned char)(variant==3?(u-16)*255/224:u);
        uv[r*us+2*x+1]=(unsigned char)(variant==3?(v-16)*255/224:v);
    }
    if(raw&&row)for(unsigned plane=0;plane<2;++plane)for(unsigned r=0;r<h/2;++r) {
        for(unsigned x=0;x<w/2;++x)row[x]=uv[r*us+2*x+plane];
        if(fwrite(row,1,w/2,raw)!=w/2)ok=false;
    }
    free(row); CVPixelBufferUnlockBaseAddress(b,0); color(b,variant);
    size_t l,r,t,d; CVPixelBufferGetExtendedPixels(b,&l,&r,&t,&d);
    return ok&&(!(l||r||t||d)||CVPixelBufferFillExtendedPixels(b)==0);
}
static void padding(CVPixelBufferRef b,const char *label) {
    size_t l,r,t,d; CVPixelBufferGetExtendedPixels(b,&l,&r,&t,&d);
    printf("%s visible=%zux%zu stride=%zu,%zu padding=%zu,%zu,%zu,%zu\n",label,
        CVPixelBufferGetWidth(b),CVPixelBufferGetHeight(b),CVPixelBufferGetBytesPerRowOfPlane(b,0),CVPixelBufferGetBytesPerRowOfPlane(b,1),l,r,t,d);
}
static uint64_t differences(CVPixelBufferRef a,CVPixelBufferRef b,uint64_t *planeDiff,unsigned *maxDiff) {
    unsigned w=(unsigned)CVPixelBufferGetWidth(a),h=(unsigned)CVPixelBufferGetHeight(a);
    if(!layout(b,w,h,CVPixelBufferGetPixelFormatType(a)))return UINT64_MAX;
    if(CVPixelBufferLockBaseAddress(a,kCVPixelBufferLock_ReadOnly))return UINT64_MAX;
    if(CVPixelBufferLockBaseAddress(b,kCVPixelBufferLock_ReadOnly)) {
        CVPixelBufferUnlockBaseAddress(a,kCVPixelBufferLock_ReadOnly);return UINT64_MAX;
    }
    uint64_t n=0;
    for(unsigned p=0;p<2;++p) {
        const uint8_t *x=CVPixelBufferGetBaseAddressOfPlane(a,p),*y=CVPixelBufferGetBaseAddressOfPlane(b,p);
        size_t xs=CVPixelBufferGetBytesPerRowOfPlane(a,p),ys=CVPixelBufferGetBytesPerRowOfPlane(b,p);
        for(unsigned r=0;r<(p?h/2:h);++r)
            if(memcmp(x+r*xs,y+r*ys,w))for(unsigned c=0;c<w;++c){
                unsigned d=(unsigned)abs((int)x[r*xs+c]-(int)y[r*ys+c]);
                n+=d!=0;planeDiff[p]+=d!=0;if(d>maxDiff[p])maxDiff[p]=d;
            }
    }
    CVPixelBufferUnlockBaseAddress(b,kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(a,kCVPixelBufferLock_ReadOnly);return n;
}
static OSStatus copyVisible(CVPixelBufferRef a,CVPixelBufferRef b) {
    unsigned w=(unsigned)CVPixelBufferGetWidth(a),h=(unsigned)CVPixelBufferGetHeight(a);
    if(!layout(b,w,h,CVPixelBufferGetPixelFormatType(a)))return EINVAL;
    CVReturn status=CVPixelBufferLockBaseAddress(a,kCVPixelBufferLock_ReadOnly);
    if(status)return status;
    status=CVPixelBufferLockBaseAddress(b,0);
    if(!status) {
        for(unsigned p=0;p<2;++p) {
            const uint8_t *src=CVPixelBufferGetBaseAddressOfPlane(a,p);
            uint8_t *dst=CVPixelBufferGetBaseAddressOfPlane(b,p);
            size_t ss=CVPixelBufferGetBytesPerRowOfPlane(a,p),ds=CVPixelBufferGetBytesPerRowOfPlane(b,p);
            for(unsigned r=0;r<(p?h/2:h);++r)memcpy(dst+r*ds,src+r*ss,w);
        }
        status=CVPixelBufferUnlockBaseAddress(b,0);
    }
    CVReturn unlocked=CVPixelBufferUnlockBaseAddress(a,kCVPixelBufferLock_ReadOnly);
    if(status||unlocked)return status?status:unlocked;
    CVBufferRemoveAllAttachments(b);
    CVBufferPropagateAttachments(a,b);
    return CVPixelBufferFillExtendedPixels(b);
}
static int compare(const void *a,const void *b) {
    double x=*(const double *)a,y=*(const double *)b;return (x>y)-(x<y);
}
static void stats(const char *label,double *a,unsigned n) {
    if(!n)return;
    qsort(a,n,sizeof(*a),compare);
    printf("%s n=%u median_ms=%.3f p95_ms=%.3f p99_ms=%.3f max_ms=%.3f\n",
        label,n,n%2?a[n/2]:(a[n/2-1]+a[n/2])/2,a[(95*n+99)/100-1],a[(99*n+99)/100-1],a[n-1]);
}
static int run(const char *mode,unsigned w,unsigned h,unsigned sw,unsigned sh,unsigned bitrate,unsigned variant,const char *dir) {
    bool fidelity=!strncmp(mode,"fidelity",8),quality=!strcmp(mode,"quality")||!strcmp(mode,"quality-ll");
    bool copy=!strcmp(mode,"copy")||!strcmp(mode,"fidelity-copy");
    bool hevc=quality,low=!hevc||!strcmp(mode,"quality-ll");
    bool transfer=!copy&&(fidelity||!strcmp(mode,"transfer")),external=transfer||copy||!strcmp(mode,"basic")||!strcmp(mode,"padded")||sw!=w||sh!=h;
    OSType fmt=variant==3?kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSMutableDictionary *spec=[@{(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder:@YES} mutableCopy];
    if(low)spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl]=@YES;
    Encode e={.keep=quality,.completed=dispatch_semaphore_create(0)};
    atomic_init(&e.pending,0);
    VTCompressionSessionRef session=NULL;
    CVPixelBufferPoolRef sourcePool=NULL;
    VTPixelTransferSessionRef pixelTransfer=NULL;
    Frame frames[Frames]={0};
    FILE *raw=NULL;
    OSStatus s=VTCompressionSessionCreate(NULL,w,h,hevc?kCMVideoCodecType_HEVC:kCMVideoCodecType_H264,
        (__bridge CFDictionaryRef)spec,(__bridge CFDictionaryRef)attrs(w,h,fmt),NULL,output,&e,&session);
    if(s||!session){printf("BLOCKED session=%d\n",s);return 2;}
    int result=1;
    @try {
        NSDictionary *props=@{(__bridge NSString *)kVTCompressionPropertyKey_RealTime:@YES,
            (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering:@NO,
            (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate:@(Rate),
            (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval:@(Rate),
            (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate:@(bitrate),
            (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel:(__bridge NSString *)(hevc?kVTProfileLevel_HEVC_Main_AutoLevel:kVTProfileLevel_H264_High_AutoLevel)};
        s=VTSessionSetProperties(session,(__bridge CFDictionaryRef)props);
        if(!s&&quality) {
            NSDictionary *c=@{(__bridge NSString *)kVTCompressionPropertyKey_ColorPrimaries:(__bridge NSString *)kCVImageBufferColorPrimaries_ITU_R_709_2,
                (__bridge NSString *)kVTCompressionPropertyKey_TransferFunction:(__bridge NSString *)kCVImageBufferTransferFunction_ITU_R_709_2,
                (__bridge NSString *)kVTCompressionPropertyKey_YCbCrMatrix:(__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_709_2};
            s=VTSessionSetProperties(session,(__bridge CFDictionaryRef)c);
        }
        if(!s)s=VTCompressionSessionPrepareToEncodeFrames(session);
        if(s){printf("BLOCKED configuration=%d\n",s);return 2;}
        CFTypeRef hardware=NULL,encoderID=NULL;
        s=VTSessionCopyProperty(session,kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,NULL,&hardware);
        bool hw=!s&&hardware&&CFEqual(hardware,kCFBooleanTrue);
        if(hardware)CFRelease(hardware);
        if(!hw&&(!low||s!=kVTPropertyNotSupportedErr)){printf("BLOCKED hardware=%d\n",s);return 2;}
        VTSessionCopyProperty(session,kVTCompressionPropertyKey_EncoderID,NULL,&encoderID);
        NSLog(@"ENCODER %@ hardware_query=%d confirmed=%d",encoderID?(__bridge id)encoderID:@"unknown",s,hw);
        if(encoderID)CFRelease(encoderID);
        CVPixelBufferPoolRef encoderPool=VTCompressionSessionGetPixelBufferPool(session);
        if(!encoderPool){puts("BLOCKED encoder pool");return 2;}
        CVPixelBufferRef inspect=NULL;
        if(CVPixelBufferPoolCreatePixelBuffer(NULL,encoderPool,&inspect))return 1;
        if(!layout(inspect,w,h,fmt)){CVPixelBufferRelease(inspect);puts("BLOCKED encoder pool does not supply requested layout");return 2;}
        padding(inspect,"ENCODER_POOL"); CVPixelBufferRelease(inspect);
        if(external) {
            NSMutableDictionary *a=[attrs(sw,sh,fmt) mutableCopy];
            NSDictionary *preferred=(__bridge NSDictionary *)CVPixelBufferPoolGetPixelBufferAttributes(encoderPool);
            for(NSString *key in @[(__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey,(__bridge NSString *)kCVPixelBufferPlaneAlignmentKey])
                if(preferred[key])a[key]=preferred[key];
            if(!strcmp(mode,"padded"))for(NSString *key in @[(__bridge NSString *)kCVPixelBufferExtendedPixelsLeftKey,(__bridge NSString *)kCVPixelBufferExtendedPixelsRightKey,
                (__bridge NSString *)kCVPixelBufferExtendedPixelsTopKey,(__bridge NSString *)kCVPixelBufferExtendedPixelsBottomKey])
                if(preferred[key])a[key]=preferred[key];
            s=CVPixelBufferPoolCreate(NULL,NULL,(__bridge CFDictionaryRef)a,&sourcePool);
            if(s||!sourcePool){printf("BLOCKED source pool=%d\n",s);return 2;}
        }
        if(transfer){s=VTPixelTransferSessionCreate(NULL,&pixelTransfer);if(s||!pixelTransfer){printf("BLOCKED transfer=%d\n",s);return 2;}
            if(!strcmp(mode,"fidelity-decimate")){
                s=VTSessionSetProperty(pixelTransfer,kVTPixelTransferPropertyKey_DownsamplingMode,kVTDownsamplingMode_Decimate);
                if(s){printf("BLOCKED downsampling mode=%d\n",s);return 2;}
            }
        }
        if(quality) {
            raw=fopen([[NSString stringWithUTF8String:dir] stringByAppendingPathComponent:@"source.yuv"].fileSystemRepresentation,"wb");
            wireFile=fopen([[NSString stringWithUTF8String:dir] stringByAppendingPathComponent:@"stream.mios"].fileSystemRepresentation,"wb");
            if(!raw||!wireFile)return 1;
        }
        unsigned submitted=0,skipped=0,metadataFailures=0,peakPending=0;
        uint64_t mismatches=0,checked=0,planeDiff[2]={0};unsigned maxDiff[2]={0};
        double transferMS[Frames];
        unsigned count=fidelity?12:Frames;
        uint64_t begin=ns(),previousSubmit=0;
        for(unsigned i=0;i<count;++i) {
            if(!fidelity) {
                uint64_t target=begin+(uint64_t)i*1000000000/Rate,now=ns();
                if(quality&&previousSubmit){uint64_t earliest=previousSubmit+1000000000/Rate;if(earliest>target)target=earliest;}
                if(target>now){struct timespec t={.tv_sec=(time_t)((target-now)/1000000000),.tv_nsec=(long)((target-now)%1000000000)};nanosleep(&t,NULL);}
                if(!quality&&atomic_load_explicit(&e.pending,memory_order_acquire)>=2){++skipped;continue;}
            }
            if(quality)while(atomic_load_explicit(&e.pending,memory_order_acquire)>=2)
                if(dispatch_semaphore_wait(e.completed,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC))){puts("BLOCKED encoder requires more than two pending frames");return 2;}
            CVPixelBufferRef b=NULL;
            s=CVPixelBufferPoolCreatePixelBuffer(NULL,external?sourcePool:encoderPool,&b);
            if(s||!layout(b,sw,sh,fmt)){if(b)CVPixelBufferRelease(b);printf("SOURCE creation=%d\n",s);return 1;}
            if(!submitted&&!checked)padding(b,"SOURCE");
            if(!fill(b,i,variant,raw)){CVPixelBufferRelease(b);return 1;}
            if(!strcmp(mode,"fidelity-center"))CVBufferSetAttachment(b,kCVImageBufferChromaLocationTopFieldKey,kCVImageBufferChromaLocation_Center,kCVAttachmentMode_ShouldPropagate);
            else if(!strcmp(mode,"fidelity-no-chroma"))CVBufferRemoveAttachment(b,kCVImageBufferChromaLocationTopFieldKey);
            uint64_t ready=ns();
            if(transfer||copy) {
                CVPixelBufferRef dst=NULL;
                s=CVPixelBufferPoolCreatePixelBuffer(NULL,encoderPool,&dst);
                if(s||!layout(dst,w,h,fmt)){if(dst)CVPixelBufferRelease(dst);CVPixelBufferRelease(b);return 1;}
                if(!strcmp(mode,"fidelity-propagate"))CVBufferPropagateAttachments(b,dst);
                s=copy?copyVisible(b,dst):VTPixelTransferSessionTransferImage(pixelTransfer,b,dst);
                if(s){printf("TRANSFER status=%d\n",s);CVPixelBufferRelease(b);CVPixelBufferRelease(dst);return 1;}
                if(fidelity) {
                    transferMS[i]=(ns()-ready)/1e6;
                    uint64_t diff=differences(b,dst,planeDiff,maxDiff);
                    if(diff==UINT64_MAX){CVPixelBufferRelease(b);CVPixelBufferRelease(dst);return 1;}
                    mismatches+=diff; checked+=(uint64_t)w*h*3/2;
                    metadataFailures+=!metadata(b,dst);
                }
                CVPixelBufferRelease(b);b=dst;
            }
            if(fidelity){CVPixelBufferRelease(b);continue;}
            Frame *f=&frames[i];atomic_init(&f->done,false);f->ready=ready;
            unsigned pending=atomic_fetch_add_explicit(&e.pending,1,memory_order_acq_rel)+1;
            if(pending>peakPending)peakPending=pending;
            f->start=ns();previousSubmit=f->start;VTEncodeInfoFlags flags=0;
            s=VTCompressionSessionEncodeFrame(session,b,CMTimeMake(i,Rate),kCMTimeInvalid,NULL,f,&flags);
            f->returned=ns();CVPixelBufferRelease(b);
            if(s){printf("ENCODE status=%d\n",s);return 1;}++submitted;
        }
        if(fidelity){
            printf("FIDELITY frames=%u visible_bytes=%llu mismatches=%llu metadata_mismatches=%u\n",count,(unsigned long long)checked,(unsigned long long)mismatches,metadataFailures);
            printf("PLANE_DIFF Y=%llu UV=%llu max_Y=%u max_UV=%u\n",(unsigned long long)planeDiff[0],(unsigned long long)planeDiff[1],maxDiff[0],maxDiff[1]);
            stats("transfer",transferMS,count);return copy&&(mismatches||metadataFailures)?1:0;
        }
        s=VTCompressionSessionCompleteFrames(session,kCMTimeInvalid);
        if(s){printf("COMPLETE status=%d\n",s);return 1;}
        uint64_t wall=ns()-begin,bytes=0;unsigned delivered=0,dropped=0,n=0,synchronous=0;
        double encodeMS[Frames],callMS[Frames],totalMS[Frames],copyMS[Frames];
        for(unsigned i=0;i<Frames;++i) {
            Frame *f=&frames[i];if(!f->start)continue;
            if(!atomic_load_explicit(&f->done,memory_order_acquire)||f->status||!f->bytes||(f->flags&kVTEncodeInfo_FrameDropped)){++dropped;continue;}
            ++delivered;bytes+=f->bytes;synchronous+=f->end<f->returned;
            if(quality) {
                if(!f->sample||CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(f->sample),CMTimeMake(i,Rate)))return 1;
                MIOSWireFrame wire={.magic=MIOS_FRAME_MAGIC,.sequence=i,.presentation_ns=(int64_t)i*1000000000/Rate,
                    .codec=MIOS_CODEC_HEVC,.width=(uint16_t)w,.height=(uint16_t)h,.visible_width=(uint16_t)w,.visible_height=(uint16_t)h,
                    .nominal_fps=Rate,.color_primaries=1,.transfer_function=1,.ycbcr_matrix=1};
                int error=exportAccessUnit(f->sample,&wire);
                if(error){printf("EXPORT error=%d\n",error);return 1;}
            }
            if(i<10||i>=Frames-2)continue;
            encodeMS[n]=(f->end-f->start)/1e6;callMS[n]=(f->returned-f->start)/1e6;
            totalMS[n]=(f->end-f->ready)/1e6;copyMS[n]=(f->start-f->ready)/1e6;++n;
        }
        printf("RESULT mode=%s source=%ux%u output=%ux%u target_bps=%u submitted=%u delivered=%u skipped=%u dropped=%u synchronous=%u peak_pending=%u bytes=%llu wall_ms=%.3f\n",
            mode,sw,sh,w,h,bitrate,submitted,delivered,skipped,dropped,synchronous,peakPending,(unsigned long long)bytes,wall/1e6);
        if(!quality){stats("encode",encodeMS,n);stats("submission",callMS,n);stats("source_ready_to_output",totalMS,n);stats("transfer_to_submit",copyMS,n);}
        result=delivered&&delivered+dropped==submitted?0:1;
        if(quality&&result==0&&(delivered!=Frames||dropped)){puts("INCOMPLETE: no matched quality fixture");result=4;}
    } @finally {
        VTCompressionSessionInvalidate(session);CFRelease(session);
        if(pixelTransfer){VTPixelTransferSessionInvalidate(pixelTransfer);CFRelease(pixelTransfer);}
        if(sourcePool)CFRelease(sourcePool);
        for(unsigned i=0;i<Frames;++i)if(frames[i].sample)CFRelease(frames[i].sample);
        if(raw&&fclose(raw))result=1;
        if(wireFile&&fclose(wireFile))result=1;
    }
    return result;
}
int main(int argc,char **argv) {
    @autoreleasepool {
        if(argc!=9)return 1;
        unsigned w=atoi(argv[2]),h=atoi(argv[3]),sw=atoi(argv[4]),sh=atoi(argv[5]),br=atoi(argv[6]),variant=atoi(argv[7]);
        if(w<2||h<2||sw<2||sh<2||((w|h|sw|sh)&1)||w>4096||h>4096||sw>4096||sh>4096||variant>3||!br)return 1;
        return run(argv[1],w,h,sw,sh,br,variant,argv[8]);
    }
}

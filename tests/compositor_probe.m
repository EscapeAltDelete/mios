#import "../native/capture.h"
#import <VideoToolbox/VideoToolbox.h>
#import <signal.h>
#import <notify.h>
#import "compositor_fixture.h"
#import <fcntl.h>
#import <unistd.h>

static FixtureData fixtureData;
static int activeToken, nonceToken, gpuToken, presentToken;
static dispatch_queue_t fixtureQueue;
static bool fixtureActive(void) {
    uint64_t live=0, now=fixtureNow();
    return !notify_get_state(activeToken,&live) && live && now>=live && now-live<100000000;
}
static bool marker, bypass, createOnly, enumerated;
static unsigned sampleCount, surfaceCount;
static uint32_t surfaces[32];

static struct Observation {
    uint64_t arrival, before, returned, output, exported, lockNS, mark;
    unsigned credits, markerCheck;
    bool busy, asynchronous, dropped;
} samples[768];

static uint64_t readMarker(CVPixelBufferRef image, struct Observation *observation) {
    uint64_t nonce=0;
    observation->markerCheck=1;
    if (!fixtureActive() || notify_get_state(nonceToken,&nonce) || !nonce) return 0;
    observation->markerCheck=2;
    size_t width=CVPixelBufferGetWidthOfPlane(image,0), height=CVPixelBufferGetHeightOfPlane(image,0);
    size_t stride=CVPixelBufferGetBytesPerRowOfPlane(image,0);
    if (width<64 || height<64 || stride<width) return 0;
    uint64_t start=fixtureNow();
    CVReturn status=CVPixelBufferLockBaseAddress(image,kCVPixelBufferLock_ReadOnly);
    observation->lockNS=fixtureNow()-start;
    if (status) return 0;
    const uint8_t *luma=CVPixelBufferGetBaseAddressOfPlane(image,0);
    uint32_t code[3]={0};
    bool valid=luma && fixtureActive();
    for (unsigned index=0;valid && index<FixtureColumns*FixtureRows;++index) {
        size_t x=width*(2*(index%FixtureColumns)+1)/(2*FixtureColumns);
        size_t y=height*(2*(index/FixtureColumns)+1)/(2*FixtureRows);
        size_t delta=width/(12*FixtureColumns);
        const uint8_t *row=luma+y*stride;
        unsigned white=(row[x-delta]>=192)+(row[x]>=192)+(row[x+delta]>=192);
        unsigned black=(row[x-delta]<=48)+(row[x]<=48)+(row[x+delta]<=48);
        if (white<2 && black<2) {valid=false; observation->markerCheck=3;}
        if (white>=2) code[index/16]|=1u<<(index%16);
        if (index==15 && code[0]!=nonce) {valid=false; observation->markerCheck=4;}
    }
    CVPixelBufferUnlockBaseAddress(image,kCVPixelBufferLock_ReadOnly);
    if (!valid) return 0;
    if (!code[1] || code[1]>=FixtureSize || code[2]!=fixtureChecksum(code[1],(uint32_t)nonce)) {
        observation->markerCheck=5;
        return 0;
    }
    observation->markerCheck=6;
    return code[1];
}

static void probeProperties(VTCompressionSessionRef session) {
    CFDictionaryRef supported=NULL;
    OSStatus status=VTSessionCopySupportedPropertyDictionary(session,&supported);
    unsigned mask=0;
    const CFStringRef properties[]={kVTCompressionPropertyKey_RealTime,kVTCompressionPropertyKey_MaxFrameDelayCount,
        kVTCompressionPropertyKey_AllowFrameReordering,kVTCompressionPropertyKey_NumberOfPendingFrames,
        kVTCompressionPropertyKey_VideoEncoderPixelBufferAttributes};
    if (!status && supported) for (unsigned i=0;i<sizeof properties/sizeof *properties;++i)
        if (CFDictionaryContainsKey(supported,properties[i])) mask|=1u<<i;
    if (supported) CFRelease(supported);
    fprintf(stderr,"CONTROL supported_status=%d mask=%u pool=%u\n",status,mask,
        (unsigned)(VTCompressionSessionGetPixelBufferPool(session)!=NULL));
}

#include "compositor_capture.inc"

static void receiveTimestamp(int token,bool wasPresented) {
    uint64_t value=0;
    if (notify_get_state(token,&value)) return;
    unsigned number=(unsigned)(value>>52);
    if (!number || number>=FixtureSize) return;
    uint64_t now=fixtureNow();
    uint64_t time=(now&~FIXTURE_CLOCK_MASK)|(value&FIXTURE_CLOCK_MASK);
    if (time>now && time-now>FIXTURE_CLOCK_MASK/2) time-=FIXTURE_CLOCK_MASK+1;
    if (wasPresented) atomic_store(&fixtureData.frames[number].presented,time);
    else atomic_store(&fixtureData.frames[number].gpuEnd,time);
}

static int openFixture(void) {
    fixtureQueue=dispatch_queue_create("mios.marker-probe",DISPATCH_QUEUE_SERIAL);
    if (notify_register_check(FIXTURE_ACTIVE,&activeToken) || notify_register_check(FIXTURE_NONCE,&nonceToken) ||
        notify_register_dispatch(FIXTURE_GPU,&gpuToken,fixtureQueue,^(int token){receiveTimestamp(token,false);}) ||
        notify_register_dispatch(FIXTURE_PRESENT,&presentToken,fixtureQueue,^(int token){receiveTimestamp(token,true);})) return 1;
    for (unsigned tries=0;tries<32;++tries) {
        if (fixtureActive()) return 0;
        usleep(100000);
    }
    return 1;
}

extern int exportCapabilities(NSString *);

static int capabilityPhase(bool rebuild) {
    NSString *path=@"/var/tmp/mios-compositor-trial/capabilities.plist";
    if (rebuild && unlink(path.fileSystemRepresentation) && errno!=ENOENT) return 1;
    int previous=dup(STDOUT_FILENO), body[2];
    if (previous<0 || pipe(body) || dup2(body[1],STDOUT_FILENO)<0) return 1;
    close(body[1]);
    uint64_t before=fixtureNow();
    int status=exportCapabilities(path);
    uint64_t elapsed=fixtureNow()-before;
    if (dup2(previous,STDOUT_FILENO)<0) return 1;
    close(previous);
    MIOSWireCapabilities response;
    ssize_t size=read(body[0],&response,sizeof response);
    close(body[0]);
    if (status || size!=(ssize_t)sizeof response || response.version!=MIOS_CAPTURE_PROTOCOL || !response.count) return 1;
    fprintf(stderr,"CAPABILITY %llu %u\n",(unsigned long long)elapsed,response.count);
    return 0;
}

int main(int argc,char **argv) {
    @autoreleasepool {
        if (argc==2 && !strcmp(argv[1],"entry")) { printf("%llu\n",(unsigned long long)fixtureNow()); return 0; }
        if (argc!=3) return 2;
        bool hevc=!strcmp(argv[1],"hevc");
        if (!hevc && strcmp(argv[1],"h264")) return 2;
        marker=!strcmp(argv[2],"marker") || !strcmp(argv[2],"bypass");
        bypass=!strcmp(argv[2],"bypass");
        enumerated=!strcmp(argv[2],"enumerate");
        bool fresh=!strcmp(argv[2],"probe-cold"), cached=!strcmp(argv[2],"probe-cached");
        createOnly=!strcmp(argv[2],"create") || enumerated || fresh || cached;
        if (!marker && !createOnly && strcmp(argv[2],"clean")) return 2;
        alarm(12);
        if (!createOnly && openFixture()) { fprintf(stderr,"Fixture inactive\n"); return 3; }
        int control[2];
        if (pipe(control) || dup2(control[0],STDIN_FILENO)<0) return 2;
        close(control[0]);
        signal(SIGPIPE,SIG_IGN);
        uint64_t displayStarted=fixtureNow();
        const MIOSNativeDisplay *display=nativeDisplay();
        fprintf(stderr,"DISPLAY %llu\n",(unsigned long long)(fixtureNow()-displayStarted));
        if (!display || ((fresh || cached) && capabilityPhase(fresh))) return 2;
        MIOSCaptureSettings settings={.height=display->height,.fps=display->maximumFPS,.bitrate=41000000,.hevc=hevc};
        const int writer=control[1];
        if (!createOnly) dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_DEFAULT,0), ^{
            const uint64_t stop=CFSwapInt64HostToLittle(MIOS_CONSUMER_STOP);
            (void)write(writer,&stop,sizeof stop);
        });
        int result=captureSession(&settings);
        close(control[1]);
        for (unsigned index=0;index<sampleCount;++index) {
            struct Observation *o=&samples[index];
            unsigned presented=0, rendered=0;
            uint64_t timestamp=0, done=0;
            if (o->mark) {
                timestamp=atomic_load(&fixtureData.frames[o->mark].presented);
                done=atomic_load(&fixtureData.frames[o->mark].gpuEnd);
                for (unsigned frame=1;frame<FixtureSize;++frame) {
                    uint64_t p=atomic_load(&fixtureData.frames[frame].presented);
                    uint64_t g=atomic_load(&fixtureData.frames[frame].gpuEnd);
                    if (p && p<=o->arrival) presented=frame;
                    if (g && g<=o->arrival) rendered=frame;
                }
            }
            fprintf(stderr,"SAMPLE %llu %llu %llu %llu %llu %llu %llu %u %u %llu %llu %u %u %u %u\n",
                (unsigned long long)o->arrival,(unsigned long long)o->before,(unsigned long long)o->returned,
                (unsigned long long)o->output,(unsigned long long)o->exported,(unsigned long long)o->lockNS,
                (unsigned long long)o->mark,presented,rendered,(unsigned long long)timestamp,(unsigned long long)done,
                o->credits,(unsigned)o->busy,(unsigned)o->asynchronous,o->markerCheck);
        }
        unsigned renderedRecords=0,presentedRecords=0,lastObserved=0;
        for (unsigned number=1;number<FixtureSize;++number) {
            uint64_t ready=atomic_load(&fixtureData.frames[number].gpuEnd), shown=atomic_load(&fixtureData.frames[number].presented);
            if (ready) ++renderedRecords;
            if (shown) ++presentedRecords;
            if (ready || shown) lastObserved=number;
        }
        fprintf(stderr,"REFERENCE %u %u %u\n",lastObserved,renderedRecords,presentedRecords);
        fprintf(stderr,"POOL unique=%u\n",surfaceCount);
        if (!createOnly) {
            notify_cancel(activeToken); notify_cancel(nonceToken); notify_cancel(gpuToken); notify_cancel(presentToken);
        }
        return result;
    }
}

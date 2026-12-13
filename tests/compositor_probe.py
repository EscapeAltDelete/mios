from pathlib import Path
src = Path("native/capture.m").read_text()

def edit(old, new):
    global src
    assert src.count(old) == 1, old
    src = src.replace(old, new)

edit("extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);", """extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);""")
edit("    bool finished, dropped;","    bool finished, dropped;\n    struct Observation *observation;")
edit("        if (inFlight == 2 || submitting) {", """        struct Observation *observation=sampleCount < sizeof samples/sizeof *samples ? &samples[sampleCount++] : NULL;
        if (observation) {
            observation->arrival=arrival;
            observation->credits=inFlight;
            observation->busy=inFlight==2 || submitting;
            uint32_t id=IOSurfaceGetID(surface);
            unsigned slot=0;
            while (slot<surfaceCount && surfaces[slot]!=id) ++slot;
            if (slot==surfaceCount && surfaceCount<sizeof surfaces/sizeof *surfaces) surfaces[surfaceCount++]=id;
            if (marker && sampleCount%4==0) observation->mark=readMarker(image,observation);
        }
        if (bypass) { [condition unlock]; return; }
        if (inFlight == 2 || submitting) {""")
edit("        *frame = (MIOSEncodeFrame){0};","        *frame = (MIOSEncodeFrame){.observation=observation};")
edit("        VTEncodeInfoFlags information = 0;", """        if (observation) observation->before=frame->wire.encode_start_ns;
        VTEncodeInfoFlags information = 0;""")
edit("        uint64_t returned = settings->diagnostics ? nowNS() : 0;", """        uint64_t returned=nowNS();
        if (observation) {
            observation->returned=returned;
            observation->asynchronous=(information&kVTEncodeInfo_Asynchronous)!=0;
            observation->dropped=(information&kVTEncodeInfo_FrameDropped)!=0;
        }""")
edit("    frame->wire.encode_end_ns = nowNS();", """    frame->wire.encode_end_ns = nowNS();
    if (frame->observation) frame->observation->output=frame->wire.encode_end_ns;""")
edit("        int exportError = exportAccessUnit(sample, &frame->wire);", """        if (frame->observation) frame->observation->exported=nowNS();
        int exportError = exportAccessUnit(sample, &frame->wire);""")
edit("        } else ++completed;","        } else { ++completed; acknowledged=completed; }")
edit("    OSStatus status = VTCompressionSessionCreate(", """    uint64_t phase=nowNS();
    OSStatus listStatus=0;
    if (enumerated) {
        CFArrayRef catalog=NULL;
        listStatus=VTCopyVideoEncoderList(NULL,&catalog);
        if (catalog) CFRelease(catalog);
    }
    uint64_t create=nowNS();
    OSStatus status = VTCompressionSessionCreate(""")
edit("    if (status) { fprintf(stderr, \"Native hardware encoder creation: %d\\n\", status); return 1; }","""    uint64_t configured=nowNS();
    if (status) { fprintf(stderr, "Native hardware encoder creation: %d\\n", status); return 1; }""")
edit("    if (!status) status = VTCompressionSessionPrepareToEncodeFrames(receiver->session);","""    uint64_t prepare=nowNS();
    if (!status) status = VTCompressionSessionPrepareToEncodeFrames(receiver->session);
    uint64_t validated=nowNS();""")
edit("    FigScreenCaptureConfiguration *configuration =", """    fprintf(stderr,"ENCODER %llu %llu %llu %llu %llu %d\\n",(unsigned long long)(create-phase),
        (unsigned long long)(configured-create),(unsigned long long)(prepare-configured),
        (unsigned long long)(validated-prepare),(unsigned long long)(nowNS()-validated),listStatus);
    if (createOnly) {probeProperties(receiver->session); return 0;}
    FigScreenCaptureConfiguration *configuration =""")
edit("configuration.includePrivateContent = YES;", "configuration.includePrivateContent = NO;")
edit("    settings->sequence = receiver->sequenceBase + receiver->submitted;", """    settings->sequence = receiver->sequenceBase + receiver->submitted;
    fprintf(stderr,"COUNTS %llu %llu %llu %llu %llu %llu\\n",
        (unsigned long long)receiver->callbacks,(unsigned long long)receiver->submitted,
        (unsigned long long)receiver->completed,(unsigned long long)receiver->skippedCredits,
        (unsigned long long)receiver->skippedSubmitting,(unsigned long long)receiver->encoderDropped);""")
Path("out/compositor_capture.inc").write_text(src)

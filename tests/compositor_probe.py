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
        (void)exportAccessUnit;
        int exportError=0;""")
edit("        } else ++completed;","        } else { ++completed; acknowledged=completed; }")
edit("configuration.includePrivateContent = YES;", "configuration.includePrivateContent = NO;")
edit("    settings->sequence = receiver->sequenceBase + receiver->submitted;", """    settings->sequence = receiver->sequenceBase + receiver->submitted;
    fprintf(stderr,"COUNTS %llu %llu %llu %llu %llu %llu\\n",
        (unsigned long long)receiver->callbacks,(unsigned long long)receiver->submitted,
        (unsigned long long)receiver->completed,(unsigned long long)receiver->skippedCredits,
        (unsigned long long)receiver->skippedSubmitting,(unsigned long long)receiver->encoderDropped);""")
edit('if (returned) fprintf(stderr, "MIOS_SUBMIT', 'if (settings->diagnostics && returned) fprintf(stderr, "MIOS_SUBMIT')
Path("out/compositor_capture.inc").write_text(src)
caps = Path("native/capabilities.m").read_text()
caps = caps.replace("bool createHardwareEncoder(", "extern bool trialStandardH264;\nbool createHardwareEncoder(")
caps = caps.replace("bool lowLatency = mode.codec == kCMVideoCodecType_H264;", "bool lowLatency = mode.codec == kCMVideoCodecType_H264 && !trialStandardH264;")
caps = caps.replace("@((unsigned)mode.bitrate), !lowLatency)", "@((unsigned)mode.bitrate), mode.codec == kCMVideoCodecType_HEVC)")
Path("out/compositor_capabilities.m").write_text(caps)

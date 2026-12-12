
from pathlib import Path
src=Path("native/capture.m").read_text().replace("""    configuration.size = receiver->visibleWidth == receiver->outputWidth && height == receiver->outputHeight ?
        (CGSize){receiver->visibleWidth, height} : (CGSize){display->width, display->height};
    configuration.pixelFormat = sourceFormat;""", """    configuration.size = (CGSize){display->width, display->height}; configuration.pixelFormat = sourceFormat;""")
def replace(before, after):
    global src
    assert src.count(before)==1, before
    src=src.replace(before,after)

replace("    CMSampleBufferRef encoded;","    CMSampleBufferRef encoded;\n    CVPixelBufferRef trialImage;")
replace("        if (frames[i].source) CFRelease(frames[i].source);","        if (frames[i].source) CFRelease(frames[i].source);\n        if (frames[i].trialImage) CVPixelBufferRelease(frames[i].trialImage);")
replace("        ++inFlight;\n        submitting = true;",'''        struct Measurement *trial = submitted <= sizeof measurements/sizeof *measurements ? &measurements[submitted-1] : NULL;
        if (trial) *trial = (struct Measurement){.arrival=arrival,.credits=inFlight,.before=-1,.after=-1};
        ++inFlight;
        submitting = true;''')
replace("        frame->wire.encode_start_ns = nowNS();",'''        if (frame->wire.sequence == sequenceBase) trialLayout(session,image);
        CVPixelBufferRef copied = NULL;
        if (!colorStatus && trialCopy) {
            colorStatus = trialCopyBuffer(session,image,&copied);
            if (!colorStatus) frame->trialImage=CVPixelBufferRetain(copied);
        }
        if (trial && trialPending) {
            const uint64_t before=nowNS();
            trial->before=pending(session);
            trial->queryBefore=nowNS()-before;
        }
        frame->wire.encode_start_ns = nowNS();
        if (trial) trial->start=frame->wire.encode_start_ns;''')
replace("VTCompressionSessionEncodeFrame(session, image, pts,", "VTCompressionSessionEncodeFrame(session, copied ? copied : image, pts,")
replace("        uint64_t returned = settings->diagnostics ? nowNS() : 0;",'''        uint64_t returned = nowNS();
        if (trial) {
            trial->returned=returned;
            if (trialPending) { trial->after=pending(session); trial->queryAfter=nowNS()-returned; }
        }
        if (copied) CVPixelBufferRelease(copied);''')
replace("            if (frame->source) { CFRelease(frame->source); frame->source = NULL; }","            if (frame->source) { CFRelease(frame->source); frame->source = NULL; }\n            if (frame->trialImage) { CVPixelBufferRelease(frame->trialImage); frame->trialImage = NULL; }")
replace("    bool cancelled = frame->finished;","""    CVPixelBufferRef trialImage=frame->trialImage;
    frame->trialImage=NULL;
    const uint64_t trialIndex=frame->wire.sequence-sequenceBase;
    if (trialIndex<sizeof measurements/sizeof *measurements && !status && !(flags&kVTEncodeInfo_FrameDropped) && sample)
        measurements[trialIndex].output=frame->wire.encode_end_ns;
    bool cancelled = frame->finished;""")
replace("    if (source) CFRelease(source);","    if (source) CFRelease(source);\n    if (trialImage) CVPixelBufferRelease(trialImage);")
replace("        int exportError = exportAccessUnit(sample, &frame->wire);",
    "        if (trialQuality) verifyFixture(sample);\n        int exportError = exportAccessUnit(sample, &frame->wire);")
replace("        } else ++completed;","        } else { ++completed; acknowledged=completed; }")
replace("bool hevc = settings->hevc, lowLatency = !hevc;","bool hevc = settings->hevc, lowLatency = !hevc || trialLowLatency;")
replace("    configuration.size = (CGSize){display->width, display->height}; configuration.pixelFormat = sourceFormat;",'''    configuration.size = trialScaled ? (CGSize){receiver->visibleWidth, receiver->visibleHeight} : (CGSize){display->width, display->height};
    configuration.pixelFormat = sourceFormat;
    unsigned configCount=0;
    objc_property_t *configProperties=class_copyPropertyList([configuration class],&configCount);
    for (unsigned i=0;i<configCount;++i) fprintf(stderr,"CONFIG name=%s\\n",property_getName(configProperties[i]));
    free(configProperties);
    unsigned methodCount=0;
    Method *methods=class_copyMethodList([configuration class],&methodCount);
    for (unsigned i=0;i<methodCount;++i) {
        const char *name=sel_getName(method_getName(methods[i]));
        if (!strncmp(name,"set",3)) fprintf(stderr,"SETTER name=%s\\n",name);
    }
    free(methods);''')
replace("configuration.imagePoolSize = 3; configuration.includePrivateContent = YES;", "configuration.imagePoolSize = 3; configuration.includePrivateContent = NO;")
replace("    settings->sequence = receiver->sequenceBase + receiver->submitted;",'''    settings->sequence = receiver->sequenceBase + receiver->submitted;
    fprintf(stderr,"COUNTS callbacks=%llu submitted=%llu completed=%llu credit_skips=%llu submit_skips=%llu dropped=%llu\\n",
        (unsigned long long)receiver->callbacks,(unsigned long long)receiver->submitted,(unsigned long long)receiver->completed,
        (unsigned long long)receiver->skippedCredits,(unsigned long long)receiver->skippedSubmitting,(unsigned long long)receiver->encoderDropped);''')
Path("out/device_encoder_capture.inc").write_text(src)

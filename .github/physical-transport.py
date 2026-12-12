
"""Materialize previously reviewed relay experiments for the physical build only."""
from pathlib import Path
import subprocess
import sys
import tempfile

def change(path, fn):
    path=Path(path)
    path.write_text(fn(path.read_text()))

def one(s,a,b):
    if s.count(a)!=1: raise RuntimeError(a)
    return s.replace(a,b)

def donor(rev,path):
    return subprocess.check_output(["git","show",rev+":"+path],encoding="utf-8")

root=Path.cwd()
with tempfile.TemporaryDirectory() as work:
    lab=Path(work)
    for name in ("common/rtp.h","native/service.mm",".github/dependencies.py"):
        target=lab/name
        target.parent.mkdir(exist_ok=True,parents=True)
        target.write_bytes((root/name).read_bytes())
    subprocess.run([sys.executable,"-c",donor("5bf60a5","tests/rtp_candidate.py")],cwd=lab,check=True)
    subprocess.run([sys.executable,"-c",donor("bb3f514","tests/relay_lab.py"),work],cwd=lab,check=True)
    byte=(lab/"common/rtp.h").read_text()
    stream=(lab/"byte-stream.inc").read_text()

def rtp(s):
    candidate=byte[byte.index("class RTPSender {"):byte.index("class KeyframeRetry")].replace("RTPSender","ByteRTPSender")
    s=one(s,"class KeyframeRetry",candidate+"class KeyframeRetry")
    s=one(s,"    bool initialized = false, keyframe = false;","    bool initialized = false, keyframe = false, byteVideo = false;")
    s=one(s,"    bool hasExternalStorage() const", "    void setByteVideo(bool value) { byteVideo = value; }\n    bool hasExternalStorage() const")
    s=one(s,"        if (!parts || index >= parts || parts > bytes) return false;",'''        if (!parts || index >= parts || parts > bytes) return false;
        if (byteVideo) {
            unsigned offset = static_cast<unsigned>(packet[16 + metadataSize]) << 24 | static_cast<unsigned>(packet[17 + metadataSize]) << 16 |
                static_cast<unsigned>(packet[18 + metadataSize]) << 8 | packet[19 + metadataSize];
            uint32_t codec;
            std::memcpy(&codec, packet + 16 + offsetof(MIOSWireFrame, codec), sizeof codec);
            unsigned limit = ByteRTPSender::payloadLimit;
            if (audio || parts != (bytes + limit - 1) / limit || offset != index * limit ||
                static_cast<unsigned>(length) - header != std::min(limit, bytes - offset) ||
                (packet[1] & 127) != 99 || ((packet[1] & 128) != 0) != (index + 1 == parts) ||
                (codec != MIOS_CODEC_H264 && codec != MIOS_CODEC_HEVC)) return false;
        }''')
    s=one(s,"received.assign(parts, false); ranges.resize(parts);","received.assign(parts, false); if (!byteVideo) ranges.resize(parts);")
    a="        const auto *payload = packet + header; unsigned size = static_cast<unsigned>(length) - header;"
    s=one(s,a,a+'''
        if (byteVideo) {
            std::memcpy(data() + metadataSize + offset, payload, size);
            received[index] = true;
            return ++count == parts;
        }''')
    return s
change("common/rtp.h",rtp)
change("common/protocol.h",lambda s: one(s,"#define MIOS_CONSUMER_KEYFRAME","#define MIOS_TRANSPORT_TRIAL (UINT64_MAX - UINT64_C(8))\n#define MIOS_CONSUMER_KEYFRAME"))
change("native/relay.h",lambda s: one(s,"    const unsigned char *data() const","    size_t available() const { return end - begin; }\n    size_t allocated() const { return capacity; }\n    const unsigned char *data() const"))

def service(s):
    s=one(s,"int udp, SSL *dtls) {\n    int pipes", "int udp, SSL *dtls, NSString *state) {\n    int pipes")
    s=one(s,"    char *arguments[] = {const_cast<char *>(executable), const_cast<char *>(mode), NULL};",'''    NSString *probeDirectory = [state stringByAppendingPathComponent:@"physical-transport"];
    const char *probePath = channel == MIOS_VIDEO && access(probeDirectory.fileSystemRepresentation, W_OK) == 0 ?
        probeDirectory.fileSystemRepresentation : nullptr;
    char *arguments[] = {const_cast<char *>(executable), const_cast<char *>(mode), const_cast<char *>(probePath), NULL};''')
    s=one(s,"bridge(tls, socket, executable, request[1], udp, dtls);","bridge(tls, socket, executable, request[1], udp, dtls, state);")
    s=one(s,"    size_t sent = 0, written = 0;",'''    size_t sent = 0, written = 0;
    MIOSWireFrame activeFrame{};
    unsigned nextFragment = 0, trialMode = 0;
    bool frameActive = false, frameDelivered = true;
    uint64_t frameSendBegin = 0, firstSend = 0;
    struct Sample { uint64_t sequence, first, final; unsigned bytes; bool ok; };
    std::array<Sample, 1024> trials;
    unsigned trialCount = 0, blockedCount = 0;
    uint64_t cpuBegin = 0, wallBegin = 0, blockedAt = 0, blockedTotal = 0, blockedMax = 0;
    size_t maxMedia = 0;
    std::unique_ptr<ByteRTPSender> byteSender;
    auto recordSend = [&](uint64_t seq, unsigned bytes, uint64_t first, uint64_t last, bool ok) {
        if (probePath && trialCount < trials.size()) trials[trialCount++] = {seq,first,last,bytes,ok};
    };''')
    s=one(s,"        while (!terminateService && (outputOpen || errorsOpen || sent < outgoing.size)) {",'''        while (!terminateService && (outputOpen || errorsOpen || sent < outgoing.size)) {
            const bool independent = trialMode == 1 && !startup && !relayDiagnostics;''')
    s=one(s,"{outputOpen ? output : -1, static_cast<short>(sent == outgoing.size ? POLLIN : 0)",
        "{outputOpen ? output : -1, static_cast<short>(sent == outgoing.size || independent ? POLLIN : 0)")
    s=one(s,"                            if (value > UINT64_MAX - 16) incoming.insert",'''                            if (probePath && value <= MIOS_TRANSPORT_TRIAL && value >= MIOS_TRANSPORT_TRIAL - 3 && !wallBegin) {
                                trialMode = static_cast<unsigned>(MIOS_TRANSPORT_TRIAL - value);
                                if (trialMode >= 2) byteSender = std::make_unique<ByteRTPSender>(*security);
                                cpuBegin = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
                                wallBegin = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                            } else if (value > UINT64_MAX - 16) incoming.insert''')
    a='''                if (count > 0) sent += static_cast<size_t>(count);
                else require(SSL_get_error(tls, count) == SSL_ERROR_WANT_READ || SSL_get_error(tls, count) == SSL_ERROR_WANT_WRITE, "Write native service record");'''
    b='''                if (count > 0) sent += static_cast<size_t>(count);
                else {
                    int sslError = SSL_get_error(tls, count);
                    require(sslError == SSL_ERROR_WANT_READ || sslError == SSL_ERROR_WANT_WRITE, "Write native service record");
                }
                if (wallBegin) {
                    MIOSRecord header;
                    std::memcpy(&header, outgoing.bytes.data(), sizeof header);
                    if (header.type == MIOS_STATUS && sent < outgoing.size && !blockedAt) {
                        ++blockedCount; blockedAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    }
                    if (blockedAt && sent == outgoing.size) {
                        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - blockedAt;
                        blockedTotal += elapsed; blockedMax = std::max(blockedMax, elapsed); blockedAt = 0;
                    }
                }'''
    s=one(s,a,b)
    s=one(s,"            for (unsigned index = 2; index < 4 && sent == outgoing.size; ++index) {",'''            for (unsigned index = 2; index < 4; ++index) {
                bool preserveOutgoing = sent < outgoing.size;
                if (preserveOutgoing && !(index == 2 && independent)) continue;''')
    s=one(s,"                outgoing.reset(); sent = 0;","                if (!preserveOutgoing) { outgoing.reset(); sent = 0; }")
    a="                while (!startup && !formatRemaining) {\n"
    section=stream.split(a,1)[1].split("                    size_t frameSize = media.frameSize();",1)[0]
    section=section.replace("if (channel == MIOS_VIDEO && dtls)","if (trialMode == 3)",1)
    section=section.replace("sender->sendFragments","byteSender->sendFragments")
    section="\n".join(line for line in section.splitlines() if "LAB_START" not in line and "LAB_SEND" not in line)+"\n"
    section=section.replace("frameActive = frameDelivered = true;","frameActive = frameDelivered = true; firstSend = 0;")
    section="\n".join("                                firstSend = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);" if "LAB_FIRST" in line else line for line in section.splitlines())+"\n"
    section=section.replace("                            command(activeFrame.sequence);","                            recordSend(activeFrame.sequence,activeFrame.bytes,firstSend,end,frameDelivered);\n                            command(activeFrame.sequence);")
    s=one(s,a,"                if (wallBegin) maxMedia = std::max(maxMedia,media.allocated());\n"+a+section)
    s=one(s,"                        bool delivered;\n                        if (datagrams) {",'''                        bool delivered;
                        if (channel == MIOS_VIDEO) firstSend = 0;
                        if (datagrams) {''')
    a='''                            delivered = sender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, datagrams->packets,
                                [&](RTPSender::Datagram *, const int *lengths, unsigned count) {
                                    return datagrams->send(udp, sendBatch, lengths, count);
                                });'''
    b='''                            auto writeBatch = [&](RTPSender::Datagram *, const int *lengths, unsigned count) {
                                bool ok = datagrams->send(udp, sendBatch, lengths, count);
                                if (ok && wallBegin && !firstSend) firstSend = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                                return ok;
                            };
                            delivered = byteSender ?
                                byteSender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, datagrams->packets, writeBatch) :
                                sender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, datagrams->packets, writeBatch);'''
    s=one(s,a,b)
    a='''                            delivered = sender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, [&](const void *p, int n) {
                                ssize_t result = send(udp, p, static_cast<size_t>(n), 0);
                                if (result == n) return true;
                                socketError = result < 0 ? errno : EIO;
                                return false;
                            });'''
    b='''                            auto writeOne = [&](const void *p, int n) {
                                ssize_t result = send(udp, p, static_cast<size_t>(n), 0);
                                if (result == n) {
                                    if (wallBegin && !firstSend) firstSend = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                                    return true;
                                }
                                socketError = result < 0 ? errno : EIO;
                                return false;
                            };
                            delivered = byteSender ?
                                byteSender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, writeOne) :
                                sender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, writeOne);'''
    s=one(s,a,b)
    s=one(s,"                            command(seq);","                            if (wallBegin) recordSend(seq,payloadSize,firstSend,clock_gettime_nsec_np(CLOCK_UPTIME_RAW),delivered);\n                            command(seq);")
    a="    if (networkOpen) {\n        uint32_t code"
    b='''    if (wallBegin) {
        uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - cpuBegin;
        uint64_t wall = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - wallBegin;
        NSString *file = [probeDirectory stringByAppendingPathComponent:[NSString stringWithFormat:@"relay-%d.txt", child]];
        if (FILE *f = std::fopen(file.fileSystemRepresentation,"wx")) {
            std::fprintf(f,"RELAY mode=%u cpu_ns=%llu wall_ns=%llu blocks=%u blocked_ns=%llu blocked_max_ns=%llu capacity=%zu batch=%u\\n",
                trialMode,(unsigned long long)cpu,(unsigned long long)wall,blockedCount,(unsigned long long)blockedTotal,
                (unsigned long long)blockedMax,maxMedia,datagrams ? udpBatchSize : 1);
            for (unsigned i=0;i<trialCount;++i) {
                auto &r=trials[i];
                std::fprintf(f,"SEND %llu %llu %llu %u %u\\n",(unsigned long long)r.sequence,(unsigned long long)r.first,
                    (unsigned long long)r.final,r.bytes,(unsigned)r.ok);
            }
            std::fclose(f);
        }
    }
    if (networkOpen) {
        uint32_t code'''
    return one(s,a,b)
change("native/service.mm",service)
change("native/app.m",lambda s: one(s,'''        if (argc != 2 || strcmp(argv[1], "--stream")) {''','''        if (argc == 3 && !strcmp(argv[1], "--stream")) {
            if (setenv("MIOS_CAPTURE_TRIAL",argv[2],1)) return 1;
            argc=2;
        }
        if (argc != 2 || strcmp(argv[1], "--stream")) {'''))
def capture(s):
    s=one(s,"    bool finished, dropped;","    bool finished, dropped;\n    unsigned trialCredits;")
    s=one(s,"    int32_t error;\n}","""    int32_t error;
    const char *trialPath;
    struct { uint64_t seq, arrival, start, end; unsigned credits; } trialFrames[1024];
    unsigned trialCount;
}""")
    s=one(s,"        ++inFlight;","        frame->trialCredits=inFlight;\n        ++inFlight;")
    s=one(s,"        uint64_t exportBegin = settings->diagnostics ? nowNS() : 0;","        uint64_t exportBegin = settings->diagnostics || trialPath ? nowNS() : 0;")
    a="        uint32_t exportedBytes = frame->wire.bytes;"
    s=one(s,a,a+'''
        if (trialPath && !exportError && trialCount < sizeof trialFrames/sizeof *trialFrames) {
            unsigned i=trialCount++;
            trialFrames[i].seq=exportedSequence; trialFrames[i].arrival=frame->wire.arrival_ns;
            trialFrames[i].start=exportBegin; trialFrames[i].end=exportEnd; trialFrames[i].credits=frame->trialCredits;
        }''')
    s=one(s,"        if (exportBegin) fprintf(stderr,","        if (settings->diagnostics) fprintf(stderr,")
    s=one(s,"    receiver->settings = settings;","    receiver->settings = settings;\n    receiver->trialPath=getenv(\"MIOS_CAPTURE_TRIAL\");")
    a="    settings->sequence = receiver->sequenceBase + receiver->submitted;"
    s=one(s,a,a+'''
    if (receiver->trialPath) {
        NSString *name=[NSString stringWithFormat:@"%s/capture-%d.txt",receiver->trialPath,getpid()];
        FILE *f=fopen(name.fileSystemRepresentation,"a");
        if (f) {
            fprintf(f,"CAPTURE codec=%u width=%u height=%u fps=%u bitrate=%u callbacks=%llu submitted=%llu completed=%llu credited=%llu credit_skips=%llu submit_skips=%llu dropped=%llu\\n",
                receiver->codec,receiver->visibleWidth,receiver->visibleHeight,fps,bitrate,(unsigned long long)receiver->callbacks,
                (unsigned long long)receiver->submitted,(unsigned long long)receiver->completed,(unsigned long long)receiver->acknowledged,
                (unsigned long long)receiver->skippedCredits,(unsigned long long)receiver->skippedSubmitting,(unsigned long long)receiver->encoderDropped);
            for (unsigned i=0;i<receiver->trialCount;++i) {
                const __typeof__(receiver->trialFrames[0]) *r=&receiver->trialFrames[i];
                fprintf(f,"EXPORT %llu %llu %llu %llu %u\\n",(unsigned long long)r->seq,(unsigned long long)r->arrival,
                    (unsigned long long)r->start,(unsigned long long)r->end,r->credits);
            }
            fclose(f);
        }
    }''')
    return s
change("native/capture.m",capture)
change("windows/transport.h",lambda s: one(s,"    void setVideoStorage(","    void setTransportTrial(unsigned variant) {\n        receiver->setByteVideo(variant >= 2);\n        uint64_t selector = MIOS_TRANSPORT_TRIAL - variant;\n        write(&selector, sizeof selector);\n    }\n    void setVideoStorage("))
def windows(s):
    s=one(s,"                stream.write(modeMessage, sizeof modeMessage);",'''                wchar_t trial[2]{};
                const bool physicalTrial = GetEnvironmentVariableW(L"MIOS_PHYSICAL_TRANSPORT", trial, 2) == 1 &&
                    trial[0] >= L'0' && trial[0] <= L'3';
                if (physicalTrial && !prefs.usb) stream.setTransportTrial(static_cast<unsigned>(trial[0] - L'0'));
                stream.write(modeMessage, sizeof modeMessage);''')
    s=one(s,"const bool diagnostics = TraceLoggingProviderEnabled(trace, 5, 0);","const bool diagnostics = !physicalTrial && TraceLoggingProviderEnabled(trace, 5, 0);")
    return s
change("windows/mios.cpp",windows)
change("windows/runtime.cpp",lambda s: one(s,"        PWSTR downloads = nullptr;",'''        wchar_t trial[MAX_PATH];
        const DWORD length = GetEnvironmentVariableW(L"MIOS_TEST_DIRECTORY", trial, MAX_PATH);
        if (length && length < MAX_PATH) return std::filesystem::path(trial);
        PWSTR downloads = nullptr;'''))

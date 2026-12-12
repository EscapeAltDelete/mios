from pathlib import Path
import sys
root=Path(sys.argv[1])
s=Path("native/service.mm").read_text()
shared=s[s.index("static volatile sig_atomic_t terminateService"):s.index("// Foreground UIKit pairing")]
bridge=s[s.index("// The private Darwin socket ABI"):s.index("static void connection(")]
bridge=bridge.replace("command(seq);",'''std::fprintf(stderr,"LAB_SEND %llu %llu\\n",(unsigned long long)seq,(unsigned long long)clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
                            command(seq);''')
(root/"bridge.inc").write_text(shared+bridge)
old='''            if (fds[1].revents & (POLLOUT | POLLERR)) {
                ssize_t count = write(input, incoming.data() + written, incoming.size() - written);
                if (count > 0) { written += static_cast<size_t>(count); if (written == incoming.size()) { incoming.clear(); written = 0; } }
                else require(errno == EINTR || errno == EAGAIN, "Write native worker command");
            }'''
assert bridge.count(old)==1
body=old[old.index("                ssize_t"):old.rindex("            }")]
helper='''    auto flushCommands = [&] {
        if (input < 0 || written == incoming.size()) return;
'''+body+'''    };
'''
bridge=bridge.replace(old,'''            if (fds[1].revents & (POLLOUT | POLLERR)) flushCommands();''')
bridge=bridge.replace("    try {\n        while (!terminateService",helper+"    try {\n        while (!terminateService",1)
bridge=bridge.replace("if (!delivered) command(MIOS_CONSUMER_KEYFRAME);","if (!delivered) command(MIOS_CONSUMER_KEYFRAME);\n                            flushCommands();",1)
(root/"immediate.inc").write_text(shared+bridge)
deps=Path(".github/dependencies.py").read_text()
deps=deps.replace("'ios64-xcrun'","'darwin64-arm64-cc'").replace("'-miphoneos-version-min=17.0'","'-mmacosx-version-min=15.0'")
deps=deps.replace("'-DCMAKE_SYSTEM_NAME=iOS', '-DCMAKE_OSX_ARCHITECTURES=arm64', '-DCMAKE_OSX_SYSROOT=iphoneos',\n                '-DCMAKE_OSX_DEPLOYMENT_TARGET=17.0',","'-DCMAKE_OSX_ARCHITECTURES=arm64', '-DCMAKE_OSX_SYSROOT=macosx',\n                '-DCMAKE_OSX_DEPLOYMENT_TARGET=15.0',")
(root/"dependencies.py").write_text(deps)

# Instrument first and final actual successful UDP sends. Read worker's monotonic start timestamp from header.
def traced(s):
    old='''MIOSWireFrame frame; std::memcpy(&frame, frameData, sizeof frame); codec = frame.codec;'''
    assert s.count(old)==1
    s=s.replace(old,old+'''
                            std::fprintf(stderr,"LAB_START %llu %llu\\n",(unsigned long long)frame.sequence,(unsigned long long)frame.arrival_ns);''')
    s=s.replace("bool delivered;\n                        if (datagrams)", "bool delivered; bool firstBatch = true;\n                        if (datagrams)")
    old="return datagrams->send(udp, sendBatch, lengths, count);"
    assert s.count(old)==1
    s=s.replace(old,'''bool ok = datagrams->send(udp, sendBatch, lengths, count);
                                    if (ok && firstBatch && channel == MIOS_VIDEO) {
                                        std::fprintf(stderr,"LAB_FIRST %llu %llu\\n",(unsigned long long)seq,(unsigned long long)clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
                                        firstBatch = false;
                                    }
                                    return ok;''')
    old="if (result == n) return true;"
    assert s.count(old)==1
    s=s.replace(old,'''if (result == n) {
                                    if (firstBatch && channel == MIOS_VIDEO) {
                                        std::fprintf(stderr,"LAB_FIRST %llu %llu\\n",(unsigned long long)seq,(unsigned long long)clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
                                        firstBatch = false;
                                    }
                                    return true;
                                }''')
    return s
base=traced((root/"bridge.inc").read_text())
(root/"bridge.inc").write_text(base)
(root/"byte-full.inc").write_text(base)
# Permit video UDP read progress during a pending, bounded TLS output record.
# Startup and diagnostics still require ordered status handling.
independent="(dtls && channel == MIOS_VIDEO && !startup && !relayDiagnostics)"
separated=base.replace("static_cast<short>(sent == outgoing.size ? POLLIN : 0), 0},\n                {errorsOpen",f"static_cast<short>(sent == outgoing.size || {independent} ? POLLIN : 0), 0}},\n                {{errorsOpen",1)
assert separated!=base
separated=separated.replace("for (unsigned index = 2; index < 4 && sent == outgoing.size; ++index) {",f'''for (unsigned index = 2; index < 4; ++index) {{
                bool preserveOutgoing = sent < outgoing.size;
                if (preserveOutgoing && !(index == 2 && {independent})) continue;''')
separated=separated.replace("outgoing.reset(); sent = 0;","if (!preserveOutgoing) { outgoing.reset(); sent = 0; }")
(root/"separated.inc").write_text(separated)
# Streaming variant retains existing status/command logic and bounded read storage.
# Audio uses the unmodified complete-block path. No credit before all bytes have been consumed.
stream=base.replace("size_t sent = 0, written = 0;",'''size_t sent = 0, written = 0;
    MIOSWireFrame activeFrame{};
    unsigned nextFragment = 0;
    bool frameActive = false, frameDelivered = true;
    uint64_t frameSendBegin = 0;''')
needle="                while (!startup && !formatRemaining) {\n"
assert stream.count(needle)==1
stream=stream.replace(needle,needle+'''                    if (channel == MIOS_VIDEO && dtls) {
                        if (!frameActive) {
                            if (media.available() < sizeof activeFrame) break;
                            std::memcpy(&activeFrame, media.data(), sizeof activeFrame);
                            media.consume(sizeof activeFrame);
                            if (activeFrame.magic == MIOS_BOUNDARY_MAGIC) {
                                require(!activeFrame.bytes,"Invalid video boundary"); continue;
                            }
                            require(activeFrame.magic == MIOS_FRAME_MAGIC && activeFrame.bytes &&
                                activeFrame.bytes <= MIOS_MAX_ACCESS_UNIT && (activeFrame.bytes+999)/1000 <= 65535 &&
                                (activeFrame.codec == MIOS_CODEC_H264 || activeFrame.codec == MIOS_CODEC_HEVC), "Invalid video frame");
                            nextFragment = 0; frameActive = frameDelivered = true;
                            frameSendBegin = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                            std::fprintf(stderr,"LAB_START %llu %llu\\n",(unsigned long long)activeFrame.sequence,(unsigned long long)activeFrame.arrival_ns);
                        }
                        unsigned total = (activeFrame.bytes + 999)/1000;
                        unsigned count = std::min(datagrams ? udpBatchSize : 1u,total-nextFragment);
                        unsigned needed = std::min(count*1000u,activeFrame.bytes-nextFragment*1000u);
                        if (media.available() < needed) break;
                        auto transmit = [&](auto &packets, auto write) {
                            return sender->sendFragments(&activeFrame,sizeof activeFrame,media.data(),activeFrame.bytes,activeFrame.codec,
                                static_cast<uint32_t>(activeFrame.presentation_ns/100000*9),nextFragment,count,packets,write);
                        };
                        if (frameDelivered) {
                            if (datagrams) frameDelivered=transmit(datagrams->packets,[&](auto *,const int *lengths,unsigned n) {
                                return datagrams->send(udp,sendBatch,lengths,n);
                            });
                            else {
                                std::array<RTPSender::Datagram,1> scalar;
                                frameDelivered=transmit(scalar,[&](auto *p,const int *lengths,unsigned) {
                                    return send(udp,p[0].data(),static_cast<size_t>(lengths[0]),0)==lengths[0];
                                });
                            }
                            if (frameDelivered && !nextFragment)
                                std::fprintf(stderr,"LAB_FIRST %llu %llu\\n",(unsigned long long)activeFrame.sequence,(unsigned long long)clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
                        }
                        media.consume(needed);nextFragment+=count;
                        if (nextFragment == total) {
                            uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                            std::fprintf(stderr,"LAB_SEND %llu %llu\\n",(unsigned long long)activeFrame.sequence,(unsigned long long)end);
                            command(activeFrame.sequence);
                            if(!frameDelivered)command(MIOS_CONSUMER_KEYFRAME);
                            if (relayDiagnostics && !statusLineOpen) {
                                char timing[relayTimingLineSize];
                                int length = std::snprintf(timing,sizeof timing,
                                    "MIOS_RELAY {\\\"sequence\\\":%llu,\\\"begin_ns\\\":%llu,\\\"end_ns\\\":%llu,\\\"delivered\\\":%u}\\n",
                                    (unsigned long long)activeFrame.sequence,(unsigned long long)frameSendBegin,(unsigned long long)end,(unsigned)frameDelivered);
                                require(length>0&&static_cast<size_t>(length)<sizeof timing,"Format media relay timing failed");
                                outgoing.appendStatus(timing,static_cast<unsigned>(length));
                            }
                            frameActive = false;
                        }
                        continue;
                    }
''')
(root/"byte-stream.inc").write_text(stream)

combined=stream.replace("static_cast<short>(sent == outgoing.size ? POLLIN : 0), 0},\n                {errorsOpen",f"static_cast<short>(sent == outgoing.size || {independent} ? POLLIN : 0), 0}},\n                {{errorsOpen",1)
assert combined!=stream
combined=combined.replace("for (unsigned index = 2; index < 4 && sent == outgoing.size; ++index) {",f'''for (unsigned index = 2; index < 4; ++index) {{
                bool preserveOutgoing = sent < outgoing.size;
                if (preserveOutgoing && !(index == 2 && {independent})) continue;''')
combined=combined.replace("outgoing.reset(); sent = 0;","if (!preserveOutgoing) { outgoing.reset(); sent = 0; }")
# Test-only forced batch failure before protection of the second batch of frame 5.
# Retain the first batch and drain the unsent tail, then request one recovery keyframe.
old='''                        if (frameDelivered) {
                            if (datagrams)'''
assert combined.count(old)==1
combined=combined.replace(old,'''                        if (frameDelivered && activeFrame.sequence == 5 && nextFragment == udpBatchSize &&
                            getenv("MIOS_LAB_FAILURE") && !std::strcmp(getenv("MIOS_LAB_FAILURE"),"1")) frameDelivered = false;
'''+old)
(root/"combined.inc").write_text(combined)

# Assert that a partial unit cannot emit a credit on cancellation.
combined=combined.replace("auto command = [&](uint64_t value) {","auto command = [&](uint64_t value) {\n        if (getenv(\"MIOS_LAB_CANCEL\") && !std::strcmp(getenv(\"MIOS_LAB_CANCEL\"),\"1\")) require(false,\"Unexpected credit during partial cancellation\");")
(root/"combined.inc").write_text(combined)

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

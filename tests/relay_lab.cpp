// Real native relay with synthetic media, temporary identities and local sockets.
#include "../common/tls.h"
#include "../common/rtp.h"
#include "../native/relay.h"
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <unistd.h>
#include <dlfcn.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <time.h>
extern char **environ;
#include "bridge.inc"

static uint64_t ns() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void exact(int fd, void *data, size_t size, bool writing) {
    auto *p=static_cast<unsigned char *>(data);
    while(size) {
        ssize_t n=writing?write(fd,p,size):read(fd,p,size);
        if(n<0&&errno==EINTR)continue;
        require(n>0,"Synthetic worker pipe I/O");
        p+=n;size-=static_cast<size_t>(n);
    }
}
static void payload(std::vector<unsigned char>& b) {
    std::fill(b.begin(),b.end(),0x55);
    for(unsigned i=0;i<8;++i) {
        size_t at=i*b.size()/8;
        std::memcpy(b.data()+at,"\0\0\0\1",4);
        b[at+4]=0x65;
    }
}
static constexpr unsigned units=16, size=469000;
static const uint64_t controls[]={MIOS_CONSUMER_MODE,MIOS_CODEC_H264,2160,60,41000000,MIOS_CONSUMER_CLOCK,1234,MIOS_CONSUMER_RESOURCES};
static bool failureMode() {const char *v=getenv("MIOS_LAB_FAILURE");return v&&!std::strcmp(v,"1");}
static int worker() {
    bool pressure=getenv("MIOS_LAB_PRESSURE")&&std::strcmp(getenv("MIOS_LAB_PRESSURE"),"1")==0;
    std::vector<unsigned char> data(size);payload(data);
    char startup[]="MIOS\nREADY\n";
    exact(STDOUT_FILENO,startup,sizeof startup-1,true);
    std::thread status;
    if(pressure)status=std::thread([]{
        std::array<char,4096> line;line.fill('S');line.back()='\n';
        for(unsigned i=0;i<128;++i)exact(STDERR_FILENO,line.data(),line.size(),true);
    });
    std::mutex lock;std::condition_variable changed;unsigned acked=0,controlWords=0,keyframes=0;
    uint64_t exported[units]{},ack[units]{};
    std::thread credits([&]{
        while(acked<units||controlWords<sizeof controls/sizeof *controls||keyframes<(failureMode()?1u:0u)){
            uint64_t word=UINT64_MAX;exact(STDIN_FILENO,&word,sizeof word,false);
            if(word==MIOS_CONSUMER_KEYFRAME){require(failureMode()&&!keyframes&&acked>=6,"Recovery command ordering");++keyframes;continue;}
            if(word>UINT64_MAX-16){
                unsigned n=word==MIOS_CONSUMER_MODE?5:word==MIOS_CONSUMER_CLOCK?2:1;
                for(unsigned j=0;j<n;++j){
                    if(j)exact(STDIN_FILENO,&word,sizeof word,false);
                    require(controlWords<sizeof controls/sizeof *controls&&word==controls[controlWords],"Control command order or data");
                    ++controlWords;
                }
                continue;
            }
            require(word==acked&&acked<units,"Credit order");ack[acked]=ns();
            {std::lock_guard guard(lock);++acked;}changed.notify_one();
        }
    });
    for(unsigned seq=0;seq<units;++seq) {
        {std::unique_lock guard(lock);changed.wait(guard,[&]{return seq<acked+2;});}
        if(seq==8) {
            MIOSWireFrame boundary{};boundary.magic=MIOS_BOUNDARY_MAGIC;boundary.sequence=seq;
            exact(STDOUT_FILENO,&boundary,sizeof boundary,true);
        }
        MIOSWireFrame frame{};
        frame.magic=MIOS_FRAME_MAGIC;frame.bytes=size;frame.sequence=seq;
        frame.codec=MIOS_CODEC_H264;frame.width=frame.visible_width=1620;
        frame.height=frame.visible_height=2160;frame.nominal_fps=60;frame.keyframe=1;
        frame.presentation_ns=static_cast<int64_t>(seq)*16666667;frame.arrival_ns=ns();
        exact(STDOUT_FILENO,&frame,sizeof frame,true);
        exact(STDOUT_FILENO,data.data(),data.size(),true);
        exported[seq]=ns();
    }
    credits.join();if(status.joinable())status.join();
    std::fprintf(stderr,"LAB_CONTROL words=%u recovery=%u\n",controlWords,keyframes);
    for(unsigned i=0;i<units;++i)std::fprintf(stderr,"LAB_EXPORT %u %llu\nLAB_ACK %u %llu\n",i,(unsigned long long)exported[i],i,(unsigned long long)ack[i]);
    return 0;
}
static void timeoutSocket(int fd) {
    timeval t{3,0};
    require(setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&t,sizeof t)==0&&setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&t,sizeof t)==0,"Loopback timeouts");
    require(fcntl(fd,F_SETFD,FD_CLOEXEC)==0,"Close socket at worker spawn");
}
static void blockingRead(SSL *ssl,void *out,size_t count) {
    auto *p=static_cast<unsigned char *>(out);
    while(count){int n=SSL_read(ssl,p,static_cast<int>(count));require(n>0,"Client TLS read");p+=n;count-=static_cast<size_t>(n);}
}
static void sendControls(SSL *ssl) {
    const auto *p=reinterpret_cast<const unsigned char *>(controls);
    size_t left=sizeof controls;
    // Fragment complete control words across multiple authenticated records.
    for(unsigned chunk:{3u,11u,9u,41u}){
        require(chunk<=left,"Control fixture length");
        MIOSRecord record{MIOS_DATA,chunk};
        require(SSL_write(ssl,&record,sizeof record)==sizeof record,"Client control record");
        require(SSL_write(ssl,p,static_cast<int>(chunk))==static_cast<int>(chunk),"Client control bytes");
        p+=chunk;left-=chunk;
    }
    require(!left,"Complete control fixture");
}
int main(int argc,char **argv) {
    if(argc==2&&!std::strcmp(argv[1],"--stream"))return worker();
    if(argc!=2)return 1;
    try {
        bool pressure=!std::strcmp(argv[1],"pressure"),failure=!std::strcmp(argv[1],"failure");
        require(pressure||failure||!std::strcmp(argv[1],"normal"),"Test case");
        setenv("MIOS_LAB_PRESSURE",pressure?"1":"0",1);setenv("MIOS_LAB_FAILURE",failure?"1":"0",1);
        signal(SIGPIPE,SIG_IGN);
        require(prepareSignals()&&srtp_init()==srtp_err_status_ok,"Fixture setup");
        int tlsfd[2],udp[2];require(socketpair(AF_UNIX,SOCK_STREAM,0,tlsfd)==0,"TLS socketpair");
        sockaddr_in addr[2]{};
        int small=4096,large=1024*1024;
        for(unsigned i=0;i<2;++i) {
            udp[i]=socket(AF_INET,SOCK_DGRAM,0);require(udp[i]>=0,"UDP socket");
            addr[i].sin_len=sizeof(sockaddr_in);addr[i].sin_family=AF_INET;addr[i].sin_addr.s_addr=htonl(INADDR_LOOPBACK);
            require(bind(udp[i],reinterpret_cast<sockaddr *>(&addr[i]),sizeof addr[i])==0,"Loopback bind");
            socklen_t len=sizeof addr[i];require(getsockname(udp[i],reinterpret_cast<sockaddr *>(&addr[i]),&len)==0,"UDP address");
            timeoutSocket(tlsfd[i]);timeoutSocket(udp[i]);
            require(setsockopt(tlsfd[i],SOL_SOCKET,SO_SNDBUF,&small,sizeof small)==0,"TLS pressure capacity");
        }
        for(unsigned i=0;i<2;++i)require(connect(udp[i],reinterpret_cast<sockaddr *>(&addr[1-i]),sizeof addr[i])==0,"UDP connect");
        require(setsockopt(udp[1],SOL_SOCKET,SO_RCVBUF,&large,sizeof large)==0,"UDP buffer");
        BIO *identity=miosNewIdentity();require(identity!=nullptr,"Temporary identity");
        char *pem=nullptr;int length=static_cast<int>(BIO_get_mem_data(identity,&pem));
        SSL_CTX *ctx[4]={miosContext(1),miosContext(0),miosDatagramContext(1),miosDatagramContext(0)};
        SSL *ssl[4]{};
        for(unsigned i=0;i<4;++i){
            require(ctx[i]&&miosIdentity(ctx[i],pem,length),"Fixture identity");
            ssl[i]=SSL_new(ctx[i]);require(ssl[i]!=nullptr,"SSL");
            if(i<2)require(SSL_set_fd(ssl[i],tlsfd[i])==1,"TLS fd");
            else {
                BIO *bio=BIO_new_dgram(udp[i-2],BIO_NOCLOSE);require(bio!=nullptr,"DTLS BIO");
                BIO_ctrl(bio,BIO_CTRL_DGRAM_SET_CONNECTED,0,&addr[3-i]);
                SSL_set_bio(ssl[i],bio,bio);SSL_set_mtu(ssl[i],1200);
            }
        }
        BIO_free(identity);
        for(unsigned i=0;i<4;i+=2){
            int accepted=0;std::thread server([&]{accepted=SSL_accept(ssl[i]);});
            int connected=SSL_connect(ssl[i+1]);server.join();
            require(accepted==1&&connected==1,"Authenticated loopback handshake");
            X509 *peer=SSL_get1_peer_certificate(ssl[i+1]);
            unsigned char actual[32],expected[32];
            bool pinned=miosFingerprint(peer,actual)&&miosFingerprint(SSL_get_certificate(ssl[i]),expected)&&CRYPTO_memcmp(actual,expected,32)==0;
            X509_free(peer);require(pinned,"Temporary identity pin");
        }
        std::atomic<unsigned> received{0};std::atomic<bool> mediaOK{false},statusOK{false};
        std::thread media([&]{
            try{
                SecureRTP security(ssl[3],false);RTPReceiver receiver(security,false);
                std::array<unsigned char,1400> packet;
                std::vector<unsigned char> expected(size);payload(expected);
                while(received<units-(failure?1u:0u)) {
                    ssize_t n=recv(udp[1],packet.data(),packet.size(),0);
                    require(n>0,"UDP receive");
                    if(!receiver.receive(packet.data(),static_cast<int>(n)))continue;
                    MIOSWireFrame frame;std::memcpy(&frame,receiver.data(),sizeof frame);
                    unsigned next=received+(failure&&received>=5?1u:0u);
                    require(frame.sequence==next&&receiver.lost==(failure&&next==6)&&frame.bytes==size&&
                        !std::memcmp(receiver.data()+sizeof frame,expected.data(),expected.size()),"Native relay reconstruction");
                    receiver.lost=receiver.lostKeyframe=false;++received;
                }
                mediaOK=true;
            }catch(const std::exception&e){std::fprintf(stderr,"MEDIA_ERROR %s\n",e.what());}
        });
        std::thread status([&]{
            try{
                unsigned lines=0,statusCount=0;bool controlsSent=false,controlSeen=false;std::string statusLine;
                while(true){
                    MIOSRecord rec{};blockingRead(ssl[1],&rec,sizeof rec);
                    require(rec.size<=workerReadSize,"TLS record bounds");
                    std::vector<char> b(rec.size);blockingRead(ssl[1],b.data(),b.size());
                    if(rec.type==MIOS_EXIT){
                        uint32_t code=1;require(b.size()==sizeof code,"Exit record");std::memcpy(&code,b.data(),sizeof code);
                        require(code==0&&statusCount==(pressure?128u:0u)&&controlSeen&&statusLine.empty(),"Worker exit, exact status and control delivery");
                        std::printf("STATUS_LINES %u\n",statusCount);statusOK=true;break;
                    }
                    if(rec.type==MIOS_DATA){
                        for(char c:b)if(c=='\n')++lines;
                        if(!controlsSent&&lines>=2){sendControls(ssl[1]);controlsSent=true;if(pressure)std::this_thread::sleep_for(std::chrono::milliseconds(100));}
                    } else if(rec.type==MIOS_STATUS){
                        for(char c:b)if(c=='\n'){
                            if(statusLine.rfind("LAB_",0)==0){
                                if(statusLine.rfind("LAB_CONTROL ",0)==0){require(statusLine==(failure?"LAB_CONTROL words=8 recovery=1":"LAB_CONTROL words=8 recovery=0"),"Control result");controlSeen=true;}
                                std::printf("%s\n",statusLine.c_str());
                            }else {require(statusLine.size()==4095&&statusLine.find_first_not_of('S')==std::string::npos,"Exact status record bytes");++statusCount;}
                            statusLine.clear();
                        }else statusLine+=c;
                    }
                }
            }catch(const std::exception&e){std::fprintf(stderr,"STATUS_ERROR %s\n",e.what());}
        });
        std::printf("DARWIN_SENDMSG_X %u\n",dlsym(RTLD_DEFAULT,"sendmsg_x")?1u:0u);
        auto start=ns();
        bridge(ssl[0],tlsfd[0],argv[0],MIOS_VIDEO,udp[0],ssl[2]);
        auto end=ns();
        media.join();status.join();
        std::printf("NATIVE_RELAY received=%u media_ok=%u status_ok=%u duration_ms=%.3f\n",
            received.load(),mediaOK.load()?1u:0u,statusOK.load()?1u:0u,(end-start)/1e6);
        for(unsigned i=0;i<4;++i){SSL_free(ssl[i]);SSL_CTX_free(ctx[i]);}
        for(unsigned i=0;i<2;++i){close(udp[i]);close(tlsfd[i]);}
        closeSignals();
        require(mediaOK&&statusOK&&received==units-(failure?1u:0u),"Native relay test");
        return 0;
    }catch(const std::exception&e){std::fprintf(stderr,"%s\n",e.what());return 1;}
}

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
    std::mutex lock;std::condition_variable changed;unsigned acked=0;
    uint64_t exported[units]{},ack[units]{};
    std::thread credits([&]{
        for(unsigned i=0;i<units;++i){
            uint64_t word=UINT64_MAX;exact(STDIN_FILENO,&word,sizeof word,false);
            require(word==i,"Credit order");ack[i]=ns();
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
int main(int argc,char **argv) {
    if(argc==2&&!std::strcmp(argv[1],"--stream"))return worker();
    if(argc!=2)return 1;
    try {
        bool pressure=!std::strcmp(argv[1],"pressure");
        require(pressure||!std::strcmp(argv[1],"normal"),"Test case");
        setenv("MIOS_LAB_PRESSURE",pressure?"1":"0",1);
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
                while(received<units) {
                    ssize_t n=recv(udp[1],packet.data(),packet.size(),0);
                    require(n>0,"UDP receive");
                    if(!receiver.receive(packet.data(),static_cast<int>(n)))continue;
                    MIOSWireFrame frame;std::memcpy(&frame,receiver.data(),sizeof frame);
                    require(frame.sequence==received&&!receiver.lost&&frame.bytes==size&&
                        !std::memcmp(receiver.data()+sizeof frame,expected.data(),expected.size()),"Native relay reconstruction");
                    ++received;
                }
                mediaOK=true;
            }catch(const std::exception&e){std::fprintf(stderr,"MEDIA_ERROR %s\n",e.what());}
        });
        std::thread status([&]{
            try{
                unsigned lines=0;std::string statusLine;
                while(true){
                    MIOSRecord rec{};blockingRead(ssl[1],&rec,sizeof rec);
                    require(rec.size<=workerReadSize,"TLS record bounds");
                    std::vector<char> b(rec.size);blockingRead(ssl[1],b.data(),b.size());
                    if(rec.type==MIOS_EXIT){
                        uint32_t code=1;require(b.size()==sizeof code,"Exit record");std::memcpy(&code,b.data(),sizeof code);
                        require(code==0,"Worker exit");statusOK=true;break;
                    }
                    if(rec.type==MIOS_DATA){
                        for(char c:b)if(c=='\n')++lines;
                        if(pressure&&lines>=2){pressure=false;std::this_thread::sleep_for(std::chrono::milliseconds(100));}
                    } else if(rec.type==MIOS_STATUS){
                        for(char c:b)if(c=='\n'){
                            if(statusLine.rfind("LAB_",0)==0)std::printf("%s\n",statusLine.c_str());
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
        require(mediaOK&&statusOK&&received==units,"Native relay test");
        return 0;
    }catch(const std::exception&e){std::fprintf(stderr,"%s\n",e.what());return 1;}
}

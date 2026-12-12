// Test-only, generated input and loopback sockets. No device or external network access.
#include "../native/relay.h"
#include <mswsock.h>
#include <numeric>
#include <exception>

using LabClock = std::chrono::steady_clock;
static double elapsed(LabClock::time_point a, LabClock::time_point b) {
    return std::chrono::duration<double, std::milli>(b-a).count();
}
static double cpuMS() {
    FILETIME a,b,k,u;
    check(GetThreadTimes(GetCurrentThread(), &a,&b,&k,&u)!=0);
    return (static_cast<double>((static_cast<uint64_t>(k.dwHighDateTime)<<32)|k.dwLowDateTime)+
        static_cast<double>((static_cast<uint64_t>(u.dwHighDateTime)<<32)|u.dwLowDateTime))/10000;
}
struct LabPacket { RTPSender::Datagram bytes; int length; };
static std::vector<unsigned char> labPayload(unsigned size, unsigned codec, unsigned slices) {
    std::vector<unsigned char> data(size,0x55);
    for(unsigned i=0;i<slices;++i) {
        size_t at=static_cast<size_t>(i)*size/slices;
        std::memcpy(data.data()+at,"\0\0\0\1",4);
        data[at+4]=codec==MIOS_CODEC_HEVC?0x26:0x65;
        if(codec==MIOS_CODEC_HEVC)data[at+5]=1;
    }
    return data;
}
static MIOSWireFrame labHeader(unsigned size,unsigned codec,uint64_t seq) {
    MIOSWireFrame f{};f.magic=MIOS_FRAME_MAGIC;f.bytes=size;f.sequence=seq;f.codec=codec;
    f.keyframe=1;f.width=f.visible_width=1620;f.height=f.visible_height=2160;f.nominal_fps=60;
    return f;
}
static void labPacketize(SecureRTP &tx,SecureRTP &rx,unsigned size,unsigned slices,unsigned codec) {
    auto payload=labPayload(size,codec,slices);
    RTPSender sender(tx);RTPReceiver receiver(rx,false);
    std::array<RTPSender::Datagram,16> scratch;
    std::vector<LabPacket> packets((size+999)/1000+slices+2);
    std::vector<double> sendMS,recvMS;
    uint64_t count=0,bytes=0;double senderCPU=0,receiverCPU=0;
    unsigned repetitions=size>=400000?80:240;
    for(unsigned rep=0;rep<repetitions;++rep) {
        auto frame=labHeader(size,codec,rep);unsigned used=0;
        double c=cpuMS();auto t=LabClock::now();
        check(sender.send(&frame,sizeof frame,payload.data(),size,codec,rep*1500,scratch,[&](const auto *p,const int *lengths,unsigned n) {
            for(unsigned i=0;i<n;++i){check(used<packets.size());std::memcpy(packets[used].bytes.data(),p[i].data(),static_cast<size_t>(lengths[i]));packets[used++].length=lengths[i];}
            return true;
        }));
        auto sent=LabClock::now();senderCPU+=cpuMS()-c;
        c=cpuMS();auto begin=LabClock::now();unsigned completed=0;
        for(unsigned j=0;j<used;++j)completed+=receiver.receive(packets[j].bytes.data(),packets[j].length)?1u:0u;
        auto done=LabClock::now();receiverCPU+=cpuMS()-c;
        check(completed==1&&!receiver.lost&&receiver.frame.size()==sizeof frame+size&&!std::memcmp(receiver.data()+sizeof frame,payload.data(),size),"Exact synthetic reconstruction");
        if(rep>=8){sendMS.push_back(elapsed(t,sent));recvMS.push_back(elapsed(begin,done));}
        count+=used;for(unsigned i=0;i<used;++i)bytes+=static_cast<unsigned>(packets[i].length);
    }
    std::printf("PACKETIZE size=%u slices=%u codec=%u frames=%u packets=%llu protected_bytes=%llu sender_cpu_ms=%.3f receiver_cpu_ms=%.3f\n",
        size,slices,codec,repetitions,static_cast<unsigned long long>(count),static_cast<unsigned long long>(bytes),senderCPU,receiverCPU);
    statistics("sender",sendMS);statistics("receiver",recvMS);
}
static void labCoalesce(SecureRTP &tx, SecureRTP &rx,SOCKET sa,SOCKET sb,bool coalesce) {
    constexpr DWORD capacity=65536;
    DWORD limit=coalesce?capacity:0;
    if(setsockopt(sb,IPPROTO_UDP,UDP_RECV_MAX_COALESCED_SIZE,reinterpret_cast<const char *>(&limit),sizeof limit)==SOCKET_ERROR) {
        std::printf("COALESCE unsupported error=%d mode=%u\n",WSAGetLastError(),coalesce?1u:0u);
        check(coalesce,"Cannot disable UDP coalescing");return;
    }
    GUID guid=WSAID_WSARECVMSG;LPFN_WSARECVMSG receiveMessage=nullptr;DWORD returned=0;
    check(WSAIoctl(sb,SIO_GET_EXTENSION_FUNCTION_POINTER,&guid,sizeof guid,&receiveMessage,sizeof receiveMessage,&returned,nullptr,nullptr)==0);
    int buffer=2*1024*1024;
    check(setsockopt(sb,SOL_SOCKET,SO_RCVBUF,reinterpret_cast<const char *>(&buffer),sizeof buffer)==0);
    RTPSender sender(tx);RTPReceiver receiver(rx,false);
    std::array<RTPSender::Datagram,16> scratch;
    std::vector<unsigned char> storage(capacity);
    uint64_t calls=0,datagrams=0,groups=0;unsigned maxGroup=1;
    double cpu=0;std::vector<double> times;
    auto payload=labPayload(96073,MIOS_CODEC_H264,4);
    for(unsigned frame=0;frame<100;++frame) {
        auto header=labHeader(static_cast<unsigned>(payload.size()),MIOS_CODEC_H264,frame);
        unsigned sent=0;
        check(sender.send(&header,sizeof header,payload.data(),header.bytes,header.codec,frame*1500,scratch,[&](const auto *p,const int *lengths,unsigned n){
            for(unsigned i=0;i<n;++i){check(send(sa,reinterpret_cast<const char *>(p[i].data()),lengths[i],0)==lengths[i]);++sent;}return true;
        }));
        unsigned received=0,completed=0;
        auto begin=LabClock::now();double c=cpuMS();
        while(received<sent) {
            unsigned length=0,segment=0;
            if(!coalesce) {
                int n=recv(sb,reinterpret_cast<char *>(storage.data()),1400,0);
                check(n>0,"Scalar loopback receive");length=static_cast<unsigned>(n);
            } else {
                alignas(WSACMSGHDR) char control[WSA_CMSG_SPACE(sizeof(DWORD))]{};
                WSABUF data{capacity,reinterpret_cast<char *>(storage.data())};
                WSAMSG message{};message.lpBuffers=&data;message.dwBufferCount=1;message.Control={sizeof control,control};
                DWORD bytes=0;
                check(receiveMessage(sb,&message,&bytes,nullptr,nullptr)==0&&bytes>0&&!(message.dwFlags&(MSG_TRUNC|MSG_CTRUNC)),"Coalesced loopback receive");
                length=bytes;
                for(auto *m=WSA_CMSG_FIRSTHDR(&message);m;m=WSA_CMSG_NXTHDR(&message,m))
                    if(m->cmsg_level==IPPROTO_UDP&&m->cmsg_type==UDP_COALESCED_INFO) {
                        check(m->cmsg_len>=WSA_CMSG_LEN(sizeof(DWORD)));std::memcpy(&segment,WSA_CMSG_DATA(m),sizeof segment);
                    }
            }
            if(!segment)segment=length;
            check(segment<=1400&&length<=capacity&&segment>0);
            unsigned group=0;
            for(unsigned at=0;at<length;at+=segment) {
                unsigned n=std::min(segment,length-at);
                completed+=receiver.receive(storage.data()+at,static_cast<int>(n))?1u:0u;++received;++group;
            }
            ++calls;datagrams+=group;groups+=group>1;maxGroup=std::max(maxGroup,group);
        }
        cpu+=cpuMS()-c;times.push_back(elapsed(begin,LabClock::now()));
        check(received==sent&&completed==1&&!receiver.lost&&!std::memcmp(receiver.data()+sizeof header,payload.data(),payload.size()),"Coalesced protected datagram reconstruction");
    }
    std::printf("COALESCE mode=%u frames=100 calls=%llu datagrams=%llu multi_groups=%llu max_group=%u cpu_ms=%.3f\n",coalesce?1u:0u,
        static_cast<unsigned long long>(calls),static_cast<unsigned long long>(datagrams),static_cast<unsigned long long>(groups),maxGroup,cpu);
    statistics("receive_and_authenticate",times);
}
static void labPipe(SecureRTP &tx,SecureRTP &rx,unsigned size,unsigned writeSize,bool incremental) {
    constexpr unsigned reps=40;
    auto payload=labPayload(size,MIOS_CODEC_H264,8);
    RTPSender sender(tx);RTPReceiver receiver(rx,false);
    std::array<RTPSender::Datagram,16> scratch;
    std::vector<double> firstMS,lastMS,creditMS;
    uint64_t batches=0,datagrams=0;size_t peakBuffered=0;
    for(unsigned rep=0;rep<reps;++rep) {
        Handle readEnd,writeEnd;HANDLE r=nullptr,w=nullptr;
        check(CreatePipe(&r,&w,nullptr,16384)!=0);readEnd.reset(r);writeEnd.reset(w);
        auto header=labHeader(size,MIOS_CODEC_H264,rep);
        std::vector<unsigned char> source(sizeof header+size);
        std::memcpy(source.data(),&header,sizeof header);std::memcpy(source.data()+sizeof header,payload.data(),size);
        auto begin=LabClock::now(),first=begin,last=begin;unsigned complete=0,packetCount=0;
        bool writtenOK=true;
        std::jthread producer([&]{
            for(size_t at=0;at<source.size();) {
                DWORD n=0;if(!WriteFile(writeEnd.get(),source.data()+at,static_cast<DWORD>(std::min<size_t>(writeSize,source.size()-at)),&n,nullptr)||!n){writtenOK=false;break;}at+=n;
            }
            writeEnd.reset();
        });
        auto sink=[&](auto *p,const int *lengths,unsigned n) {
            if(!packetCount)first=LabClock::now();
            ++batches;packetCount+=n;
            for(unsigned i=0;i<n;++i)complete+=receiver.receive(p[i].data(),lengths[i])?1u:0u;
            last=LabClock::now();return true;
        };
        // Timing includes actual pipe reads, packet protection, and in-process authentication.
        if(!incremental) {
            MediaPipe media(sizeof header,MIOS_MAX_ACCESS_UNIT);
            size_t total=0;
            while(total<source.size()) {
                DWORD n=0;check(ReadFile(readEnd.get(),media.appendBuffer(),workerReadSize,&n,nullptr)&&n);total+=n;peakBuffered=std::max(peakBuffered,total);media.commit(n);
            }
            check(media.frameSize()==source.size());
            check(sender.send(media.data(),sizeof header,media.data()+sizeof header,size,header.codec,rep*1500,scratch,sink));
        }
#if defined(MIOS_LAB_BYTE)
        else {
            // Fixed header + at most one 16-fragment batch and one read, no whole access unit.
            std::array<unsigned char, sizeof(MIOSWireFrame)+16000+workerReadSize> pending;
            size_t used=0,total=0;unsigned next=0;MIOSWireFrame metadata{};
            while(total<source.size()) {
                DWORD n=0;check(ReadFile(readEnd.get(),pending.data()+used,workerReadSize,&n,nullptr)&&n);
                total+=n;used+=n;peakBuffered=std::max(peakBuffered,used);
                if(!next&&used>=sizeof metadata) {
                    std::memcpy(&metadata,pending.data(),sizeof metadata);check(metadata.bytes==size);
                    used-=sizeof metadata;std::memmove(pending.data(),pending.data()+sizeof metadata,used);
                    next=1;
                }
                if(!next)continue;
                unsigned index=next-1,parts=(size+999)/1000;
                while(index<parts) {
                    unsigned count=std::min(16u,parts-index);
                    size_t needed=std::min<size_t>(count*1000u,size-index*1000u);
                    if(used<needed)break;
                    check(sender.sendFragments(&metadata,sizeof metadata,pending.data(),size,metadata.codec,rep*1500,index,count,scratch,sink));
                    used-=needed;std::memmove(pending.data(),pending.data()+needed,used);index+=count;
                }
                next=index+1;
            }
            check(used==0&&next==(size+999)/1000+1,"Incremental pipe frame consumption");
        }
#else
        else check(false,"Streaming requires fixed fragment candidate");
#endif
        producer.join();check(writtenOK&&complete==1&&!receiver.lost&&!std::memcmp(receiver.data()+sizeof header,payload.data(),size));
        datagrams+=packetCount;
        firstMS.push_back(elapsed(begin,first));lastMS.push_back(elapsed(begin,last));creditMS.push_back(elapsed(begin,LabClock::now()));
    }
    std::printf("PIPE incremental=%u size=%u write_chunk=%u frames=%u peak_buffered=%zu batches=%llu datagrams=%llu\n",incremental?1u:0u,size,writeSize,reps,peakBuffered,
        static_cast<unsigned long long>(batches),static_cast<unsigned long long>(datagrams));
    statistics("first_protected_batch",firstMS);statistics("last_authenticated_batch",lastMS);statistics("producer_join_and_complete",creditMS);
}
static void lab(SecureRTP &tx,SecureRTP &rx,SOCKET sa,SOCKET sb,const char *mode) {
    if(!std::strcmp(mode,"packet")) {
        for(unsigned codec:{MIOS_CODEC_H264,MIOS_CODEC_HEVC})for(unsigned size:{8000u,64000u,469000u})for(unsigned slices:{1u,8u})
            labPacketize(tx,rx,size,slices,codec);
    } else if(!std::strcmp(mode,"coalesce")) {
        labCoalesce(tx,rx,sa,sb,false);labCoalesce(tx,rx,sa,sb,true);
        labCoalesce(tx,rx,sa,sb,true);labCoalesce(tx,rx,sa,sb,false);
    } else if(!std::strcmp(mode,"pipe")) {
        for(unsigned size:{64000u,469000u})for(unsigned chunk:{4096u,16384u}) {
            labPipe(tx,rx,size,chunk,false);
#if defined(MIOS_LAB_BYTE)
            labPipe(tx,rx,size,chunk,true);
#endif
        }
    } else check(false,"Unknown lab");
}

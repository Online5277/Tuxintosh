// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../ClipboardPaths.h"
#include "../ClipboardWire.h"
#include <QSocketNotifier>
#include <QStringConverter>
#include <vector>

// Bidirectional clipboard bridge for this isolated Wayland application.
// Supports both explicit Cmd+C/Cmd+V gestures over clip-in/clip-out FIFOs
// AND seamless spontaneous Linux copies (Ctrl+C, right-click Copy, KeePassXC
// Copy Password/Username buttons) published atomically to input/clip-sync,
// plus automatic Mac->Linux syncpaste offers for Ctrl+V and right-click Paste.
class SelectionBridge final:public QObject {
    static_assert(sizeof(ClipPacket)==4096);
    struct SyncHeader {
        uint32_t magic;   // 0x4353594E ("CSYN")
        uint32_t surface;
        uint32_t kind;
        uint32_t size;
        uint64_t seq;
    };
    static constexpr uint32_t kSyncMagic=0x4353594Eu;

    int dir=-1,in=-1,copyRead=-1,copyOut=-1;
    bool ownsIn=false,ownsOut=false;
    QPointer<QWaylandSurface> focus;
    QPointer<QWaylandSurface> activeSurface;
    uint32_t activeId=0;
    QTimer deadline,arrival;
    QSocketNotifier *reader=nullptr,*writer=nullptr;
    wl_protocol_logger* gesture=nullptr;
    wl_protocol_logger* watcher=nullptr;
    std::map<uint32_t,QByteArray> offered;
    std::map<std::pair<wl_client*,uint32_t>,QByteArray> watchedOffered;
    int syncRead=-1;
    QSocketNotifier *syncReader=nullptr;
    QByteArray syncBytes;
    uint32_t syncFormat=0,syncSurface=0;
    uint64_t syncSeq=0;
    QByteArray bytes;
    uint32_t target=0,token=0,format=0,sent=0;
    uint64_t generation=0;
    struct Incoming {
        uint32_t id=0,token=0,kind=0,total=0;
        QByteArray data;
    } incoming;
    struct Offer {QPointer<SelectionBridge> bridge;uint64_t generation;};
    struct Stream {QSocketNotifier *notifier;qsizetype offset;};
    std::map<int,Stream> streams;
    static uint32_t kind(const QByteArray &mime){
        if(mime=="text/uri-list")return ClipFiles;
        if(mime=="image/png")return ClipPNG;
        auto low=mime.toLower();
        return (low=="text/plain" || low=="text/plain;charset=utf-8" ||
                low=="text/plain; charset=utf-8" || low=="utf8_string" || low=="string")
                ? ClipText : 0;
    }
    static int mimeRank(const QByteArray &mime){
        uint32_t k=kind(mime);
        if(!k)return 0;
        if(k==ClipFiles)return 30;
        if(k==ClipPNG)return 20;
        auto low=mime.toLower();
        if(low=="text/plain;charset=utf-8" || low=="text/plain; charset=utf-8")return 14;
        if(low=="utf8_string")return 13;
        if(low=="text/plain")return 12;
        return 11;
    }
    static bool valid(uint32_t type,const QByteArray &data){
        if(data.isEmpty() || data.size()>clipLimit(type))return false;
        if(type==ClipPNG)return clipPNG(data.constData(),uint32_t(data.size()));
        return !data.contains('\0') && data.isValidUtf8();
    }
    static void retire(QSocketNotifier *&n,int &fd){
        if(n){n->setEnabled(false);n->deleteLater();n=nullptr;}
        if(fd>=0){close(fd);fd=-1;}
    }
    void cancelSync(){
        retire(syncReader,syncRead);
        syncBytes.clear();
        syncFormat=0;
        syncSurface=0;
    }
    void readSyncCopy(){
        char buf[16384];
        for(int i=0;i<32;++i){
            auto n=read(syncRead,buf,sizeof buf);
            if(n<0 && errno==EINTR)continue;
            if(n<0 && errno==EAGAIN)return;
            if(n<0 || (n>0 && syncBytes.size()+n>clipLimit(syncFormat))){cancelSync();return;}
            if(n){syncBytes.append(buf,n);continue;}
            retire(syncReader,syncRead);
            if(syncFormat==ClipFiles)syncBytes=hostToMacUrls(syncBytes);
            if(!valid(syncFormat,syncBytes)){cancelSync();return;}
            SyncHeader hdr{kSyncMagic,syncSurface,syncFormat,uint32_t(syncBytes.size()),++syncSeq};
            QByteArray tmp=".clip-sync-"+QByteArray::number(getpid());
            int fd=openat(dir,tmp.constData(),O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600);
            if(fd>=0){
                bool ok=true;
                const char* hp=reinterpret_cast<const char*>(&hdr);
                size_t rem=sizeof hdr;
                while(rem){
                    ssize_t w=write(fd,hp,rem);
                    if(w<0 && errno==EINTR)continue;
                    if(w<=0){ok=false;break;}
                    hp+=w;rem-=size_t(w);
                }
                qsizetype off=0;
                while(ok && off<syncBytes.size()){
                    ssize_t w=write(fd,syncBytes.constData()+off,size_t(syncBytes.size()-off));
                    if(w<0 && errno==EINTR)continue;
                    if(w<=0){ok=false;break;}
                    off+=w;
                }
                if(ok && fchmod(fd,0644)==0 && close(fd)==0){
                    if(renameat(dir,tmp.constData(),dir,"clip-sync")!=0)
                        unlinkat(dir,tmp.constData(),0);
                }else{
                    close(fd);
                    unlinkat(dir,tmp.constData(),0);
                }
            }
            cancelSync();
            return;
        }
    }
    static void watchRequest(void* ptr,wl_protocol_logger_type direction,const wl_protocol_logger_message* msg){
        if(direction!=WL_PROTOCOL_LOGGER_REQUEST)return;
        auto* self=static_cast<SelectionBridge*>(ptr);
        auto* type=wl_resource_get_class(msg->resource);
        auto* client=wl_resource_get_client(msg->resource);
        if(!strcmp(type,"wl_data_source") && !strcmp(msg->message->name,"offer") && msg->arguments_count==1){
            const auto mime=QByteArray(msg->arguments[0].s);
            if(!kind(mime))return;
            auto key=std::make_pair(client,wl_resource_get_id(msg->resource));
            if(self->watchedOffered.size()>=64 && !self->watchedOffered.count(key))
                self->watchedOffered.erase(self->watchedOffered.begin());
            auto& best=self->watchedOffered[key];
            if(mimeRank(mime)>=mimeRank(best))best=mime;
            return;
        }
        if(!strcmp(type,"wl_data_source") && !strcmp(msg->message->name,"destroy")){
            self->watchedOffered.erase(std::make_pair(client,wl_resource_get_id(msg->resource)));
            return;
        }
        if(strcmp(type,"wl_data_device") || strcmp(msg->message->name,"set_selection") || msg->arguments_count!=2)return;
        // If an explicit Cmd+C gesture is active, let selectionRequest handle it
        // over clip-out so tests and Cmd+C never trigger a duplicate send.
        if(self->gesture)return;
        if(!self->activeSurface || client!=self->activeSurface->waylandClient())return;
        auto* source=reinterpret_cast<wl_resource*>(msg->arguments[0].o);
        if(!source || wl_resource_get_client(source)!=client)return;
        auto it=self->watchedOffered.find(std::make_pair(client,wl_resource_get_id(source)));
        if(it==self->watchedOffered.end())return;
        self->cancelSync();
        int fds[2];if(pipe2(fds,O_CLOEXEC))return;
        if(fcntl(fds[0],F_SETFL,O_NONBLOCK)<0){close(fds[0]);close(fds[1]);return;}
        self->syncFormat=kind(it->second);
        self->syncSurface=self->activeId;
        self->syncRead=fds[0];
        self->syncReader=new QSocketNotifier(fds[0],QSocketNotifier::Read,self);
        connect(self->syncReader,&QSocketNotifier::activated,self,[self]{self->readSyncCopy();});
        wl_data_source_send_send(source,it->second.constData(),fds[1]);
        close(fds[1]);
    }
    static void selectionRequest(void* ptr,wl_protocol_logger_type direction,const wl_protocol_logger_message* msg){
        if(direction!=WL_PROTOCOL_LOGGER_REQUEST)return;
        auto* self=static_cast<SelectionBridge*>(ptr);
        if(!self->focus || self->copyRead>=0 || self->copyOut>=0 ||
           wl_resource_get_client(msg->resource)!=self->focus->waylandClient())return;
        auto* type=wl_resource_get_class(msg->resource);
        if(!strcmp(type,"wl_data_source") && !strcmp(msg->message->name,"offer") && msg->arguments_count==1){
            const auto mime=QByteArray(msg->arguments[0].s);
            auto id=wl_resource_get_id(msg->resource);
            if(kind(mime) && (self->offered.size()<16 || self->offered.count(id))){
                auto& best=self->offered[id];
                if(mimeRank(mime)>=mimeRank(best))best=mime;
            }
            return;
        }
        if(strcmp(type,"wl_data_device") || strcmp(msg->message->name,"set_selection") || msg->arguments_count!=2)return;
        auto* source=reinterpret_cast<wl_resource*>(msg->arguments[0].o);
        if(!source || wl_resource_get_client(source)!=self->focus->waylandClient())return;
        auto it=self->offered.find(wl_resource_get_id(source));
        if(it==self->offered.end())return;
        // Only our read end should be nonblocking. A normal source may use
        // one blocking write for the entire PNG or selection.
        int fds[2];if(pipe2(fds,O_CLOEXEC))return;
        if(fcntl(fds[0],F_SETFL,O_NONBLOCK)<0){close(fds[0]);close(fds[1]);return;}
        self->format=kind(it->second);self->copyRead=fds[0];self->deadline.start(30000);
        self->reader=new QSocketNotifier(fds[0],QSocketNotifier::Read,self);
        connect(self->reader,&QSocketNotifier::activated,self,[self]{self->readCopy();});
        wl_data_source_send_send(source,it->second.constData(),fds[1]);
        close(fds[1]);
    }
    void readCopy(){
        if(!focus){cancel();return;}
        char buf[16384];
        for(int i=0;i<32;++i){
            auto n=read(copyRead,buf,sizeof buf);
            if(n<0 && errno==EINTR)continue;
            if(n<0 && errno==EAGAIN)return;
            if(n<0 || (n>0 && bytes.size()+n>clipLimit(format))){cancel();return;}
            if(n){bytes.append(buf,n);continue;}
            retire(reader,copyRead);
            if(format==ClipFiles)bytes=hostToMacUrls(bytes);
            if(!valid(format,bytes)){cancel();return;}
            copyOut=openat(dir,"clip-out",O_CLOEXEC|O_NOFOLLOW|O_WRONLY|O_NONBLOCK);
            struct stat st{};
            if(copyOut<0 || fstat(copyOut,&st) || !S_ISFIFO(st.st_mode) || st.st_uid!=getuid()){cancel();return;}
            writer=new QSocketNotifier(copyOut,QSocketNotifier::Write,this);
            connect(writer,&QSocketNotifier::activated,this,[this]{sendCopy();});
            sendCopy();return;
        }
    }
    void sendCopy(){
        if(!focus){cancel();return;}
        for(int i=0;i<64;++i){
            ClipPacket p;
            auto count=clipEncode(&p,target,token,format,bytes.constData(),uint32_t(bytes.size()),sent);
            if(!count){cancel();return;}
            auto n=write(copyOut,&p,sizeof p);
            if(n<0 && errno==EINTR)continue;
            if(n<0 && errno==EAGAIN)return;
            if(n!=sizeof p || (sent+=count)==bytes.size()){cancel();return;}
        }
    }
    void drain(){
        for(int i=0;i<128;++i){
            ClipPacket p;auto n=read(in,&p,sizeof p);
            if(n<0 && errno==EINTR)continue;
            if(n!=sizeof p)return;
            ClipFragment chunk;
            if(!clipDecode(&p,&chunk)){incoming={};continue;}
            if(!chunk.offset){
                incoming={p.surface,p.token,chunk.kind,chunk.total,{}};
                arrival.start(30000);
            }
            if(incoming.id!=p.surface || incoming.token!=p.token || incoming.kind!=chunk.kind ||
               incoming.total!=chunk.total || incoming.data.size()!=chunk.offset){incoming={};continue;}
            incoming.data.append(chunk.data,chunk.count);
        }
    }
    void writeOffer(int fd){
        auto it=streams.find(fd);if(it==streams.end())return;
        auto &o=it->second;
        if(focus && o.offset<bytes.size()){
            auto n=write(fd,bytes.constData()+o.offset,std::min<qsizetype>(bytes.size()-o.offset,262144));
            if(n<0 && (errno==EINTR || errno==EAGAIN))return;
            if(n>0 && (o.offset+=n)<bytes.size())return;
        }
        retire(o.notifier,fd);streams.erase(it);
    }
    static void receive(wl_client *client,wl_resource *r,const char *mime,int fd){
        auto *offer=static_cast<Offer*>(wl_resource_get_user_data(r));
        auto *self=offer->bridge.data();
        struct stat st{};
        if(!self || self->generation!=offer->generation || !self->focus ||
           self->focus->waylandClient()!=client || self->format!=kind(mime) || self->streams.size()>=4 ||
           fstat(fd,&st) || (!S_ISFIFO(st.st_mode) && !S_ISSOCK(st.st_mode)) ||
           fcntl(fd,F_SETFL,O_NONBLOCK)<0){
            close(fd);return;
        }
        auto *w=new QSocketNotifier(fd,QSocketNotifier::Write,self);
        self->streams.emplace(fd,Stream{w,0});
        connect(w,&QSocketNotifier::activated,self,[self,fd]{self->writeOffer(fd);});
        self->writeOffer(fd);
    }
    bool offerToFocus(){
        static const struct wl_data_offer_interface impl{
            [](wl_client*,wl_resource*,uint32_t,const char*){},receive,
            [](wl_client*,wl_resource *r){wl_resource_destroy(r);},
            [](wl_client*,wl_resource*){},[](wl_client*,wl_resource*,uint32_t,uint32_t){}
        };
        std::vector<wl_resource*> devices;
        auto* client=focus->waylandClient();
        wl_client_for_each_resource(client,[](wl_resource *r,void *p){
            auto& v=*static_cast<std::vector<wl_resource*>*>(p);
            if(v.size()<8 && !strcmp(wl_resource_get_class(r),"wl_data_device"))v.push_back(r);
            return WL_ITERATOR_CONTINUE;
        },&devices);
        for(auto *dev:devices){
            auto *r=wl_resource_create(client,&wl_data_offer_interface,wl_resource_get_version(dev),0);
            if(!r){wl_client_post_no_memory(client);return false;}
            wl_resource_set_implementation(r,&impl,new Offer{this,generation},[](wl_resource *res){
                delete static_cast<Offer*>(wl_resource_get_user_data(res));
            });
            wl_data_device_send_data_offer(dev,r);
            if(format==ClipText){
                wl_data_offer_send_offer(r,"text/plain;charset=utf-8");
                wl_data_offer_send_offer(r,"UTF8_STRING");
            }
            wl_data_offer_send_offer(r,format==ClipPNG?"image/png":format==ClipFiles?"text/uri-list":"text/plain");
            wl_data_device_send_selection(dev,r);
        }
        return !devices.empty();
    }
public:
    void setup(int input,wl_display* display=nullptr){
        dir=input;
        ownsIn=!mkfifoat(dir,"clip-in",0600);
        ownsOut=!mkfifoat(dir,"clip-out",0600);
        if(ownsIn)in=openat(dir,"clip-in",O_CLOEXEC|O_NOFOLLOW|O_RDWR|O_NONBLOCK);
        if(in>=0){
            if(fchmod(in,0622))qFatal("cannot configure clipboard pipe");
            auto* rx=new QSocketNotifier(in,QSocketNotifier::Read,this);
            connect(rx,&QSocketNotifier::activated,this,[this]{drain();});
        }
        if(ownsOut){
            int out=openat(dir,"clip-out",O_CLOEXEC|O_NOFOLLOW|O_RDWR|O_NONBLOCK);
            if(out<0 || fchmod(out,0644))qFatal("cannot configure clipboard reply pipe");
            close(out);
        }
        if(display)watcher=wl_display_add_protocol_logger(display,watchRequest,this);
        deadline.setSingleShot(true);
        arrival.setSingleShot(true);
        connect(&deadline,&QTimer::timeout,this,[this]{cancel();});
        connect(&arrival,&QTimer::timeout,this,[this]{incoming={};});
    }
    void setFocus(QWaylandSurface* surface,uint32_t id){
        activeSurface=surface;
        activeId=id;
    }
    void cancel(){
        ++generation;
        if(gesture){wl_protocol_logger_destroy(gesture);gesture=nullptr;}
        retire(reader,copyRead);retire(writer,copyOut);
        for(auto& [key,o]:streams){int fd=key;retire(o.notifier,fd);}
        streams.clear();offered.clear();bytes.clear();sent=format=0;focus=nullptr;deadline.stop();
        arrival.stop();incoming={};
    }
    void arm(QWaylandSurface* surface,uint32_t id,uint32_t nonce){
        cancel();if(!ownsOut || !surface || !nonce)return;
        target=id;token=nonce;focus=surface;deadline.start(2000);
        gesture=wl_display_add_protocol_logger(surface->compositor()->display(),selectionRequest,this);
    }
    bool paste(QWaylandSurface* surface,uint32_t id,uint32_t nonce,bool timed=true){
        if(in<0 || !surface || !nonce)return false;
        drain(); // The gesture and the last record arrive on independent FIFOs.
        if(incoming.id!=id || incoming.token!=nonce || incoming.data.size()!=incoming.total)return false;
        auto p=std::move(incoming);cancel();
        if(p.kind==ClipFiles)p.data=macToHostUrls(p.data);
        if(!valid(p.kind,p.data))return false;
        focus=surface;format=p.kind;bytes=std::move(p.data);
        if(timed)deadline.start(30000);
        if(offerToFocus())return true;
        cancel();return false;
    }
    ~SelectionBridge()override{
        cancel();
        cancelSync();
        if(watcher){wl_protocol_logger_destroy(watcher);watcher=nullptr;}
        if(in>=0)close(in);
        if(ownsIn)unlinkat(dir,"clip-in",0);
        if(ownsOut)unlinkat(dir,"clip-out",0);
        if(dir>=0)unlinkat(dir,"clip-sync",0);
    }
};

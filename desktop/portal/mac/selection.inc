// SPDX-License-Identifier: GPL-3.0-or-later
// Bidirectional clipboard bridge between macOS NSPasteboard and this Linux
// application's isolated Wayland compositor. Handles both explicit Cmd+C/V
// gestures and seamless automatic sync (Ctrl+C/V, right-click Copy/Paste,
// KeePassXC Copy Password/Username buttons, and macOS Screenshots).
#include "../ClipboardWire.h"
#include "ClipboardImage.h"
_Static_assert(sizeof(ClipPacket)==4096,"clipboard wire");
typedef struct {
    uint32_t magic;
    uint32_t surface;
    uint32_t kind;
    uint32_t size;
    uint64_t seq;
} ClipSyncHeader;
static const uint32_t kClipSyncMagic=0x4353594Eu;
static BOOL terminal;
static int clipRead=-1;
static unsigned clipTarget;
static double clipExpiry;
static NSInteger lastSyncedBoard=-1;
static unsigned lastSyncedSurface=0;
static unsigned syncPendingRetries=0;
static NSInteger syncPendingBoard=-1;
static BOOL syncInFlight=NO;
static uint64_t lastSyncSeq=0;
static double nextSyncPoll=0;
static double nextBoardPoll=0;
static struct timespec lastSyncMtime={0,0};
static ino_t lastSyncIno=0;
@interface TuxClipJob : NSObject
@property(atomic) BOOL cancelled;
@property(nonatomic,weak) NSWindow *owner;
@property(nonatomic) unsigned surface,token,kind;
@property(nonatomic) int fd;
@end
@implementation TuxClipJob
@end
static TuxClipJob *currentClip;
static void endCopy(void){
    TuxClipJob *job=currentClip;
    @synchronized(job){job.cancelled=YES;}
    currentClip=nil;clipRead=-1;clipTarget=0;
}
static int clipboardPipe(const char *file,int mode){
    char path[PATH_MAX];
    int n=snprintf(path,sizeof path,"%s/input/%s",root.fileSystemRepresentation,file);
    if(n<0 || n>=(int)sizeof path)return -1;
    int fd=open(path,mode|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return -1;
    struct stat st;
    if(fstat(fd,&st)!=0 || !S_ISFIFO(st.st_mode)){close(fd);return -1;}
    return fd;
}
static void pollCopy(unsigned active){
    if(clipRead>=0 && (active!=clipTarget || currentClip.owner!=NSApp.keyWindow ||
       [NSDate timeIntervalSinceReferenceDate]>clipExpiry))endCopy();
}
static dispatch_queue_t clipQueue(void){
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once,^{queue=dispatch_queue_create("org.tuxintosh.clipboard",DISPATCH_QUEUE_SERIAL);});
    return queue;
}
static TuxClipJob *newClip(unsigned surface,BOOL paste){
    endCopy();
    if(!surface || !NSApp.active || !NSApp.keyWindow)return nil;
    int fd=paste?clipboardPipe("clip-in",O_WRONLY):clipboardPipe("clip-out",O_RDONLY);
    if(fd<0)return nil;
    TuxClipJob *job=[TuxClipJob new];
    job.surface=surface;job.fd=fd;job.owner=NSApp.keyWindow;
    job.token=1+arc4random_uniform(INT_MAX-1);
    clipRead=fd;clipTarget=surface;currentClip=job;
    clipExpiry=[NSDate timeIntervalSinceReferenceDate]+32;
    return job;
}
static BOOL stillFocused(TuxClipJob *job){
    return job==currentClip && !job.cancelled && NSApp.active &&
           job.owner.keyWindow && job.owner==NSApp.keyWindow &&
           [NSDate timeIntervalSinceReferenceDate]<=clipExpiry;
}
static NSData *readCopy(TuxClipJob *job){
    NSMutableData *data=[NSMutableData data];
    uint32_t total=0;
    double start=[NSDate timeIntervalSinceReferenceDate];
    while(!job.cancelled){
        ClipPacket packet;ssize_t n;
        @synchronized(job){
            if(job.cancelled)return nil;
            n=read(job.fd,&packet,sizeof packet);
        }
        if(n<0 && errno==EINTR)continue;
        if(!n || (n<0 && errno==EAGAIN)){
            if([NSDate timeIntervalSinceReferenceDate]-start>(total?30:8))return nil;
            usleep(500);continue;
        }
        if(n!=sizeof packet)return nil;
        if(packet.token!=job.token || packet.surface!=job.surface)continue;
        ClipFragment f;
        if(!clipDecode(&packet,&f) || f.offset!=data.length)return nil;
        if(!total){total=f.total;job.kind=f.kind;}
        if(total!=f.total || job.kind!=f.kind)return nil;
        [data appendBytes:f.data length:f.count];
        if(data.length==total)return data;
    }
    return nil;
}
static void applyCopy(NSData *bytes,unsigned kind){
    NSPasteboard *board=NSPasteboard.generalPasteboard;
    if(kind==ClipPNG){
        if(!clipPNG(bytes.bytes,(uint32_t)bytes.length))return;
        NSData *tiff=imageData(bytes,NO);
        if(!tiff)return;
        NSPasteboardItem *item=[NSPasteboardItem new];
        [item setData:bytes forType:NSPasteboardTypePNG];
        [item setData:tiff forType:NSPasteboardTypeTIFF];
        [board clearContents];[board writeObjects:@[item]];
        lastSyncedBoard=board.changeCount;
        syncPendingRetries=0;
        return;
    }
    if(memchr(bytes.bytes,0,bytes.length))return;
    NSString *text=[[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding];
    if(!text.length)return;
    if(kind==ClipFiles){
        NSMutableArray<NSURL *> *urls=[NSMutableArray array];
        for(NSString *line in [text componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]){
            if(!line.length)continue;
            NSURL *url=[NSURL URLWithString:line];
            if(urls.count>=4096 || !url.fileURL || !url.path.isAbsolutePath ||
               (url.host.length && ![url.host isEqualToString:@"localhost"]) ||
               url.user || url.password || url.port || url.query || url.fragment)return;
            [urls addObject:url];
        }
        if(urls.count){
            [board clearContents];[board writeObjects:urls];
            lastSyncedBoard=board.changeCount;
            syncPendingRetries=0;
        }
    }else{
        [board clearContents];[board setString:text forType:NSPasteboardTypeString];
        lastSyncedBoard=board.changeCount;
        syncPendingRetries=0;
    }
}
static BOOL beginCopy(unsigned surface){
    TuxClipJob *job=newClip(surface,NO);
    if(!job)return NO;
    input(surface,"copy %u",job.token);
    dispatch_async(clipQueue(),^{
        @autoreleasepool{
            NSData *bytes=readCopy(job);
            close(job.fd);
            dispatch_async(dispatch_get_main_queue(),^{
                if(stillFocused(job) && bytes.length)applyCopy(bytes,job.kind);
                if(currentClip==job)endCopy();
            });
        }
    });
    return YES;
}
static NSData *pasteData(unsigned *kind){
    NSPasteboard *board=NSPasteboard.generalPasteboard;
    if([board.types containsObject:NSPasteboardTypeFileURL]){
        NSArray *files=[board readObjectsForClasses:@[NSURL.class] options:@{NSPasteboardURLReadingFileURLsOnlyKey:@YES}];
        if(!files.count || files.count>4096)return nil;
        NSMutableData *list=[NSMutableData data];
        for(NSURL *file in files){
            if(!file.isFileURL || !file.path.isAbsolutePath)return nil;
            NSData *url=[file.filePathURL.absoluteString dataUsingEncoding:NSUTF8StringEncoding];
            if(!url.length || list.length+url.length+2>clipLimit(ClipFiles))return nil;
            [list appendData:url];[list appendBytes:"\r\n" length:2];
        }
        *kind=ClipFiles;return list;
    }
    if([board.types containsObject:NSPasteboardTypePNG] || [board.types containsObject:NSPasteboardTypeTIFF]){
        *kind=ClipPNG;
        NSData *raw=[board dataForType:NSPasteboardTypePNG] ?: [board dataForType:NSPasteboardTypeTIFF];
        if(!raw.length)return nil;
        NSData *image=imageData(raw,YES);
        if(image.length>clipLimit(*kind) || !clipPNG(image.bytes,(uint32_t)image.length))return nil;
        return image;
    }
    *kind=ClipText;
    NSString *value=[board stringForType:NSPasteboardTypeString];
    if(!value.length || value.length>clipLimit(*kind))return nil;
    NSData *utf8=[value dataUsingEncoding:NSUTF8StringEncoding];
    return utf8.length && !memchr(utf8.bytes,0,utf8.length)?utf8:nil;
}
static BOOL sendPaste(TuxClipJob *job,NSData *data){
    uint32_t offset=0;
    double start=[NSDate timeIntervalSinceReferenceDate];
    while(offset<data.length && !job.cancelled){
        ClipPacket p;
        uint32_t count=clipEncode(&p,job.surface,job.token,job.kind,data.bytes,(uint32_t)data.length,offset);
        if(!count)return NO;
        ssize_t n;
        @synchronized(job){
            if(job.cancelled)return NO;
            n=write(job.fd,&p,sizeof p);
        }
        if(n<0 && errno==EINTR)continue;
        if(n<0 && errno==EAGAIN){
            if([NSDate timeIntervalSinceReferenceDate]-start>30)return NO;
            usleep(500);continue;
        }
        if(n!=sizeof p)return NO;
        offset+=count;
    }
    return offset==data.length;
}
static BOOL pasteText(unsigned surface){
    endCopy();
    unsigned kind=0;
    NSData *data=pasteData(&kind);
    if(!data.length || data.length>clipLimit(kind))return NO;
    TuxClipJob *job=newClip(surface,YES);
    if(!job)return NO;
    job.kind=kind;
    lastSyncedBoard=NSPasteboard.generalPasteboard.changeCount;
    lastSyncedSurface=surface;
    dispatch_async(clipQueue(),^{
        @autoreleasepool{
            BOOL sent=sendPaste(job,data);
            close(job.fd);
            dispatch_async(dispatch_get_main_queue(),^{
                if(stillFocused(job)){
                    if(sent)input(job.surface,"paste %u %d",job.token,terminal);
                    else NSBeep();
                }
                if(currentClip==job)endCopy();
            });
        }
    });
    return YES;
}
// Consume spontaneous Linux copies (Ctrl+C, right-click Copy, KeePassXC Copy
// buttons) published atomically to input/clip-sync and mirror to NSPasteboard.
static void pollSyncCopy(void){
    double now=CACurrentMediaTime();
    if(now<nextSyncPoll)return;
    nextSyncPoll=now+0.08;
    char path[PATH_MAX];
    int n=snprintf(path,sizeof path,"%s/input/clip-sync",root.fileSystemRepresentation);
    if(n<0 || n>=(int)sizeof path)return;
    struct stat st;
    if(stat(path,&st)!=0 || !S_ISREG(st.st_mode) || st.st_size<(off_t)sizeof(ClipSyncHeader))return;
    if(st.st_ino==lastSyncIno &&
       st.st_mtimespec.tv_sec==lastSyncMtime.tv_sec &&
       st.st_mtimespec.tv_nsec==lastSyncMtime.tv_nsec)return;
    lastSyncIno=st.st_ino;
    lastSyncMtime=st.st_mtimespec;
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return;
    ClipSyncHeader hdr;
    ssize_t got=read(fd,&hdr,sizeof hdr);
    if(got!=(ssize_t)sizeof hdr || hdr.magic!=kClipSyncMagic || hdr.seq<=lastSyncSeq ||
       !hdr.size || hdr.size>clipLimit(hdr.kind) ||
       (uint64_t)st.st_size!=sizeof(hdr)+hdr.size){
        close(fd);return;
    }
    NSMutableData *payload=[NSMutableData dataWithLength:hdr.size];
    size_t off=0;
    while(off<hdr.size){
        ssize_t k=read(fd,(char *)payload.mutableBytes+off,hdr.size-off);
        if(k<0 && errno==EINTR)continue;
        if(k<=0){close(fd);return;}
        off+=(size_t)k;
    }
    close(fd);
    lastSyncSeq=hdr.seq;
    applyCopy(payload,hdr.kind);
}
// Mirror macOS NSPasteboard (including Screenshots, KeePassXC copies, and
// Finder copies) into the focused Linux window so Ctrl+V and right-click Paste
// work without requiring Cmd+V.
static void syncPasteboardToSurface(unsigned surface,NSWindow *owner,BOOL force){
    if(!surface || !owner || !NSApp.active || owner!=NSApp.keyWindow)return;
    if(currentClip || syncInFlight)return;
    double now=CACurrentMediaTime();
    if(!force && !syncPendingRetries && now<nextBoardPoll)return;
    nextBoardPoll=now+0.10;
    NSPasteboard *board=NSPasteboard.generalPasteboard;
    NSInteger count=board.changeCount;
    if(!force && count==lastSyncedBoard && surface==lastSyncedSurface && !syncPendingRetries)return;
    if(count!=syncPendingBoard){
        syncPendingBoard=count;
        syncPendingRetries=16;
    }
    unsigned kind=0;
    NSData *data=pasteData(&kind);
    if(!data.length || data.length>clipLimit(kind)){
        // Apple Screenshots may bump changeCount before writing TIFF/PNG data.
        if(syncPendingRetries>0){
            syncPendingRetries--;
            return;
        }
        lastSyncedBoard=count;
        lastSyncedSurface=surface;
        return;
    }
    int fd=clipboardPipe("clip-in",O_WRONLY);
    if(fd<0)return;
    TuxClipJob *job=[TuxClipJob new];
    job.surface=surface;job.fd=fd;job.owner=owner;job.kind=kind;
    job.token=1+arc4random_uniform(INT_MAX-1);
    syncInFlight=YES;
    syncPendingRetries=0;
    lastSyncedBoard=count;
    lastSyncedSurface=surface;
    dispatch_async(clipQueue(),^{
        @autoreleasepool{
            BOOL sent=sendPaste(job,data);
            close(job.fd);
            dispatch_async(dispatch_get_main_queue(),^{
                syncInFlight=NO;
                if(sent && !currentClip && NSApp.active && job.owner.keyWindow && job.owner==NSApp.keyWindow)
                    input(job.surface,"syncpaste %u",job.token);
            });
        }
    });
}

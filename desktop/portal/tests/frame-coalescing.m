// SPDX-License-Identifier: GPL-3.0-or-later
// Real queue, scanner, scheduling and completion logic. No GPU or window system.
#define main unusedPortalMain
#include "../mac/SurfaceHost.m"
#undef main
#import <assert.h>

static void checkMain(void) {
    dispatch_assert_queue(dispatch_get_main_queue());
    assert([NSThread isMainThread]);
}

@interface SlowCommand : NSObject
@property(nonatomic,copy) dispatch_block_t callback;
@property(nonatomic) MTLCommandBufferStatus status;
@property(nonatomic) BOOL signaled;
@end
@implementation SlowCommand
- (void)waitUntilCompleted {
    dispatch_assert_queue_not(dispatch_get_main_queue());
    assert(![NSThread isMainThread]);
    dispatch_semaphore_t gate=dispatch_semaphore_create(0);
    // This wait cannot complete until AppKit's queue is available for work.
    dispatch_async(dispatch_get_main_queue(),^{
        checkMain();
        self.callback();
        self.callback=nil;
        self.signaled=YES;
        dispatch_semaphore_signal(gate);
    });
    assert(dispatch_semaphore_wait(gate,dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC))==0);
    assert(self.signaled);
}
@end

static NSMutableArray<NSNumber *>*submitted,*completed;
static unsigned applied;
static BOOL done;
static char file[PATH_MAX];

@class FrameView;
@interface FrameHost : Host
- (FrameView *)install:(unsigned)session;
- (void)publish:(unsigned)seq session:(unsigned)s;
- (void)duringFrame:(unsigned)seq view:(FrameView *)v;
@end

@interface FrameView : Surface
@property(nonatomic,weak) FrameHost *owner;
@end
@implementation FrameView
- (void)apply:(NSDictionary *)d parent:(Surface *)owner {
    checkMain();
    assert(owner==nil && [d[@"id"] isEqual:@42]);
    ++applied;
}
- (id<MTLCommandBuffer>)submit:(NSData *)pixels size:(NSSize)size dmaSequence:(uint32_t)token {
    checkMain();
    assert(!pixels && size.width==256 && size.height==128 && token && !self.pending);
    [submitted addObject:@(token)];
    SlowCommand *cmd=[SlowCommand new];
    cmd.status=token==20 ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    cmd.callback=^{[self.owner duringFrame:token view:self];};
    return (id)cmd;
}
- (BOOL)finish:(id<MTLCommandBuffer>)cmd token:(uint32_t)token {
    checkMain();
    assert(!self.pending && [(SlowCommand *)cmd signaled]);
    [completed addObject:@(token)];
    assert(token!=22); // The old surface has been replaced by now.
    BOOL ok=[super finish:cmd token:token];
    assert(ok==(token!=20));
    if(token==20)assert(refreshSent && failedToken==20);
    else assert(!refreshSent && !failedToken);
    if(token==21){
        dispatch_async(dispatch_get_main_queue(),^{
            checkMain();
            assert(self.sequence==21 && self.metadataPresented && !self.pending);
            [self.owner tick:nil]; // Repeated filesystem notification is a no-op.
            assert(submitted.count==3);
            [self.owner publish:22 session:77];
        });
    }else if(self.session==78){
        dispatch_async(dispatch_get_main_queue(),^{
            checkMain();
            assert(self.sequence==1 && self.metadataPresented && !self.pending);
            assert(([submitted isEqual:@[@1,@20,@21,@22,@1]]));
            assert(([completed isEqual:@[@1,@20,@21,@1]]));
            done=YES;
        });
    }
    return ok;
}
@end

@implementation FrameHost
- (void)watch {} // deterministic synthetic filesystem changes
- (FrameView *)install:(unsigned)session {
    if(!windows)windows=[NSMutableDictionary dictionary];
    FrameView *v=[[FrameView alloc] initWithFrame:NSMakeRect(0,0,256,128)];
    v.key=42; v.session=session; v.owner=self;
    windows[@42]=v;
    return v;
}
- (void)publish:(unsigned)seq session:(unsigned)s {
    NSDictionary *d=@{@"id":@42,@"seq":@(seq),@"session":@(s),@"width":@256,
                      @"height":@128,@"transport":@"dma"};
    NSData *data=[NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
    int fd=open(file,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0600);
    assert(fd>=0 && write(fd,data.bytes,data.length)==(ssize_t)data.length && close(fd)==0);
    [self tick:nil];
}
- (void)duringFrame:(unsigned)seq view:(FrameView *)v {
    checkMain();
    assert(v.pending==seq && windows[@42]==v);
    if(v.session==78){
        assert(seq==1 && completed.count==3 && !v.sequence);
    }else if(seq==1){
        for(unsigned n=2;n<=20;++n){
            [self publish:n session:77];
            assert(v.pending==1 && !v.sequence && v.newest==n);
            assert(submitted.count==1 && !completed.count && applied==n);
        }
        puts("PASS main queue processed 19 replacement snapshots during blocked frame 1");
    }else if(seq==20){
        assert(v.sequence==1 && completed.count==1 && submitted.count==2);
        [self publish:21 session:77];
        assert(v.pending==20 && v.newest==21 && !v.metadataPresented);
        puts("PASS only newest replacement (frame 20) was submitted after frame 1");
    }else if(seq==21){
        assert(v.sequence==1 && submitted.count==3 && completed.count==2);
        puts("PASS failed frame 20 retired and submitted replacement 21");
    }else{
        assert(seq==22 && unlink(file)==0);
        [self tick:nil];
        assert(!windows.count);
        [self install:78];
        [self publish:1 session:78];
    }
}
@end
int main(void) {
    @autoreleasepool {
        setvbuf(stdout,NULL,_IONBF,0);
        char folder[]="/tmp/portal-frame-XXXXXX";
        if(!mkdtemp(folder))return 1;
        root=[NSString stringWithUTF8String:folder];
        snprintf(file,sizeof file,"%s/win-42.json",folder);
        NSString *inputs=[root stringByAppendingPathComponent:@"input"];
        if(mkdir(inputs.fileSystemRepresentation,0700)!=0)return 1;
        sessionWindows=YES;
        submitted=[NSMutableArray array];
        completed=[NSMutableArray array];
        FrameHost *host=[FrameHost new];
        [host install:77];
        SlowCommand *cmd=[SlowCommand new];
        __block BOOL callbackRan=NO;
        cmd.callback=^{checkMain();callbackRan=YES;};
        waitForFrame((id)cmd,^{
            checkMain();
            assert(callbackRan && cmd.signaled);
            puts("PASS wait ran on worker and main queue ran both signal and completion");
            [host publish:1 session:77];
        });
        double end=CACurrentMediaTime()+5;
        while(!done && CACurrentMediaTime()<end) {
            @autoreleasepool { CFRunLoopRunInMode(kCFRunLoopDefaultMode,0.02,true); }
        }
        assert(done);
        puts("PASS old command ignored after same-ID surface replacement");
        NSString *refresh=[inputs stringByAppendingPathComponent:@"in-0000000001"];
        NSData *request=[NSData dataWithContentsOfFile:refresh];
        assert(packet==1 && [request isEqual:[@"42 refresh 0 20\n" dataUsingEncoding:NSUTF8StringEncoding]]);
        if(unlink(file) || unlink(refresh.fileSystemRepresentation) ||
           rmdir(inputs.fileSystemRepresentation) || rmdir(folder))return 1;
        puts("probe passed");
    }
    return 0;
}

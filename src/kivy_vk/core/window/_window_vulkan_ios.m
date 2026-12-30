/*
 * _window_vulkan_ios.m - iOS implementation of _window_vulkan_implem.h.
 *
 * UIKit, driven as a poll. The application is running already: the app's
 * launcher called UIApplicationMain, and Python was called from inside it,
 * on the main thread. kvw_pump() runs the main run loop by hand for what is
 * due; the handlers (the view, its controller, the application's
 * notifications below) translate that and append to the event queue.
 *
 * A window is the size the system gives it (the screen, or the part of it an
 * iPad gives the application): the size asked for is not used, and the
 * commands of a desktop's window do nothing.
 *
 * Compiled with ARC (-fobjc-arc). A kvw_window is a retained KVWWindowState.
 */

#import <QuartzCore/CADisplayLink.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>

#include <fcntl.h>
#include <math.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "_window_vulkan_implem.h"
#include "_window_vulkan_queue.h"

/* MARK: - Event queue */

static void kvw_push_text(kvw_queue *queue, kvw_event_type type, NSString *text, int a, int b) {
    kvw_push_utf8(queue, type, text.UTF8String, a, b);
}

/* MARK: - Keys */

/* A hardware keyboard's keys come with their USB HID usage, which is what
   SDL's scan codes are. */

/* The modifiers held, by the keys that went down and up: UIKit's flags do
   not say on which side. */
static int g_mods = 0;
/* Keys of a hardware keyboard held now: what the text system then inserts
   was typed on it, and went out as key events already. */
static int g_keys_held = 0;

/* SDL's key code: the character the key types with nothing held, a fixed
   code for the keys that edit, else the scan code marked as one. */
static int kvw_keycode(int scancode, NSString *characters) {
    int editing = kvw_editing_keycode(scancode);
    if (editing) return editing;
    characters = characters.lowercaseString;
    if (kvw_scancode_types(scancode) && characters.length > 0) {
        UTF32Char scalar = 0;
        [characters getBytes:&scalar maxLength:sizeof(scalar) usedLength:NULL
                    encoding:NSUTF32LittleEndianStringEncoding options:0
                       range:[characters rangeOfComposedCharacterSequenceAtIndex:0] remainingRange:NULL];
        if (scalar >= 0x20 && scalar != 0x7F && !(scalar >= 0xF700 && scalar <= 0xF8FF)) return (int)scalar;
    }
    return scancode ? KVW_SCANCODE_TO_KEY(scancode) : 0;
}

/* Not control characters. */
static NSString *kvw_printable(NSString *string) {
    NSMutableString *printable = [NSMutableString string];
    [string enumerateSubstringsInRange:NSMakeRange(0, string.length)
                               options:NSStringEnumerationByComposedCharacterSequences
                            usingBlock:^(NSString *substring, NSRange range, NSRange enclosing, BOOL *stop) {
        unichar first = [substring characterAtIndex:0];
        if (first < 0x20 || first == 0x7F) return;
        [printable appendString:substring];
    }];
    return printable;
}

/* MARK: - View */

enum { KVW_FINGERS = 32 };

@class KVWWindowState;

@interface KVWView : UIView <UIKeyInput>
@property(nonatomic, weak) KVWWindowState *state;
- (void)finger:(kvw_event_type)type slot:(int)slot point:(CGPoint)point pressure:(double)pressure;
- (void)key:(int)scancode characters:(NSString *)characters down:(BOOL)down;
@end

@interface KVWViewController : UIViewController
@property(nonatomic, weak) KVWWindowState *state;
@end

@interface KVWWindowState : NSObject
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) KVWView *view;
@property(nonatomic, strong) KVWViewController *controller;
@property(nonatomic) BOOL fullscreen;
@property(nonatomic) BOOL blocksScreensaver;
@property(nonatomic) CGSize reportedSize;
@property(nonatomic) CGFloat reportedScale;
/* Where a finger was last. */
@property(nonatomic) CGPoint pointer;
/* How much of the view the system's keyboard covers. */
@property(nonatomic) CGFloat keyboardHeight;
/* The display's refreshes as frames. The link is the CADisplayLink of the
   screen the window is on (linkedScreen); it keeps this object alive until
   it is invalidated. */
@property(nonatomic) BOOL frameSync;
@property(nonatomic, strong) CADisplayLink *displayLink;
@property(nonatomic, strong) UIScreen *linkedScreen;
/* A second link of the same screen, on the teller's thread (see
   kvw_frame_fd()). */
@property(nonatomic, strong) CADisplayLink *toldLink;
@property(nonatomic) BOOL testTicks;
- (kvw_queue *)queue;
- (CGFloat)scale;
- (void)sizeChanged;
- (void)keyboardAt:(CGRect)screenFrame;
- (BOOL)ticks;
- (void)followScreen;
- (void)askRate;
- (void)refreshed:(kvw_frame)frame;
@end

/* The last refresh of a display, until kvw_wait_frame() has given it. */
static kvw_frame g_frame;
static BOOL g_frame_ticked = NO;
/* The refresh a frame was last made for: two windows on one display are told
   each of its refreshes twice. */
static double g_frame_taken = 0;
/* Until when the frame kvw_wait_frame() gave last was being made: the
   time the loop was run again. 0 while it was not run since. */
static double g_made_until = 0;
/* kvw_wait_frame() is running the main run loop. */
static BOOL g_waiting_frame = NO;

/* kvw_pump() is running the loop: what it is told now was waiting for it. */
static BOOL g_taking_waiting = NO;

/* A refresh that came while the frame before was still being made. The
   loop was not run then, so it is told late, some way into its time: a
   frame started from it would start there, and not at a refresh. That frame
   is also handed over between the same two refreshes as the one before,
   which the display keeps waiting for a refresh longer, and so every frame
   after it. The next frame starts from the next refresh.

   Its time says so, or that it was waiting for the loop: the system can
   give one it tells late the time it tells it at. */
static BOOL kvw_missed(kvw_frame frame) {
    if (g_taking_waiting) return YES;
    return frame.timestamp - frame.period < g_made_until;
}
/* kvw_interrupt_frame_wait() was called. */
static atomic_bool g_wait_interrupted = false;

/* MARK: - Refreshes told without waiting */

/* For a loop that cannot stay in kvw_wait_frame() (see kvw_frame_fd()): a
   thread of its own, the teller's, takes the refreshes from a second link
   of each screen and says so through a pipe. The main thread's links are
   of no use for that: they tell nothing while its run loop does not run. */
@interface KVWRefreshTeller : NSObject
- (void)fired:(CADisplayLink *)link;
@end

static KVWRefreshTeller *g_teller = nil;
static CFRunLoopRef g_teller_loop = NULL;
static int g_told_fds[2] = {-1, -1};
/* Guards the three below and what is in the pipe. */
static os_unfair_lock g_told_lock = OS_UNFAIR_LOCK_INIT;
/* The last refresh told, until kvw_take_frame() has given it. */
static kvw_frame g_told_frame;
static BOOL g_told_new = NO;
/* The refresh a frame was last made for (see g_frame_taken). */
static double g_told_taken = 0;
/* Until when the frame kvw_take_frame() gave last was being made: the time
   it was called again. 0 while it was not called since. */
static double g_told_made_until = 0;

static void kvw_told_signal(void) {
    char byte = 1;
    if (g_told_fds[1] >= 0) (void)write(g_told_fds[1], &byte, 1);
}

static void kvw_tell(kvw_frame frame) {
    if (g_told_fds[1] < 0) return;
    os_unfair_lock_lock(&g_told_lock);
    /* Told already, by another window on the same display. */
    double told = g_told_new ? g_told_frame.timestamp : g_told_taken;
    if (frame.timestamp > told + frame.period / 4) {
        g_told_frame = frame;
        g_told_new = YES;
        kvw_told_signal();
    }
    os_unfair_lock_unlock(&g_told_lock);
}

/* Runs `block` on the teller's thread and waits for it: the links on that
   thread's run loop are only touched there. */
static void kvw_on_teller(void (^block)(void)) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    CFRunLoopPerformBlock(g_teller_loop, kCFRunLoopDefaultMode, ^{
        @autoreleasepool {
            block();
        }
        dispatch_semaphore_signal(done);
    });
    CFRunLoopWakeUp(g_teller_loop);
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
}

static kvw_frame kvw_link_frame(CADisplayLink *link) {
    kvw_frame frame;
    frame.timestamp = link.targetTimestamp;
    frame.period = link.targetTimestamp - link.timestamp;
    if (frame.period <= 0) frame.period = link.duration;
    return frame;
}

/* How many frames a second are wanted (kvw_set_frame_rate()). */
static double g_frame_rate = 0;

/* What a link of `screen` is to tell a second: what is wanted, and every
   refresh the screen has when that is not less. On the main thread. */
static float kvw_link_rate(UIScreen *screen) {
    float most = (float)screen.maximumFramesPerSecond;
    if (g_frame_rate > 0 && (most <= 0 || g_frame_rate < most)) return (float)g_frame_rate;
    return most;
}

/* The link is asked for it. Without, it is told 60 a second on a display
   that has more. And it is asked for no more than is wanted: a link that
   is to tell every refresh, with a frame made at every second one only,
   has its turn late whenever that frame takes longer than a refresh. */
static void kvw_ask_rate(CADisplayLink *link, float rate) {
    if (rate <= 0) return;
    if (@available(iOS 15.0, *)) {
        link.preferredFrameRateRange = CAFrameRateRangeMake(rate, rate, rate);
    } else {
        link.preferredFramesPerSecond = (NSInteger)(rate + 0.5f);
    }
}

@implementation KVWRefreshTeller
- (void)fired:(CADisplayLink *)link {
    @autoreleasepool {
        kvw_tell(kvw_link_frame(link));
    }
}
@end

@implementation KVWView {
    /* The touches that are down, each at its finger's number. Not retained:
       UIKit keeps a touch for as long as it lasts. */
    void *_fingers[KVW_FINGERS];
}

+ (Class)layerClass { return [CAMetalLayer class]; }

- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.multipleTouchEnabled = YES;
        self.opaque = YES;
        self.backgroundColor = UIColor.blackColor;
        self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        self.layer.opaque = YES;
    }
    return self;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    [self.state sizeChanged];
}

- (void)didMoveToWindow {
    [super didMoveToWindow];
    [self.state sizeChanged];
    [self.state followScreen];
}

/* MARK: Touches */

- (int)slotOf:(UITouch *)touch claim:(BOOL)claim {
    void *pointer = (__bridge void *)touch;
    int unused = -1;
    for (int slot = 0; slot < KVW_FINGERS; slot++) {
        if (_fingers[slot] == pointer) return slot;
        if (!_fingers[slot] && unused < 0) unused = slot;
    }
    if (!claim || unused < 0) return -1;
    _fingers[unused] = pointer;
    return unused;
}

- (void)finger:(kvw_event_type)type slot:(int)slot point:(CGPoint)point pressure:(double)pressure {
    CGSize size = self.bounds.size;
    kvw_event event = {0};
    event.type = type;
    event.id = slot;
    event.x = size.width > 0 ? point.x / size.width : 0;
    event.y = size.height > 0 ? point.y / size.height : 0;
    event.pressure = pressure;
    self.state.pointer = point;
    kvw_push(self.state.queue, event);
}

- (void)touches:(NSSet<UITouch *> *)touches type:(kvw_event_type)type {
    BOOL down = type == KVW_EVENT_FINGER_DOWN;
    BOOL up = type == KVW_EVENT_FINGER_UP;
    for (UITouch *touch in touches) {
        int slot = [self slotOf:touch claim:down];
        if (slot < 0) continue;
        /* A screen that does not measure it says 0 of 0. */
        double pressure = 1.0;
        if (touch.maximumPossibleForce > 0 && touch.force > 0) pressure = touch.force / touch.maximumPossibleForce;
        [self finger:type slot:slot point:[touch locationInView:self] pressure:up ? 0.0 : pressure];
        if (up) _fingers[slot] = NULL;
    }
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touches:touches type:KVW_EVENT_FINGER_DOWN];
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touches:touches type:KVW_EVENT_FINGER_MOTION];
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touches:touches type:KVW_EVENT_FINGER_UP];
}

/* Taken away by the system (a gesture of its own, a call coming in). */
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touches:touches type:KVW_EVENT_FINGER_UP];
}

/* MARK: Keys */

- (void)key:(int)scancode characters:(NSString *)characters down:(BOOL)down {
    if (!scancode) return;
    int modifier = kvw_scancode_modifier(scancode);
    if (modifier) g_mods = down ? (g_mods | modifier) : (g_mods & ~modifier);
    /* Caps lock is a switch: one press, whichever way it went. */
    if (scancode == 57 && down) g_mods ^= KVW_MOD_CAPS;
    kvw_push_key(self.state.queue, down ? KVW_EVENT_KEY_DOWN : KVW_EVENT_KEY_UP, kvw_keycode(scancode, characters),
                 scancode, g_mods, NO);
}

/* MARK: UIKeyInput */

/* While this view is the first responder the system shows its keyboard, and
   what is typed, on it or on a hardware one, arrives here. */
- (BOOL)canBecomeFirstResponder { return YES; }

/* Always something to delete: Kivy holds the text. */
- (BOOL)hasText { return YES; }

- (void)insertText:(NSString *)text {
    BOOL hardware = g_keys_held > 0;
    if ([text isEqualToString:@"\n"]) {
        /* The on-screen keyboard has no key events of its own. */
        if (!hardware) {
            kvw_push_key(self.state.queue, KVW_EVENT_KEY_DOWN, 13, 40, g_mods, NO);
            kvw_push_key(self.state.queue, KVW_EVENT_KEY_UP, 13, 40, g_mods, NO);
        }
        return;
    }
    text = kvw_printable(text);
    if (text.length) kvw_push_text(self.state.queue, KVW_EVENT_TEXT_INPUT, text, 0, 0);
}

- (void)deleteBackward {
    if (g_keys_held > 0) return;
    kvw_push_key(self.state.queue, KVW_EVENT_KEY_DOWN, 8, 42, g_mods, NO);
    kvw_push_key(self.state.queue, KVW_EVENT_KEY_UP, 8, 42, g_mods, NO);
}

/* Kivy does its own editing: the keyboard changes nothing by itself. */
- (UITextAutocorrectionType)autocorrectionType { return UITextAutocorrectionTypeNo; }
- (UITextAutocapitalizationType)autocapitalizationType { return UITextAutocapitalizationTypeNone; }
- (UITextSpellCheckingType)spellCheckingType { return UITextSpellCheckingTypeNo; }

@end

@implementation KVWViewController

- (void)loadView { self.view = self.state.view; }

- (BOOL)prefersStatusBarHidden { return self.state.fullscreen; }
- (BOOL)prefersHomeIndicatorAutoHidden { return self.state.fullscreen; }

/* The keys of a hardware keyboard come to the first responder: this
   controller while no text is typed (it shows no keyboard), else through
   the view. */
- (BOOL)canBecomeFirstResponder { return YES; }

- (void)presses:(NSSet<UIPress *> *)presses down:(BOOL)down {
    if (@available(iOS 13.4, *)) {
        for (UIPress *press in presses) {
            UIKey *key = press.key;
            if (!key) continue;
            g_keys_held = MAX(0, g_keys_held + (down ? 1 : -1));
            [self.state.view key:(int)key.keyCode characters:key.charactersIgnoringModifiers down:down];
        }
    }
}

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    [self presses:presses down:YES];
    [super pressesBegan:presses withEvent:event];
}

- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    [self presses:presses down:NO];
    [super pressesEnded:presses withEvent:event];
}

- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    [self presses:presses down:NO];
    [super pressesCancelled:presses withEvent:event];
}

@end

/* MARK: - Window state */

@implementation KVWWindowState {
    kvw_queue _queue;
}

- (kvw_queue *)queue { return &_queue; }

- (void)dealloc { kvw_queue_close(&_queue); }

/* Pixels per point: the display's own, so that nothing is scaled once
   more on its way to the glass. */
- (CGFloat)scale {
    UIScreen *screen = self.window.screen ?: UIScreen.mainScreen;
    CGFloat scale = screen.nativeScale;
    return scale > 0 ? scale : 1.0;
}

/* Turned, or given another part of the screen. */
- (void)sizeChanged {
    CGSize size = self.view.bounds.size;
    if (size.width < 1 || size.height < 1) return;
    CGFloat scale = [self scale];
    if (scale != self.reportedScale) {
        self.reportedScale = scale;
        /* The layer's too: the size of what is drawn into. */
        self.view.contentScaleFactor = scale;
        kvw_push_type(self.queue, KVW_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
        kvw_push_type(self.queue, KVW_EVENT_WINDOW_DISPLAY_SCALE_CHANGED);
    }
    if (CGSizeEqualToSize(size, self.reportedSize)) return;
    self.reportedSize = size;
    kvw_push_size(self.queue, KVW_EVENT_WINDOW_RESIZED, (int)size.width, (int)size.height);
}

/* The system's keyboard is, or is about to be, at this place of the screen:
   off it when put away. */
- (void)keyboardAt:(CGRect)screenFrame {
    CGRect frame = [self.view convertRect:[self.window convertRect:screenFrame fromWindow:nil] fromView:nil];
    CGRect covered = CGRectIntersection(self.view.bounds, frame);
    CGFloat height = CGRectIsNull(covered) ? 0 : covered.size.height;
    if (height == self.keyboardHeight) return;
    self.keyboardHeight = height;
    kvw_push_type(self.queue, KVW_EVENT_KEYBOARD_CHANGED);
}

/* Whether the refreshes of a display are this window's frames. */
- (BOOL)ticks {
    return self.testTicks || self.displayLink != nil;
}

/* Takes the refreshes of the screen the window is on now (the main one's
   while it is on none). */
- (void)followScreen {
    UIScreen *screen = nil;
    if (self.frameSync) screen = self.window.screen ?: UIScreen.mainScreen;
    BOOL told = screen != nil && g_teller != nil;
    if (screen == self.linkedScreen && (self.displayLink != nil) == (screen != nil) &&
        (self.toldLink != nil) == told)
        return;
    [self.displayLink invalidate];
    self.displayLink = nil;
    CADisplayLink *old = self.toldLink;
    self.toldLink = nil;
    if (old) kvw_on_teller(^{ [old invalidate]; });
    self.linkedScreen = screen;
    if (!screen) return;
    float rate = kvw_link_rate(screen);
    CADisplayLink *link = [screen displayLinkWithTarget:self selector:@selector(displayLinkFired:)];
    kvw_ask_rate(link, rate);
    /* A test makes up the refreshes itself. */
    link.paused = self.testTicks;
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    self.displayLink = link;
    if (told) {
        CADisplayLink *second = [screen displayLinkWithTarget:g_teller selector:@selector(fired:)];
        kvw_ask_rate(second, rate);
        second.paused = self.testTicks;
        kvw_on_teller(^{ [second addToRunLoop:NSRunLoop.currentRunLoop forMode:NSDefaultRunLoopMode]; });
        self.toldLink = second;
    }
}

/* The links there are, asked for what is wanted now. */
- (void)askRate {
    UIScreen *screen = self.linkedScreen;
    if (!screen) return;
    float rate = kvw_link_rate(screen);
    if (self.displayLink) kvw_ask_rate(self.displayLink, rate);
    CADisplayLink *second = self.toldLink;
    if (second) kvw_on_teller(^{ kvw_ask_rate(second, rate); });
}

- (void)displayLinkFired:(CADisplayLink *)link {
    kvw_frame frame = kvw_link_frame(link);
    /* Told already, by another window on the same display. */
    double told = g_frame_ticked ? g_frame.timestamp : g_frame_taken;
    if (frame.timestamp <= told + frame.period / 4) return;
    [self refreshed:frame];
}

- (void)refreshed:(kvw_frame)frame {
    if (kvw_missed(frame)) return;
    kvw_tell(frame);
    g_frame = frame;
    g_frame_ticked = YES;
    /* Ends the run of the loop kvw_wait_frame() is in, and no other: the
       innermost one is its. */
    if (g_waiting_frame) CFRunLoopStop(CFRunLoopGetMain());
}

@end

static KVWWindowState *kvw_state(kvw_window *window) { return (__bridge KVWWindowState *)(void *)window; }

/* The windows that exist, in no order. Not retained: kvw_window_destroy
   takes a window out. */
static NSHashTable<KVWWindowState *> *kvw_windows(void) {
    static NSHashTable<KVWWindowState *> *windows = nil;
    if (!windows) windows = [NSHashTable weakObjectsHashTable];
    return windows;
}

/* MARK: - Application */

/* What the system does with the application, for every window: in front or
   not is its focus, in the background is minimized. */
@interface KVWApplicationObserver : NSObject
@end

@implementation KVWApplicationObserver

- (void)push:(kvw_event_type)type {
    for (KVWWindowState *state in kvw_windows()) kvw_push_type(state.queue, type);
}

- (void)didBecomeActive:(NSNotification *)notification { [self push:KVW_EVENT_WINDOW_FOCUS_GAINED]; }
- (void)willResignActive:(NSNotification *)notification { [self push:KVW_EVENT_WINDOW_FOCUS_LOST]; }
- (void)didEnterBackground:(NSNotification *)notification { [self push:KVW_EVENT_WINDOW_MINIMIZED]; }

- (void)willEnterForeground:(NSNotification *)notification {
    [self push:KVW_EVENT_WINDOW_RESTORED];
    [self push:KVW_EVENT_WINDOW_EXPOSED];
}

- (void)willTerminate:(NSNotification *)notification { [self push:KVW_EVENT_QUIT]; }

- (void)keyboardWillChangeFrame:(NSNotification *)notification {
    NSValue *frame = notification.userInfo[UIKeyboardFrameEndUserInfoKey];
    if (!frame) return;
    for (KVWWindowState *state in kvw_windows()) [state keyboardAt:frame.CGRectValue];
}

@end

static KVWApplicationObserver *g_observer = nil;
static BOOL g_initialized = NO;
static BOOL g_pumping = NO;

int kvw_init(void) {
    @autoreleasepool {
        if (g_initialized) return 1;
        if (!NSThread.isMainThread || !UIApplication.sharedApplication) {
            NSLog(@"Kivy: a window needs the application running, and Python called from it on the main thread");
            return 0;
        }
        g_initialized = YES;
        g_observer = [[KVWApplicationObserver alloc] init];
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserver:g_observer selector:@selector(didBecomeActive:)
                       name:UIApplicationDidBecomeActiveNotification object:nil];
        [center addObserver:g_observer selector:@selector(willResignActive:)
                       name:UIApplicationWillResignActiveNotification object:nil];
        [center addObserver:g_observer selector:@selector(didEnterBackground:)
                       name:UIApplicationDidEnterBackgroundNotification object:nil];
        [center addObserver:g_observer selector:@selector(willEnterForeground:)
                       name:UIApplicationWillEnterForegroundNotification object:nil];
        [center addObserver:g_observer selector:@selector(willTerminate:)
                       name:UIApplicationWillTerminateNotification object:nil];
        [center addObserver:g_observer selector:@selector(keyboardWillChangeFrame:)
                       name:UIKeyboardWillChangeFrameNotification object:nil];
        return 1;
    }
}

/* Runs the main run loop for what is due, and for no longer than `seconds`
   when there is nothing. */
static void kvw_run_loop(CFTimeInterval seconds) {
    SInt32 result;
    do {
        result = CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, true);
    } while (result == kCFRunLoopRunHandledSource);
    /* What a finger that is scrolling something of the system's needs. */
    do {
        result = CFRunLoopRunInMode((__bridge CFStringRef)UITrackingRunLoopMode, seconds, true);
    } while (result == kCFRunLoopRunHandledSource);
}

void kvw_pump(void) {
    if (g_pumping) return;
    g_pumping = YES;
    g_made_until = CACurrentMediaTime();
    g_taking_waiting = YES;
    @autoreleasepool {
        /* Not no time at all: one pass alone leaves touches behind. */
        kvw_run_loop(0.000002);
    }
    g_taking_waiting = NO;
    g_pumping = NO;
}

int kvw_frame_sync_active(void) {
    for (KVWWindowState *state in kvw_windows()) {
        if ([state ticks]) return 1;
    }
    return 0;
}

int kvw_wait_frame(double timeout, kvw_frame *frame) {
    if (g_pumping) return 0;
    /* The loop is run here first: what was waiting for it is taken as by
       kvw_pump(), a refresh among it too. */
    if (g_made_until == 0) kvw_pump();
    double now = CACurrentMediaTime();
    /* A refresh from before, whose frame is already on the display: too
       late to draw for. So is one that was in time when it came, with more
       done since (kvw_pump() was called again later). */
    if (g_frame_ticked && (g_frame.timestamp < now || kvw_missed(g_frame))) g_frame_ticked = NO;
    if (!g_frame_ticked) {
        if (!kvw_frame_sync_active()) return 0;
        g_pumping = YES;
        g_waiting_frame = YES;
        @autoreleasepool {
            CFAbsoluteTime until = CFAbsoluteTimeGetCurrent() + (timeout < 0 ? 0 : timeout);
            while (!g_frame_ticked && !atomic_load(&g_wait_interrupted)) {
                CFTimeInterval left = until - CFAbsoluteTimeGetCurrent();
                if (left <= 0) break;
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, left, true);
                /* The window may just have been closed. */
                if (!kvw_frame_sync_active()) break;
            }
        }
        g_waiting_frame = NO;
        g_pumping = NO;
    }
    atomic_store(&g_wait_interrupted, false);
    if (!g_frame_ticked) return 0;
    g_frame_ticked = NO;
    g_frame_taken = g_frame.timestamp;
    /* From here on its frame is being made. */
    g_made_until = 0;
    if (frame) *frame = g_frame;
    return 1;
}

void kvw_interrupt_frame_wait(void) {
    atomic_store(&g_wait_interrupted, true);
    kvw_told_signal();
    CFRunLoopRef loop = CFRunLoopGetMain();
    CFRunLoopPerformBlock(loop, kCFRunLoopCommonModes, ^{
        if (g_waiting_frame) CFRunLoopStop(loop);
    });
    CFRunLoopWakeUp(loop);
}

int kvw_frame_fd(void) {
    if (!g_teller) {
        if (pipe(g_told_fds) != 0) {
            g_told_fds[0] = g_told_fds[1] = -1;
            return -1;
        }
        for (int end = 0; end < 2; end++) {
            fcntl(g_told_fds[end], F_SETFL, fcntl(g_told_fds[end], F_GETFL) | O_NONBLOCK);
            fcntl(g_told_fds[end], F_SETFD, FD_CLOEXEC);
        }
        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        NSThread *thread = [[NSThread alloc] initWithBlock:^{
            @autoreleasepool {
                g_teller_loop = (CFRunLoopRef)CFRetain(CFRunLoopGetCurrent());
                /* Something to wait on while no link is there. */
                [NSRunLoop.currentRunLoop addPort:[NSMachPort port] forMode:NSDefaultRunLoopMode];
            }
            dispatch_semaphore_signal(started);
            while (true) CFRunLoopRun();
        }];
        thread.name = @"Kivy display refreshes";
        thread.qualityOfService = NSQualityOfServiceUserInteractive;
        [thread start];
        dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
        g_teller = [KVWRefreshTeller new];
        for (KVWWindowState *state in kvw_windows()) [state followScreen];
    }
    return g_told_fds[0];
}

int kvw_take_frame(kvw_frame *frame) {
    int got = 0;
    double now = CACurrentMediaTime();
    atomic_store(&g_wait_interrupted, false);
    if (g_told_fds[0] < 0) return 0;
    os_unfair_lock_lock(&g_told_lock);
    char bytes[64];
    while (read(g_told_fds[0], bytes, sizeof bytes) > 0) {
    }
    if (g_told_made_until == 0) g_told_made_until = now;
    if (g_told_new) {
        g_told_new = NO;
        g_told_taken = g_told_frame.timestamp;
        /* One whose frame is on the display already is too late to draw
           for. So is one that came while the frame before was still being
           made (see kvw_missed()). */
        if (g_told_frame.timestamp >= now && g_told_frame.timestamp - g_told_frame.period >= g_told_made_until) {
            if (frame) *frame = g_told_frame;
            got = 1;
            g_told_made_until = 0;
        }
    }
    os_unfair_lock_unlock(&g_told_lock);
    return got;
}

/* UIKit has no queue to look into without taking from it: what arrives
   while waiting goes to the windows' queues, as from kvw_pump(). */
void kvw_wait(double timeout) {
    if (g_pumping) return;
    g_pumping = YES;
    @autoreleasepool {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, timeout < 0 ? 1.0e10 : timeout, true);
    }
    g_pumping = NO;
}

int kvw_window_poll_event(kvw_window *window, kvw_event *event) {
    if (!window) return 0;
    return kvw_pop(kvw_state(window).queue, event);
}

void kvw_event_release(kvw_event *event) {
    free(event->text);
    event->text = NULL;
}

int kvw_key_modifiers(void) {
    return g_mods;
}

/* The window takes everything from the system itself. */
const void *kvw_host_api(void) {
    return NULL;
}

const char *kvw_system_theme(void) {
    @autoreleasepool {
        if (!NSThread.isMainThread) return "unknown";
        switch (UIScreen.mainScreen.traitCollection.userInterfaceStyle) {
        case UIUserInterfaceStyleDark: return "dark";
        case UIUserInterfaceStyleLight: return "light";
        default: return "unknown";
        }
    }
}

/* The display stays awake for as long as one window asks for it. */
static void kvw_update_screensaver(void) {
    BOOL block = NO;
    for (KVWWindowState *state in kvw_windows()) block = block || state.blocksScreensaver;
    UIApplication.sharedApplication.idleTimerDisabled = block;
}

void kvw_window_set_allow_screensaver(kvw_window *window, int allow) {
    kvw_state(window).blocksScreensaver = !allow;
    kvw_update_screensaver();
}

/* MARK: - Window */

/* Where the application's windows go: the scene in front, else any. */
static UIWindowScene *kvw_scene(void) {
    UIWindowScene *found = nil;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:[UIWindowScene class]]) continue;
        if (scene.activationState == UISceneActivationStateForegroundActive) return (UIWindowScene *)scene;
        if (!found) found = (UIWindowScene *)scene;
    }
    return found;
}

kvw_window *kvw_window_create(const kvw_window_config *config) {
    @autoreleasepool {
        if (!kvw_init()) return NULL;

        UIWindowScene *scene = kvw_scene();
        UIWindow *window = scene ? [[UIWindow alloc] initWithWindowScene:scene]
                                 : [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
        if (!window) return NULL;

        KVWWindowState *state = [[KVWWindowState alloc] init];
        KVWView *view = [[KVWView alloc] initWithFrame:window.bounds];
        KVWViewController *controller = [[KVWViewController alloc] init];
        view.state = state;
        controller.state = state;
        state.window = window;
        state.view = view;
        state.controller = controller;
        state.fullscreen = config->fullscreen != KVW_FULLSCREEN_OFF;
        state.reportedSize = view.bounds.size;
        state.reportedScale = [state scale];
        view.contentScaleFactor = state.reportedScale;
        window.rootViewController = controller;

        [kvw_windows() addObject:state];
        kvw_window *handle = (kvw_window *)CFBridgingRetain(state);
        if (config->state != KVW_STATE_HIDDEN) kvw_window_show(handle);
        return handle;
    }
}

void kvw_window_destroy(kvw_window *window) {
    if (!window) return;
    @autoreleasepool {
        KVWWindowState *state = CFBridgingRelease(window);
        [kvw_windows() removeObject:state];
        state.blocksScreensaver = NO;
        kvw_update_screensaver();
        state.testTicks = NO;
        kvw_window_set_frame_sync(window, 0);
        kvw_queue_close(state.queue);
        state.window.hidden = YES;
        state.window.rootViewController = nil;
        state.view.state = nil;
        state.controller.state = nil;
    }
}

/* Nothing of the system's holds the loop here: neither is ever called. */
void kvw_window_set_resize_callback(kvw_window *window, kvw_resize_callback callback, void *userdata) {
}

void kvw_window_set_frame_callback(kvw_window *window, kvw_frame_callback callback, void *userdata) {
}

int kvw_window_set_frame_sync(kvw_window *window, int enabled) {
    KVWWindowState *state = kvw_state(window);
    state.frameSync = enabled != 0;
    [state followScreen];
    return 1;
}

double kvw_window_refresh_rate(kvw_window *window) {
    UIScreen *screen = kvw_state(window).window.screen ?: UIScreen.mainScreen;
    return screen ? (double)screen.maximumFramesPerSecond : 0;
}

void kvw_set_frame_rate(double fps) {
    g_frame_rate = fps > 0 ? fps : 0;
    for (KVWWindowState *state in kvw_windows()) [state askRate];
}

void *kvw_window_surface_handle(kvw_window *window) {
    return (__bridge void *)kvw_state(window).view.layer;
}

void *kvw_window_native(kvw_window *window) {
    return (__bridge void *)kvw_state(window).window;
}

void kvw_window_metrics(kvw_window *window, kvw_metrics *metrics) {
    @autoreleasepool {
        KVWWindowState *state = kvw_state(window);
        CGSize size = state.view.bounds.size;
        if (size.width < 1 || size.height < 1) size = state.reportedSize;
        CGFloat scale = [state scale];
        metrics->width = (int)size.width;
        metrics->height = (int)size.height;
        metrics->pixel_width = (int)lround(size.width * scale);
        metrics->pixel_height = (int)lround(size.height * scale);
        metrics->density = scale;
        metrics->display_scale = scale;
        metrics->x = 0;
        metrics->y = 0;
    }
}

void kvw_window_mouse_position(kvw_window *window, double *x, double *y) {
    CGPoint point = kvw_state(window).pointer;
    *x = point.x;
    *y = point.y;
}

/* MARK: - Commands */

/* A window here has no title, border, place or size of its own. */
void kvw_window_set_title(kvw_window *window, const char *title) {
}

void kvw_window_set_size(kvw_window *window, int width, int height) {
}

void kvw_window_set_position(kvw_window *window, int x, int y) {
}

void kvw_window_set_minimum_size(kvw_window *window, int width, int height) {
}

void kvw_window_set_borderless(kvw_window *window, int borderless) {
}

void kvw_window_set_always_on_top(kvw_window *window, int on_top) {
}

void kvw_window_minimize(kvw_window *window) {
}

void kvw_window_maximize(kvw_window *window) {
}

void kvw_window_restore(kvw_window *window) {
}

/* Full screen is without the system's bars over the window. */
void kvw_window_set_fullscreen(kvw_window *window, kvw_fullscreen_mode mode) {
    @autoreleasepool {
        KVWWindowState *state = kvw_state(window);
        BOOL fullscreen = mode != KVW_FULLSCREEN_OFF;
        if (fullscreen == state.fullscreen) return;
        state.fullscreen = fullscreen;
        [state.controller setNeedsStatusBarAppearanceUpdate];
        [state.controller setNeedsUpdateOfHomeIndicatorAutoHidden];
    }
}

int kvw_window_set_opacity(kvw_window *window, double opacity) {
    kvw_state(window).window.alpha = MIN(1.0, MAX(0.0, opacity));
    return 1;
}

double kvw_window_get_opacity(kvw_window *window) {
    return kvw_state(window).window.alpha;
}

void kvw_window_show(kvw_window *window) {
    @autoreleasepool {
        KVWWindowState *state = kvw_state(window);
        if (!state.window.hidden) return;
        [state.window makeKeyAndVisible];
        [state.controller becomeFirstResponder];
        kvw_push_type(state.queue, KVW_EVENT_WINDOW_SHOWN);
    }
}

void kvw_window_hide(kvw_window *window) {
    @autoreleasepool {
        KVWWindowState *state = kvw_state(window);
        if (state.window.hidden) return;
        state.window.hidden = YES;
        kvw_push_type(state.queue, KVW_EVENT_WINDOW_HIDDEN);
    }
}

void kvw_window_raise(kvw_window *window) {
    @autoreleasepool {
        [kvw_state(window).window makeKeyAndVisible];
    }
}

/* The application's icon is the one of its bundle. */
int kvw_window_set_icon(kvw_window *window, const char *path) {
    return 0;
}

/* No cursor of the application's own. */
void kvw_window_set_cursor_visible(kvw_window *window, int visible) {
}

int kvw_window_set_cursor(kvw_window *window, const char *name) {
    return 0;
}

void kvw_window_grab_mouse(kvw_window *window, int grab) {
}

/* On: the view is the first responder, which shows the keyboard. */
void kvw_window_set_text_input(kvw_window *window, int active) {
    @autoreleasepool {
        KVWWindowState *state = kvw_state(window);
        if (state.view.isFirstResponder == (active != 0)) return;
        if (active) {
            [state.view becomeFirstResponder];
        } else {
            [state.view resignFirstResponder];
            [state.controller becomeFirstResponder];
        }
    }
}

/* Not once the user has put the keyboard away. */
int kvw_window_text_input_active(kvw_window *window) {
    return kvw_state(window).view.isFirstResponder ? 1 : 0;
}

double kvw_window_keyboard_height(kvw_window *window) {
    return kvw_state(window).keyboardHeight;
}

/* MARK: - Clipboard */

static UIPasteboard *g_private_pasteboard = nil;

static UIPasteboard *kvw_pasteboard(void) { return g_private_pasteboard ?: UIPasteboard.generalPasteboard; }

void kvw_clipboard_use_private(int private_clipboard) {
    @autoreleasepool {
        if (private_clipboard) {
            if (!g_private_pasteboard) g_private_pasteboard = [UIPasteboard pasteboardWithUniqueName];
        } else if (g_private_pasteboard) {
            [UIPasteboard removePasteboardWithName:g_private_pasteboard.name];
            g_private_pasteboard = nil;
        }
    }
}

int kvw_clipboard_has_text(void) {
    @autoreleasepool {
        return kvw_pasteboard().hasStrings ? 1 : 0;
    }
}

char *kvw_clipboard_get_text(void) {
    @autoreleasepool {
        const char *utf8 = kvw_pasteboard().string.UTF8String;
        return utf8 ? strdup(utf8) : NULL;
    }
}

void kvw_clipboard_free(char *text) { free(text); }

int kvw_clipboard_set_text(const char *text) {
    @autoreleasepool {
        NSString *string = text ? [NSString stringWithUTF8String:text] : nil;
        if (!string) return 0;
        kvw_pasteboard().string = string;
        return 1;
    }
}

/* MARK: - Tests */

int kvw_window_test_event(kvw_window *window, const char *kind, double x, double y, int a, int b, const char *text) {
    @autoreleasepool {
        KVWWindowState *state = kvw_state(window);

        if (!strcmp(kind, "framesync")) {
            /* The display's own refreshes stop: the test's are the only
               ones. */
            state.testTicks = a != 0;
            BOOL paused = state.testTicks;
            state.displayLink.paused = paused;
            CADisplayLink *second = state.toldLink;
            if (second) kvw_on_teller(^{ second.paused = paused; });
            g_frame_ticked = NO;
            g_frame_taken = 0;
            os_unfair_lock_lock(&g_told_lock);
            g_told_new = NO;
            g_told_taken = 0;
            os_unfair_lock_unlock(&g_told_lock);
            return 1;
        }

        if (!strcmp(kind, "frame")) {
            double period = x > 0 ? x : 1.0 / 60;
            if (y <= 0) {
                kvw_frame frame = {CACurrentMediaTime() + period, period};
                [state refreshed:frame];
            } else {
                /* On the main loop, as a display link's: it comes while
                   kvw_wait_frame() waits. */
                __weak KVWWindowState *weak = state;
                CFRunLoopTimerRef timer = CFRunLoopTimerCreateWithHandler(
                    NULL, CFAbsoluteTimeGetCurrent() + y, 0, 0, 0, ^(CFRunLoopTimerRef fired) {
                        kvw_frame frame = {CACurrentMediaTime() + period, period};
                        [weak refreshed:frame];
                    });
                CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
                CFRelease(timer);
            }
            return 1;
        }

        if (!strncmp(kind, "finger", 6)) {
            kvw_event_type type;
            if (!strcmp(kind, "fingerdown")) {
                type = KVW_EVENT_FINGER_DOWN;
            } else if (!strcmp(kind, "fingermove")) {
                type = KVW_EVENT_FINGER_MOTION;
            } else if (!strcmp(kind, "fingerup")) {
                type = KVW_EVENT_FINGER_UP;
            } else {
                return 0;
            }
            [state.view finger:type slot:a point:CGPointMake(x, y) pressure:type == KVW_EVENT_FINGER_UP ? 0.0 : 1.0];
            return 1;
        }

        if (!strcmp(kind, "keyboard")) {
            /* As the system says it: where on the screen. */
            CGRect bounds = state.view.bounds;
            CGRect inView = y > 0 ? CGRectMake(0, bounds.size.height - y, bounds.size.width, y)
                                  : CGRectMake(0, bounds.size.height, bounds.size.width, 0);
            [state keyboardAt:[state.window convertRect:[state.view convertRect:inView toView:nil] toWindow:nil]];
            return 1;
        }

        if (!strcmp(kind, "keydown") || !strcmp(kind, "keyup")) {
            BOOL down = !strcmp(kind, "keydown");
            NSString *characters = text ? [NSString stringWithUTF8String:text] : nil;
            /* The modifiers held are told by their own keys here; a test
               says them with the key. */
            int held = g_mods;
            if (!kvw_scancode_modifier(a) && a != 57) g_mods = b;
            [state.view key:a characters:characters ?: @"" down:down];
            if (!kvw_scancode_modifier(a) && a != 57) g_mods = held;
            /* What the key types, as the text system would hand it over. */
            if (down && state.view.isFirstResponder && characters.length) {
                g_keys_held++;
                [state.view insertText:characters];
                g_keys_held--;
            }
            return 1;
        }
        return 0;
    }
}

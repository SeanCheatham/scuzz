#include "scuzz_embedder.h"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>

#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdatomic.h>

static void enqueue_compose(const char *text);
static void enqueue_text_edit(const char *text);
static void enqueue_key(const char *name, const char *text, int mods, int repeat);
static void enqueue_pointer(SzPointerPhase phase, float x, float y, int button);
static void enqueue_scroll(float x, float y, float dx, float dy);
static void enqueue_resize(int width, int height, double scale);
static int resize_queued(void);
static int event_content_xy(NSEvent *ev, float *x, float *y);
static void mark_user_quit(void);

/* Finder launch has no CLI environment. Read the packaged UI configuration. */
__attribute__((constructor)) static void configure_bundle(void) {
  @autoreleasepool {
    NSBundle *bundle = NSBundle.mainBundle;
    NSDictionary *ui = [bundle objectForInfoDictionaryKey:@"ScuzzUI"];
    if (![bundle.bundleURL.pathExtension isEqualToString:@"app"] ||
        ![ui isKindOfClass:NSDictionary.class])
      return;
    setenv("SCUZZ_UI_RUNTIME", "desktop", 0);
    const char *keys[] = {"SCUZZ_UI_WIDTH", "SCUZZ_UI_HEIGHT", "SCUZZ_UI_SCALE"};
    NSString *labels[] = {@"width", @"height", @"scale"};
    for (int i = 0; i < 3; i++) {
      id value = ui[labels[i]];
      if (value)
        setenv(keys[i], [value description].UTF8String, 0);
    }
  }
}

@interface ScuzzContentView : NSView <NSTextInputClient>
@end

@implementation ScuzzContentView
- (BOOL)isFlipped {
  return YES;
}
- (BOOL)acceptsFirstResponder {
  return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
  (void)event;
  return YES;
}
- (void)viewDidMoveToWindow {
  if (self.window)
    [self.window makeFirstResponder:self];
}
/* AppKit handles window borders before it sends content input here. */
- (NSView *)hitTest:(NSPoint)point {
  return [super hitTest:point] ? self : nil;
}
- (void)pointerEvent:(NSEvent *)event phase:(SzPointerPhase)phase button:(int)button {
  float x, y;
  if (event_content_xy(event, &x, &y))
    enqueue_pointer(phase, x, y, button);
}
- (void)mouseDown:(NSEvent *)event {
  [self pointerEvent:event phase:SZ_POINTER_DOWN button:1];
}
- (void)mouseDragged:(NSEvent *)event {
  [self pointerEvent:event phase:SZ_POINTER_MOVE button:1];
}
- (void)mouseUp:(NSEvent *)event {
  [self pointerEvent:event phase:SZ_POINTER_UP button:1];
}
- (void)rightMouseDown:(NSEvent *)event {
  [self pointerEvent:event phase:SZ_POINTER_DOWN button:3];
}
- (void)rightMouseDragged:(NSEvent *)event {
  [self pointerEvent:event phase:SZ_POINTER_MOVE button:3];
}
- (void)rightMouseUp:(NSEvent *)event {
  [self pointerEvent:event phase:SZ_POINTER_UP button:3];
}
- (void)mouseMoved:(NSEvent *)event {
  [self pointerEvent:event phase:SZ_POINTER_MOVE button:0];
}
- (void)scrollWheel:(NSEvent *)event {
  float x, y;
  if (!event_content_xy(event, &x, &y))
    return;
  float dx = (float)event.scrollingDeltaX;
  float dy = (float)event.scrollingDeltaY;
  if ((event.modifierFlags & NSEventModifierFlagShift) && dx == 0.f) {
    dx = dy;
    dy = 0.f;
  }
  enqueue_scroll(x, y, dx, dy);
}
- (void)keyDown:(NSEvent *)event {
  [self interpretKeyEvents:@[event]];
}
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
  (void)range;
  if (actualRange)
    *actualRange = NSMakeRange(0, 0);
  return NSMakeRect(0, 0, 1, 1);
}
- (NSUInteger)characterIndexForPoint:(NSPoint)point {
  (void)point;
  return 0;
}
- (NSAttributedString *)attributedSubstringForProposedRange:(NSRange)range
                                               actualRange:(NSRangePointer)actualRange {
  (void)range;
  if (actualRange)
    *actualRange = NSMakeRange(0, 0);
  return nil;
}
- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange
         replacementRange:(NSRange)replacementRange {
  NSString *s = nil;
  (void)selectedRange;
  (void)replacementRange;
  if ([string isKindOfClass:[NSAttributedString class]])
    s = [(NSAttributedString *)string string];
  else
    s = (NSString *)string;
  enqueue_compose(s ? [s UTF8String] : "");
}
- (void)unmarkText {
  enqueue_compose("");
}
- (void)insertText:(id)string replacementRange:(NSRange)replacementRange {
  NSString *s = nil;
  (void)replacementRange;
  if ([string isKindOfClass:[NSAttributedString class]])
    s = [(NSAttributedString *)string string];
  else
    s = (NSString *)string;
  enqueue_text_edit(s ? [s UTF8String] : "");
}
- (void)doCommandBySelector:(SEL)selector {
  if (selector == @selector(insertNewline:)) {
    enqueue_key("Enter", "", 0, 0);
    return;
  }
  if (selector == @selector(insertTab:)) {
    enqueue_key("Tab", "", 0, 0);
    return;
  }
  if (selector == @selector(deleteBackward:)) {
    enqueue_key("Backspace", "", 0, 0);
    return;
  }
  if (selector == @selector(deleteForward:)) {
    enqueue_key("Delete", "", 0, 0);
    return;
  }
  if (selector == @selector(moveLeft:)) {
    enqueue_key("ArrowLeft", "", 0, 0);
    return;
  }
  if (selector == @selector(moveRight:)) {
    enqueue_key("ArrowRight", "", 0, 0);
    return;
  }
  if (selector == @selector(moveUp:)) {
    enqueue_key("ArrowUp", "", 0, 0);
    return;
  }
  if (selector == @selector(moveDown:)) {
    enqueue_key("ArrowDown", "", 0, 0);
    return;
  }
  if (selector == @selector(moveToBeginningOfLine:)) {
    enqueue_key("Home", "", 0, 0);
    return;
  }
  if (selector == @selector(moveToEndOfLine:)) {
    enqueue_key("End", "", 0, 0);
    return;
  }
  if (selector == @selector(cancelOperation:)) {
    enqueue_key("Escape", "", 0, 0);
    return;
  }
  if ([self respondsToSelector:selector])
    [super doCommandBySelector:selector];
}
- (BOOL)hasMarkedText {
  return NO;
}
- (NSRange)markedRange {
  return NSMakeRange(NSNotFound, 0);
}
- (NSRange)selectedRange {
  return NSMakeRange(0, 0);
}
- (void)setSelectedRange:(NSRange)range {
  (void)range;
}
- (NSArray<NSAttributedStringKey> *)validAttributesForMarkedText {
  return @[];
}
@end

/* Window resize and backing-scale changes enqueue the shared resize
 * event; the session lays out and paints at the new size next pump. */
@interface ScuzzWindowDelegate : NSObject <NSWindowDelegate>
@end

@implementation ScuzzWindowDelegate
- (void)windowDidResize:(NSNotification *)notification {
  NSWindow *win = [notification object];
  NSView *content = [win contentView];
  CGFloat scale;
  if (!content)
    return;
  scale = [win backingScaleFactor];
  enqueue_resize((int)(content.bounds.size.width + 0.5),
                 (int)(content.bounds.size.height + 0.5), (double)scale);
}
- (void)windowDidChangeBackingProperties:(NSNotification *)notification {
  /* A move across Retina / non-Retina displays changes the scale. */
  [self windowDidResize:notification];
}
@end

#define EVENT_CAP 64
#define TEXT_RING 64
#define TEXT_LEN 128
#define KEY_NAME_LEN 32

static NSWindow *g_win;
static NSView *g_content;
static NSImageView *g_view;
static ScuzzWindowDelegate *g_delegate;
static int g_w;
static int g_h;
static _Atomic int g_ready;
static int g_app_ready;
static _Atomic int g_user_quit;
static _Atomic int g_poll_pending;
static int g_became_visible;
static id g_motion_observer;
static _Atomic int g_motion_active, g_motion_current, g_motion_reported;

static SzInputEvent g_queue[EVENT_CAP];
static int g_q_head;
static int g_q_tail;
static char g_key_bufs[TEXT_RING][KEY_NAME_LEN];
static char g_text_bufs[TEXT_RING][TEXT_LEN];
static int g_text_i;

int sz_embedder_available(void) {
  /* GUI session with a main display (SSH/headless Mac returns 0). */
  return CGMainDisplayID() != kCGNullDirectDisplay ? 1 : 0;
}

int sz_embedder_alive(void) {
  return !atomic_load(&g_user_quit) && sz_embedder_available();
}

/* AppKit must run on the process main thread. The Scuzz IO runtime often
 * executes on a large-stack worker. Hop through the main queue (main parks in
 * CFRunLoop - see sz_runtime_main_args). */
static void on_main(void (^block)(void)) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

/* Same hop, but do not wait when AppKit is already busy.
 * Return 1 when the block finished. A late block must not use the
 * caller's stack. A stalled window must not hide the desktop runtime. */
static int on_main_soon(void (^block)(void)) {
  if ([NSThread isMainThread]) {
    block();
    return 1;
  }
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  dispatch_async(dispatch_get_main_queue(), ^{
    block();
    dispatch_semaphore_signal(done);
  });
  return dispatch_semaphore_wait(
             done, dispatch_time(DISPATCH_TIME_NOW,
                                 (int64_t)NSEC_PER_SEC / 4)) == 0;
}

int sz_embedder_reduced_motion(void) {
  on_main_soon(^{
    NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
    if (!g_motion_observer) {
      int reduced;
      g_motion_observer = [workspace.notificationCenter
          addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
          object:workspace queue:NSOperationQueue.mainQueue
          usingBlock:^(NSNotification *notification) {
            (void)notification;
            if (atomic_load(&g_motion_active))
              atomic_store(&g_motion_current,
                           workspace.accessibilityDisplayShouldReduceMotion != NO);
          }];
      reduced = workspace.accessibilityDisplayShouldReduceMotion != NO;
      atomic_store(&g_motion_current, reduced);
      atomic_store(&g_motion_reported, reduced);
      atomic_store(&g_motion_active, 1);
    }
  });
  return atomic_load(&g_motion_current);
}

struct ScaleJob {
  double scale;
  int done;
};

double sz_embedder_display_scale(void) {
  struct ScaleJob *job;
  double scale = 1.0;
  if (!sz_embedder_available())
    return 1.0;
  job = calloc(1, sizeof *job);
  if (!job)
    return 1.0;
  job->scale = 1.0;
  if (on_main_soon(^{
        NSScreen *screen = [NSScreen mainScreen];
        if (screen)
          job->scale = (double)[screen backingScaleFactor];
        if (job->scale < 1.0)
          job->scale = 1.0;
        if (__sync_lock_test_and_set(&job->done, 1))
          free(job);
      }))
    scale = job->scale;
  if (__sync_lock_test_and_set(&job->done, 1))
    free(job);
  return scale;
}

static int q_full(void) {
  return ((g_q_tail + 1) % EVENT_CAP) == g_q_head;
}

static int text_slot_queued(const char *slot) {
  int i;
  for (i = g_q_head; i != g_q_tail; i = (i + 1) % EVENT_CAP) {
    if (g_queue[i].kind == SZ_INPUT_KEY &&
        (g_queue[i].key == slot || g_queue[i].text == slot))
      return 1;
  }
  return 0;
}

static void stash_key_text(const char *name, const char *text, const char **out_key,
                           const char **out_text) {
  size_t nk;
  size_t nt;
  char *kdst;
  char *tdst;
  if (!name)
    name = "";
  if (!text)
    text = "";
  nk = strlen(name);
  nt = strlen(text);
  if (nk >= KEY_NAME_LEN)
    nk = KEY_NAME_LEN - 1;
  if (nt >= TEXT_LEN)
    nt = TEXT_LEN - 1;
  kdst = g_key_bufs[g_text_i];
  tdst = g_text_bufs[g_text_i];
  g_text_i = (g_text_i + 1) % TEXT_RING;
  memcpy(kdst, name, nk);
  kdst[nk] = '\0';
  memcpy(tdst, text, nt);
  tdst[nt] = '\0';
  *out_key = kdst;
  *out_text = tdst;
}

static int q_push(const SzInputEvent *ev) {
  int next;
  if (!ev)
    return 0;
  next = (g_q_tail + 1) % EVENT_CAP;
  if (next == g_q_head)
    return 0;
  g_queue[g_q_tail] = *ev;
  g_q_tail = next;
  return 1;
}

static int resize_queued(void) {
  int i;
  for (i = g_q_head; i != g_q_tail; i = (i + 1) % EVENT_CAP)
    if (g_queue[i].kind == SZ_INPUT_RESIZE)
      return 1;
  return 0;
}

static void enqueue_resize(int width, int height, double scale) {
  SzInputEvent ev;
  if (width <= 0 || height <= 0)
    return;
  /* Coalesce consecutive resizes. A live-resize storm must not fill the
   * queue and starve key events. */
  if (g_q_head != g_q_tail) {
    SzInputEvent *last = &g_queue[(g_q_tail + EVENT_CAP - 1) % EVENT_CAP];
    if (last->kind == SZ_INPUT_RESIZE) {
      last->width = width;
      last->height = height;
      last->scale = scale;
      return;
    }
  }
  memset(&ev, 0, sizeof(ev));
  ev.kind = SZ_INPUT_RESIZE;
  ev.width = width;
  ev.height = height;
  ev.scale = scale;
  q_push(&ev);
}

static int cocoa_drain_events(void) {
  int quit = 0;
  for (;;) {
    NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                     untilDate:[NSDate distantPast]
                                        inMode:NSDefaultRunLoopMode
                                       dequeue:YES];
    if (!ev)
      break;

    [NSApp sendEvent:ev];
  }
  /* orderFront can stay invisible for one turn. Quit only after the
   * window has been on screen and then goes away. A minimized window
   * is not visible; minimize is not quit. */
  if (g_win && ([g_win isVisible] || [g_win isMiniaturized]))
    g_became_visible = 1;
  else if (g_became_visible && g_win && ![g_win isVisible] &&
           ![g_win isMiniaturized])
    quit = 1;
  return quit;
}

int sz_embedder_poll_event(SzInputEvent *out) {
  if (!out) return 0;
  if (atomic_load(&g_ready) && !atomic_load(&g_user_quit) &&
      !atomic_exchange(&g_poll_pending, 1)) {
    on_main_soon(^{
      @autoreleasepool {
        if (cocoa_drain_events())
          mark_user_quit();
      }
      atomic_store(&g_poll_pending, 0);
    });
  }
  int reduced = atomic_load(&g_motion_current);
  if (atomic_load(&g_motion_active) && reduced != atomic_load(&g_motion_reported)) {
    atomic_store(&g_motion_reported, reduced);
    *out = (SzInputEvent){.kind = SZ_INPUT_REDUCED_MOTION, .reduced_motion = reduced};
    return 1;
  }
  if (g_q_head == g_q_tail)
    return 0;
  *out = g_queue[g_q_head];
  g_q_head = (g_q_head + 1) % EVENT_CAP;
  return 1;
}

static void enqueue_pointer(SzPointerPhase phase, float x, float y, int button) {
  SzInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = SZ_INPUT_POINTER;
  ev.pointer_phase = phase;
  ev.pointer_button = button;
  ev.x = x;
  ev.y = y;
  q_push(&ev);
}

static void enqueue_scroll(float x, float y, float dx, float dy) {
  SzInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = SZ_INPUT_SCROLL;
  ev.x = x;
  ev.y = y;
  ev.dx = dx;
  ev.dy = dy;
  q_push(&ev);
}

static void stash_text_only(const char *text, const char **out) {
  size_t nt;
  char *tdst;
  if (!out)
    return;
  if (!text)
    text = "";
  nt = strlen(text);
  if (nt >= TEXT_LEN)
    nt = TEXT_LEN - 1;
  tdst = g_text_bufs[g_text_i];
  g_text_i = (g_text_i + 1) % TEXT_RING;
  memcpy(tdst, text, nt);
  tdst[nt] = '\0';
  *out = tdst;
}

static void enqueue_compose(const char *text) {
  SzInputEvent ev;
  const char *t;
  if (q_full())
    return;
  stash_text_only(text, &t);
  memset(&ev, 0, sizeof(ev));
  ev.kind = SZ_INPUT_COMPOSE;
  ev.text = t;
  q_push(&ev);
}

static void enqueue_text_edit(const char *text) {
  SzInputEvent ev;
  const char *t;
  if (q_full())
    return;
  stash_text_only(text ? text : "", &t);
  memset(&ev, 0, sizeof(ev));
  ev.kind = SZ_INPUT_TEXT_EDIT;
  ev.text = t;
  q_push(&ev);
}

static void enqueue_key(const char *name, const char *text, int mods, int repeat) {
  SzInputEvent ev;
  const char *k;
  const char *t;
  if (q_full() || text_slot_queued(g_key_bufs[g_text_i]) ||
      text_slot_queued(g_text_bufs[g_text_i]))
    return;
  stash_key_text(name, text, &k, &t);
  memset(&ev, 0, sizeof(ev));
  ev.kind = SZ_INPUT_KEY;
  ev.key = k;
  ev.text = t;
  ev.key_mods = mods;
  ev.key_repeat = repeat ? 1 : 0;
  q_push(&ev);
}

/* Convert a window event to Scuzz layout coords. 0 if outside the content view. */
static int event_content_xy(NSEvent *ev, float *x, float *y) {
  NSView *content;
  NSPoint loc;
  NSPoint inView;
  if (!ev || !g_win || ev.window != g_win || !x || !y)
    return 0;
  content = [g_win contentView];
  if (!content)
    return 0;
  loc = [ev locationInWindow];
  inView = [content convertPoint:loc fromView:nil];
  if (!NSPointInRect(inView, [content bounds]))
    return 0;
  *x = (float)inView.x;
  *y = (float)inView.y;
  return 1;
}

static void ensure_app(void) {
  if (g_app_ready)
    return;
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  /* NSApplication.run calls this before it starts its event loop. Scuzz
   * owns the event pump, so complete the AppKit launch here. */
  [NSApp finishLaunching];
  g_app_ready = 1;
}

static void shutdown_on_main(void) {
  atomic_store(&g_motion_active, 0);
  if (g_motion_observer) {
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:g_motion_observer];
    g_motion_observer = nil;
  }
  atomic_store(&g_motion_current, 0);
  atomic_store(&g_motion_reported, 0);
  if (g_win) {
    [g_win setDelegate:nil];
    [g_win orderOut:nil];
    [g_win close];
    g_win = nil;
  }
  g_delegate = nil;
  g_content = nil;
  g_view = nil;
  atomic_store(&g_ready, 0);
  g_became_visible = 0;
  g_w = g_h = 0;
  g_q_head = g_q_tail = 0;
}

static void mark_user_quit(void) {
  atomic_store(&g_user_quit, 1);
  sz_embedder_shutdown();
}

static int ensure_window_on_main(const char *title, int width, int height) {
  if (atomic_load(&g_ready)) {
    /* App-driven size change (inject `resize`): move the window to the
     * frame. A queued resize event means the user is resizing; the next
     * present catches up. Never fight the user. */
    if ((g_w != width || g_h != height) && !resize_queued()) {
      [g_win setContentSize:NSMakeSize((CGFloat)width, (CGFloat)height)];
      g_w = width;
      g_h = height;
    }
    return 1;
  }

  atomic_store(&g_user_quit, 0);
  ensure_app();

  NSRect rect = NSMakeRect(100, 100, (CGFloat)width, (CGFloat)height);
  NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                     NSWindowStyleMaskMiniaturizable |
                     NSWindowStyleMaskResizable;
  g_win = [[NSWindow alloc] initWithContentRect:rect
                                      styleMask:style
                                        backing:NSBackingStoreBuffered
                                          defer:NO];
  if (!g_win) {
    fprintf(stderr, "scuzz embedder: cannot create NSWindow\n");
    return 0;
  }

  NSString *nsTitle =
      title ? [NSString stringWithUTF8String:title] : @"Scuzz Lang";
  [g_win setTitle:nsTitle];
  [g_win setReleasedWhenClosed:NO];
  [g_win setContentMinSize:NSMakeSize(64, 64)];
  g_delegate = [[ScuzzWindowDelegate alloc] init];
  [g_win setDelegate:g_delegate];
  /* The green button enters full screen. Managed keeps Spaces behavior. */
  [g_win setCollectionBehavior:NSWindowCollectionBehaviorFullScreenPrimary |
                               NSWindowCollectionBehaviorManaged |
                               NSWindowCollectionBehaviorFullScreenAllowsTiling];

  g_content = [[ScuzzContentView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
  g_view = [[NSImageView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
  [g_view setImageScaling:NSImageScaleAxesIndependently];
  [g_view setAnimates:NO];
  /* Track the window during a live resize; the stretch holds until the
   * next present lands a frame at the new size. */
  [g_view setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
  [g_content addSubview:g_view];
  [g_win setContentView:g_content];
  [g_win setAcceptsMouseMovedEvents:YES];
  [g_win makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];

  g_w = width;
  g_h = height;
  atomic_store(&g_ready, 1);
  fprintf(stderr, "scuzz embedder: Cocoa window %dx%d\n", width, height);
  return 1;
}

struct PresentJob {
  char *title;
  uint8_t *px;
  size_t need;
  int point_w;
  int point_h;
  int pixel_w;
  int pixel_h;
  int ok;
  int done;
};

int sz_embedder_present(const char *title, int point_w, int point_h,
                        int pixel_w, int pixel_h, const uint8_t *rgba,
                        size_t nbytes) {
  struct PresentJob *job;
  size_t need;
  int finished;
  int ok;

  if (atomic_load(&g_user_quit))
    return 0;
  if (!rgba || point_w <= 0 || point_h <= 0 || pixel_w <= 0 || pixel_h <= 0)
    return 0;
  need = (size_t)pixel_w * (size_t)pixel_h * 4;
  if (nbytes < need)
    return 0;
  if (!sz_embedder_available())
    return 0;
  job = calloc(1, sizeof *job);
  if (!job)
    return 0;
  job->title = strdup(title ? title : "Scuzz Lang");
  job->px = malloc(need);
  if (!job->title || !job->px) {
    free(job->title);
    free(job->px);
    free(job);
    return 0;
  }
  memcpy(job->px, rgba, need);
  job->need = need;
  job->point_w = point_w;
  job->point_h = point_h;
  job->pixel_w = pixel_w;
  job->pixel_h = pixel_h;

  finished = on_main_soon(^{
    @autoreleasepool {
      if (ensure_window_on_main(job->title, job->point_w, job->point_h)) {
        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:NULL
                          pixelsWide:job->pixel_w
                          pixelsHigh:job->pixel_h
                       bitsPerSample:8
                     samplesPerPixel:4
                            hasAlpha:YES
                            isPlanar:NO
                      colorSpaceName:NSDeviceRGBColorSpace
                         bytesPerRow:(NSInteger)job->pixel_w * 4
                        bitsPerPixel:32];
        if (!rep || ![rep bitmapData]) {
          fprintf(stderr, "scuzz embedder: bitmap alloc failed\n");
        } else {
          memcpy([rep bitmapData], job->px, job->need);
          /* Point size + pixel buffer -> sharp Retina blit (no stretch upsample). */
          [rep setSize:NSMakeSize((CGFloat)job->point_w, (CGFloat)job->point_h)];
          NSImage *image = [[NSImage alloc]
              initWithSize:NSMakeSize((CGFloat)job->point_w, (CGFloat)job->point_h)];
          [image addRepresentation:rep];
          [g_view setImageScaling:NSImageScaleAxesIndependently];
          [g_view setImage:image];
          [g_view setNeedsDisplay:YES];
          [g_win displayIfNeeded];
          if (cocoa_drain_events())
            mark_user_quit();
          job->ok = 1;
        }
      }
      free(job->title);
      free(job->px);
      job->title = NULL;
      job->px = NULL;
      if (__sync_lock_test_and_set(&job->done, 1))
        free(job);
    }
  });
  if (!finished) {
    if (__sync_lock_test_and_set(&job->done, 1))
      free(job);
    return 1;
  }
  ok = job->ok;
  if (__sync_lock_test_and_set(&job->done, 1))
    free(job);
  return ok;
}

int sz_embedder_clipboard_set(const char *text) {
  __block int ok = 0;
  NSString *s = [NSString stringWithUTF8String:text ? text : ""];
  if (!s)
    s = @"";
  on_main(^{
    @autoreleasepool {
      NSPasteboard *pb = [NSPasteboard generalPasteboard];
      [pb clearContents];
      ok = [pb setString:s forType:NSPasteboardTypeString] ? 1 : 0;
    }
  });
  return ok;
}

char *sz_embedder_clipboard_get(void) {
  __block char *out = NULL;
  on_main(^{
    @autoreleasepool {
      NSPasteboard *pb = [NSPasteboard generalPasteboard];
      NSString *s = [pb stringForType:NSPasteboardTypeString];
      const char *u = s ? [s UTF8String] : NULL;
      if (u) {
        size_t n = strlen(u);
        out = (char *)malloc(n + 1);
        if (out)
          memcpy(out, u, n + 1);
      }
    }
  });
  return out;
}

/* Do not block worker exit when AppKit stalls on the main thread. */
void sz_embedder_shutdown(void) {
  atomic_store(&g_motion_active, 0);
  on_main_soon(^{
    @autoreleasepool {
      shutdown_on_main();
    }
  });
}

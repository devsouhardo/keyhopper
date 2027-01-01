// macOS input backend. An event tap captures and suppresses local input. The
// receiver posts events. Streams, locks and processes live in posix.c.
#include "input.h"
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOLLEvent.h>
#include <IOKit/hidsystem/ev_keymap.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <IOKit/hidsystem/IOHIDShared.h>
#include <errno.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

uint64_t kh_now(void);
enum { MAGIC = 0x6b686f70, SYSTEM_DEFINED = 14 }; // "khop", NX_SYSDEFINED

int kh_runtime(char *buf, size_t size) {
    // Same private per-user directory from a desktop session and from sshd.
    size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, buf, size);
    if (!n || n > size) return -1;
    n--; // terminator
    while (n > 1 && buf[n - 1] == '/') n--;
    return (int)n;
}

// ---- Keys ------------------------------------------------------------------

static const struct { uint16_t code; uint8_t type; } media[] = {
    {115, NX_KEYTYPE_SOUND_UP}, {114, NX_KEYTYPE_SOUND_DOWN}, {113, NX_KEYTYPE_MUTE},
    {225, NX_KEYTYPE_BRIGHTNESS_UP}, {224, NX_KEYTYPE_BRIGHTNESS_DOWN}, {164, NX_KEYTYPE_PLAY},
    {163, NX_KEYTYPE_NEXT}, {165, NX_KEYTYPE_PREVIOUS}, {163, NX_KEYTYPE_FAST},
    {165, NX_KEYTYPE_REWIND}, {161, NX_KEYTYPE_EJECT}, {230, NX_KEYTYPE_ILLUMINATION_UP},
    {229, NX_KEYTYPE_ILLUMINATION_DOWN}, {228, NX_KEYTYPE_ILLUMINATION_TOGGLE},
};
enum { MEDIA = sizeof media / sizeof *media };

// The device bit distinguishes left from right within a modifier family.
static const struct { uint8_t key; uint32_t device; CGEventFlags family; } modifiers[] = {
    {59, NX_DEVICELCTLKEYMASK, kCGEventFlagMaskControl}, {62, NX_DEVICERCTLKEYMASK, kCGEventFlagMaskControl},
    {56, NX_DEVICELSHIFTKEYMASK, kCGEventFlagMaskShift}, {60, NX_DEVICERSHIFTKEYMASK, kCGEventFlagMaskShift},
    {55, NX_DEVICELCMDKEYMASK, kCGEventFlagMaskCommand}, {54, NX_DEVICERCMDKEYMASK, kCGEventFlagMaskCommand},
    {58, NX_DEVICELALTKEYMASK, kCGEventFlagMaskAlternate}, {61, NX_DEVICERALTKEYMASK, kCGEventFlagMaskAlternate},
    {63, 0, kCGEventFlagMaskSecondaryFn},
};
enum { MODIFIERS = sizeof modifiers / sizeof *modifiers };

// Apple's ISO keyboards exchange the key beside 1 with the one beside Shift.
static int iso_layout;
static void find_layout(void) { iso_layout = KBGetLayoutType(LMGetKbdType()) == kKeyboardISO; }
static int iso_swap(int key) { return iso_layout && (key == 10 || key == 50) ? 60 - key : key; }
static int from_mac(int key) {
    key = iso_swap(key);
    for (int i = 0; i < KEYMAP; i++)
        if (keymap[i].mac == key && key != NO_KEY) return keymap[i].code;
    return 0;
}
static int to_mac(int code) {
    for (int i = 0; i < KEYMAP; i++)
        if (keymap[i].code == code && keymap[i].mac != NO_KEY) return iso_swap(keymap[i].mac);
    return -1;
}

static int natural_scroll(void) {
    Boolean found = false;
    Boolean on = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"),
                                                 kCFPreferencesAnyApplication, &found);
    return !found || on;
}

// Media keys only exist as AppKit events.
static id ns_event_class(void) { return (id)objc_getClass("NSEvent"); }

// ---- Sender: capture -------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int rd, wr, grabbed;
    uint8_t held[KEY_BYTES];  // state seen by the tap
    uint8_t owed[KEY_BYTES];  // presses hidden locally, whose release must be too
} dev[2] = {{.rd = -1, .wr = -1}, {.rd = -1, .wr = -1}};
static CFMachPortRef tap;
static CFRunLoopRef tap_loop;
static pthread_t tap_thread;
static int tap_state; // 0 stopped, 1 starting, 2 running, 3 draining, -1 failed
static pthread_cond_t tap_changed = PTHREAD_COND_INITIALIZER;
static int natural, wheel_acc[2];
static double scroll_rest[2];
static CGPoint anchor;

// Each batch is far below PIPE_BUF, so records never split.
static void emit(int d, struct event *e, int n) {
    if (dev[d].wr < 0 || !n) return;
    e[n++] = (struct event){.type = EV_SYN};
    if (write(dev[d].wr, e, n * sizeof *e) < 0 && errno == EAGAIN && dev[d].grabbed) {
        // Report lost input like the kernel does. The sender then stops. Make
        // room first, since a full pipe cannot carry the report either.
        struct event drop[64];
        ssize_t ignored = read(dev[d].rd, drop, sizeof drop);
        (void)ignored;
        struct event lost = {.type = EV_SYN, .code = 3};
        ignored = write(dev[d].wr, &lost, sizeof lost);
    }
}

static int draining(void) { return any_bit(dev[0].owed) || any_bit(dev[1].owed); }

// Record one transition. Return whether the local system must not see it.
static int transition(int d, int code, int down, int repeat) {
    int hide = dev[d].grabbed || get_bit(dev[d].owed, code);
    if (!repeat && code) {
        struct event e[2] = {{.type = EV_KEY, .code = code, .value = down}};
        set_bit(dev[d].held, code, down);
        set_bit(dev[d].owed, code, down && dev[d].grabbed);
        emit(d, e, 1);
    }
    return hide;
}

static int on_flags(CGEventRef event) {
    int key = (int)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    CGEventFlags flags = CGEventGetFlags(event);
    int code = from_mac(key);
    if (key == 57) { // Caps Lock reports one change per press
        int hide = transition(0, code, 1, 0);
        transition(0, code, 0, 0);
        return hide;
    }
    for (int i = 0; i < MODIFIERS; i++) {
        if (modifiers[i].key != key) continue;
        CGEventFlags sides = 0;
        for (int j = 0; j < MODIFIERS; j++)
            if (modifiers[j].family == modifiers[i].family) sides |= modifiers[j].device;
        int down = (flags & modifiers[i].family) != 0;
        // Some virtual keyboards omit the side. Fall back to alternating.
        if (flags & sides) down = (flags & modifiers[i].device) != 0;
        else if (down && sides) down = !get_bit(dev[0].held, code);
        return transition(0, code, down, 0);
    }
    return dev[0].grabbed;
}

static int on_media(CGEventRef event) {
    id pool = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSAutoreleasePool"), sel_registerName("new"));
    int hide = 0;
    id ns = ((id (*)(id, SEL, CGEventRef))objc_msgSend)(ns_event_class(), sel_registerName("eventWithCGEvent:"), event);
    if (ns && ((short (*)(id, SEL))objc_msgSend)(ns, sel_registerName("subtype")) == NX_SUBTYPE_AUX_CONTROL_BUTTONS) {
        long data = ((long (*)(id, SEL))objc_msgSend)(ns, sel_registerName("data1"));
        int type = data >> 16 & 0xffff, down = (data >> 8 & 0xff) == NX_KEYDOWN, code = 0;
        for (int i = 0; i < MEDIA && !code; i++) if (media[i].type == type) code = media[i].code;
        // Unknown system keys, such as power, always stay local.
        if (code) hide = transition(0, code, down, data & 1);
    }
    ((void (*)(id, SEL))objc_msgSend)(pool, sel_registerName("drain"));
    return hide;
}

static int on_scroll(CGEventRef event) {
    struct event e[5];
    int n = 0, v[2];
    for (int axis = 0; axis < 2; axis++) {
        double amount;
        if (CGEventGetIntegerValueField(event, kCGScrollWheelEventIsContinuous)) {
            amount = CGEventGetDoubleValueField(event, axis ? kCGScrollWheelEventPointDeltaAxis2
                                                            : kCGScrollWheelEventPointDeltaAxis1) * 120 / 53;
        } else {
            amount = 120.0 * CGEventGetIntegerValueField(event, axis ? kCGScrollWheelEventDeltaAxis2
                                                                     : kCGScrollWheelEventDeltaAxis1);
        }
        // Send the device's own direction. The receiver applies its setting.
        // Quartz counts left as positive, evdev counts right.
        if (!!natural != axis) amount = -amount;
        scroll_rest[axis] += amount;
        v[axis] = (int)scroll_rest[axis];
        scroll_rest[axis] -= v[axis];
    }
    n += wheel_events(e + n, &wheel_acc[0], 0, v[0]);
    n += wheel_events(e + n, &wheel_acc[1], 1, v[1]);
    emit(1, e, n);
    return dev[1].grabbed;
}

static int on_move(CGEventRef event) {
    struct event e[3];
    int n = 0;
    int dx = (int)CGEventGetIntegerValueField(event, kCGMouseEventDeltaX);
    int dy = (int)CGEventGetIntegerValueField(event, kCGMouseEventDeltaY);
    if (dx) e[n++] = (struct event){.type = EV_REL, .code = REL_X, .value = dx};
    if (dy) e[n++] = (struct event){.type = EV_REL, .code = REL_Y, .value = dy};
    emit(1, e, n);
    if (!dev[1].grabbed) return 0;
    // The pointer is detached from the mouse. Pull it back if it still drifts.
    CGPoint at = CGEventGetLocation(event);
    if (hypot(at.x - anchor.x, at.y - anchor.y) > 200) CGWarpMouseCursorPosition(anchor);
    return 1;
}

static CGEventRef on_event(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *context) {
    (void)proxy; (void)context;
    int hide = 0;
    if (type != kCGEventTapDisabledByTimeout && type != kCGEventTapDisabledByUserInput &&
        CGEventGetIntegerValueField(event, kCGEventSourceUserData) == MAGIC) return event;
    pthread_mutex_lock(&lock);
    switch ((int)type) {
    case kCGEventTapDisabledByTimeout:
    case kCGEventTapDisabledByUserInput:
        // Some input already went to the local system. Stop instead of guessing.
        for (int d = 0; d < 2; d++) if (dev[d].grabbed && dev[d].wr >= 0) {
            struct event lost = {.type = EV_SYN, .code = 3};
            ssize_t ignored = write(dev[d].wr, &lost, sizeof lost);
            (void)ignored;
        }
        memset(dev[0].owed, 0, KEY_BYTES);
        memset(dev[1].owed, 0, KEY_BYTES);
        if (tap) CGEventTapEnable(tap, true);
        break;
    case kCGEventKeyDown:
    case kCGEventKeyUp: {
        int code = from_mac((int)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
        int repeat = type == kCGEventKeyDown && CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat);
        hide = transition(0, code, type == kCGEventKeyDown, repeat);
        break;
    }
    case kCGEventFlagsChanged: hide = on_flags(event); break;
    case SYSTEM_DEFINED: hide = on_media(event); break;
    case kCGEventScrollWheel: hide = on_scroll(event); break;
    case kCGEventMouseMoved:
    case kCGEventLeftMouseDragged:
    case kCGEventRightMouseDragged:
    case kCGEventOtherMouseDragged: hide = on_move(event); break;
    default: {
        int down = type == kCGEventLeftMouseDown || type == kCGEventRightMouseDown || type == kCGEventOtherMouseDown;
        int64_t button = CGEventGetIntegerValueField(event, kCGMouseEventButtonNumber);
        hide = transition(1, button >= 0 && button < 5 ? BTN_L + (int)button : 0, down, 0);
    }
    }
    if (tap_state == 3 && !draining()) CFRunLoopStop(CFRunLoopGetCurrent());
    pthread_mutex_unlock(&lock);
    return hide ? NULL : event;
}

static void *tap_main(void *context) {
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) |
                       CGEventMaskBit(kCGEventFlagsChanged) | CGEventMaskBit(SYSTEM_DEFINED);
    // Without a shared pointer, never wake for mouse motion.
    if (context) mask |= CGEventMaskBit(kCGEventMouseMoved) | CGEventMaskBit(kCGEventScrollWheel) |
        CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) |
        CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp) |
        CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp) |
        CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) |
        CGEventMaskBit(kCGEventOtherMouseDragged);
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    CFMachPortRef port = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap,
                                          kCGEventTapOptionDefault, mask, on_event, NULL);
    CFRunLoopSourceRef source = port ? CFMachPortCreateRunLoopSource(NULL, port, 0) : NULL;
    pthread_mutex_lock(&lock);
    tap = port;
    tap_loop = CFRunLoopGetCurrent();
    tap_state = source ? 2 : -1;
    pthread_cond_broadcast(&tap_changed);
    pthread_mutex_unlock(&lock);
    if (source) {
        CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
        // A stop requested before the loop starts would be lost. Recheck.
        for (;;) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 3600, false);
            pthread_mutex_lock(&lock);
            int stop = tap_state == 3 && !draining();
            if (stop) { tap = NULL; tap_state = 0; pthread_cond_broadcast(&tap_changed); }
            pthread_mutex_unlock(&lock);
            if (stop) break;
        }
        CGEventTapEnable(port, false);
        CFRelease(source);
    }
    if (port) { CFMachPortInvalidate(port); CFRelease(port); }
    return NULL;
}

// Key state according to the hardware, independent of the tap.
static void hardware(int d, uint8_t *bits) {
    memset(bits, 0, KEY_BYTES);
    if (d == 0) {
        for (int key = 0; key < 128; key++)
            if (key != 57 && CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, (CGKeyCode)key))
                set_bit(bits, from_mac(key), 1);
    } else {
        for (int b = 0; b < 5; b++)
            if (CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, (CGMouseButton)b)) set_bit(bits, BTN_L + b, 1);
    }
}

// Start on demand, after discovery settled which devices take part.
static int start_tap(void) {
    pthread_mutex_lock(&lock);
    if (tap_state == 3) tap_state = 2; // resumed before the old keys were released
    if (tap_state <= 0) {
        natural = natural_scroll();
        find_layout();
        for (int d = 0; d < 2; d++) hardware(d, dev[d].held);
        tap_state = 1;
        if (pthread_create(&tap_thread, NULL, tap_main, dev[1].wr >= 0 ? (void *)1 : NULL)) tap_state = -1;
        else pthread_detach(tap_thread);
        while (tap_state == 1) pthread_cond_wait(&tap_changed, &lock);
    }
    int ok = tap_state == 2;
    pthread_mutex_unlock(&lock);
    return ok;
}

int kh_event(const char *name, size_t len) {
    if (len != 6 || memcmp(name, "event", 5) || name[5] < '0' || name[5] > '1') return -1;
    int d = name[5] - '0', p[2];
    const void *keys[] = {kAXTrustedCheckOptionPrompt}, *values[] = {kCFBooleanTrue};
    CFDictionaryRef ask = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
    Boolean trusted = AXIsProcessTrustedWithOptions(d ? NULL : ask);
    CFRelease(ask);
    if (!trusted) return -2;
    if (dev[d].rd >= 0 || pipe(p)) return -1;
    for (int i = 0; i < 2; i++) {
        fcntl(p[i], F_SETFL, O_NONBLOCK);
        fcntl(p[i], F_SETFD, FD_CLOEXEC);
    }
    pthread_mutex_lock(&lock);
    dev[d].rd = p[0];
    dev[d].wr = p[1];
    pthread_mutex_unlock(&lock);
    return p[0];
}

static int source_of(int fd) {
    return fd < 0 ? -1 : fd == dev[0].rd ? 0 : fd == dev[1].rd ? 1 : -1;
}

int kh_query(int fd, int kind, void *buf, size_t n) {
    int d = source_of(fd);
    if (d < 0) return -1;
    if (kind == -4) {
        if (n != KEY_BYTES || !start_tap()) return -1;
        uint8_t now[KEY_BYTES];
        hardware(d, now);
        pthread_mutex_lock(&lock);
        // The tap sees a release first. Before a grab, the hardware state
        // corrects a release that happened while the tap was starting.
        if (!dev[d].grabbed) for (int i = 0; i < KEY_BYTES; i++) dev[d].held[i] &= now[i];
        memcpy(buf, dev[d].held, KEY_BYTES);
        pthread_mutex_unlock(&lock);
        return 0;
    }
    uint8_t keys[KEY_BYTES] = {0};
    for (int i = 0; i < KEYMAP; i++) if (keymap[i].mac != NO_KEY) set_bit(keys, keymap[i].code, 1);
    for (int i = 0; i < MEDIA; i++) set_bit(keys, media[i].code, 1);
    return source_query(d, kind, d ? "Mac pointer" : "Mac keyboard", keys, buf, n);
}

int kh_axis(int fd, uint16_t code, int32_t *values, size_t n) {
    (void)fd; (void)code; (void)values; (void)n;
    return -1;
}

static void attach_pointer(int on) {
    if (!on) { CGEventRef e = CGEventCreate(NULL); anchor = CGEventGetLocation(e); CFRelease(e); }
    CGAssociateMouseAndMouseCursorPosition(on);
}

int kh_grab(int fd, int on) {
    int d = source_of(fd);
    if (d < 0) return -1;
    if (on && !start_tap()) return -1;
    // A focused password field hides keys from every tap, so refuse to start.
    if (on && d == 0 && IsSecureEventInputEnabled()) return -1;
    pthread_mutex_lock(&lock);
    if (d == 1 && dev[d].grabbed != on) attach_pointer(!on);
    dev[d].grabbed = on;
    pthread_mutex_unlock(&lock);
    return 0;
}

static int close_source(int fd) {
    int d = source_of(fd);
    if (d < 0) return 0;
    pthread_mutex_lock(&lock);
    if (d == 1 && dev[d].grabbed) attach_pointer(1);
    close(dev[d].rd);
    close(dev[d].wr);
    dev[d].rd = dev[d].wr = -1;
    dev[d].grabbed = 0;
    // Remove the tap once the shortcut's own keys are up again.
    if (dev[0].rd < 0 && dev[1].rd < 0 && tap_state == 2) {
        tap_state = 3;
        if (!draining()) CFRunLoopStop(tap_loop);
    }
    pthread_mutex_unlock(&lock);
    return 1;
}

void kh_finish(void) {
    struct timespec limit = {1, 0};
    pthread_mutex_lock(&lock);
    while (tap_state == 3 && draining())
        if (pthread_cond_timedwait_relative_np(&tap_changed, &lock, &limit)) break;
    pthread_mutex_unlock(&lock);
}

// ---- Receiver: inject ------------------------------------------------------

enum { SINKS = 256 };
static struct { int fd; struct sink s; } sinks[SINKS];
static pthread_mutex_t post_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t repeat_changed = PTHREAD_COND_INITIALIZER;
static CGEventSourceRef source;
static uint8_t down_keys[KEY_BYTES];
static int down_buttons, repeat_code, out_natural;
static uint64_t repeat_at, repeat_delay, repeat_rate;

static uint64_t repeat_setting(CFStringRef key, int fallback) {
    Boolean found = false;
    CFIndex n = CFPreferencesGetAppIntegerValue(key, kCFPreferencesAnyApplication, &found);
    return (uint64_t)(found && n > 0 ? n : fallback) * 15000000; // 15 ms ticks
}

static CGEventFlags current_flags(void) {
    CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) & kCGEventFlagMaskAlphaShift;
    for (int i = 0; i < MODIFIERS; i++)
        if (get_bit(down_keys, from_mac(modifiers[i].key))) flags |= modifiers[i].family | modifiers[i].device;
    return flags;
}

static void post(CGEventRef event) {
    if (!event) return;
    CGEventSetIntegerValueField(event, kCGEventSourceUserData, MAGIC);
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
}

static void post_key(int key, int down, int repeat) {
    CGEventRef e = CGEventCreateKeyboardEvent(source, (CGKeyCode)key, down);
    if (!e) return;
    // Quartz marks arrows and function keys itself. Keep those two flags.
    CGEventFlags own = CGEventGetFlags(e) & (kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn);
    for (int i = 0; i < MODIFIERS; i++) if (modifiers[i].key == key) {
        CGEventSetType(e, kCGEventFlagsChanged);
        own = 0;
    }
    CGEventSetFlags(e, own | current_flags());
    if (repeat) CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, 1);
    post(e);
}

static void post_media(int type, int down) {
    id pool = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSAutoreleasePool"), sel_registerName("new"));
    int state = down ? NX_KEYDOWN : NX_KEYUP;
    id ns = ((id (*)(id, SEL, unsigned long, CGPoint, unsigned long, double, long, id, short, long, long))objc_msgSend)(
        ns_event_class(),
        sel_registerName("otherEventWithType:location:modifierFlags:timestamp:windowNumber:context:subtype:data1:data2:"),
        SYSTEM_DEFINED, CGPointZero, (unsigned long)state << 8, 0, 0, NULL,
        NX_SUBTYPE_AUX_CONTROL_BUTTONS, (long)type << 16 | state << 8, -1);
    CGEventRef e = ns ? ((CGEventRef (*)(id, SEL))objc_msgSend)(ns, sel_registerName("CGEvent")) : NULL;
    if (e) post((CGEventRef)CFRetain(e));
    ((void (*)(id, SEL))objc_msgSend)(pool, sel_registerName("drain"));
}

// Posted key events do not change the lock state, so set it directly.
static void toggle_caps(void) {
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(kIOHIDSystemClass));
    io_connect_t conn = 0;
    if (!service) return;
    if (!IOServiceOpen(service, mach_task_self(), kIOHIDParamConnectType, &conn)) {
        bool on = false;
        if (!IOHIDGetModifierLockState(conn, kIOHIDCapsLockState, &on))
            IOHIDSetModifierLockState(conn, kIOHIDCapsLockState, !on);
        IOServiceClose(conn);
    }
    IOObjectRelease(service);
}

// Only hardware keys repeat by themselves. Sleep unless a key is held.
static void *repeat_main(void *context) {
    (void)context;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_mutex_lock(&post_lock);
    for (;;) {
        if (!repeat_code) { pthread_cond_wait(&repeat_changed, &post_lock); continue; }
        uint64_t now = kh_now();
        if (now < repeat_at) {
            struct timespec wait = {(time_t)((repeat_at - now) / 1000000000), (long)((repeat_at - now) % 1000000000)};
            pthread_cond_timedwait_relative_np(&repeat_changed, &post_lock, &wait);
            continue;
        }
        post_key(to_mac(repeat_code), 1, 1);
        repeat_at = now + repeat_rate;
    }
    return NULL;
}

static void out_key(int code, int down) {
    set_bit(down_keys, code, down);
    if (code == KEY_CAPS) { if (down) toggle_caps(); return; }
    for (int i = 0; i < MEDIA; i++) if (media[i].code == code) { post_media(media[i].type, down); return; }
    int key = to_mac(code);
    if (key < 0) return;
    post_key(key, down, 0);
    if (down && repeats(code)) {
        repeat_code = code;
        repeat_at = kh_now() + repeat_delay;
        pthread_cond_signal(&repeat_changed);
    } else if (!down && repeat_code == code) {
        repeat_code = 0;
    }
}

static CGPoint pointer(void) {
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = CGEventGetLocation(e);
    CFRelease(e);
    return p;
}

static void out_button(int button, int down) {
    static struct { uint64_t at; CGPoint where; int count, button; } last;
    CGPoint p = pointer();
    if (down) {
        uint64_t now = kh_now();
        int again = last.button == button && now - last.at < 500000000 &&
                    hypot(p.x - last.where.x, p.y - last.where.y) < 5;
        last.count = again ? last.count + 1 : 1;
        last.button = button; last.at = now; last.where = p;
        down_buttons |= 1 << button;
    } else {
        down_buttons &= ~(1 << button);
    }
    CGEventType type = button == 0 ? (down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp)
                     : button == 1 ? (down ? kCGEventRightMouseDown : kCGEventRightMouseUp)
                                   : (down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp);
    CGEventRef e = CGEventCreateMouseEvent(source, type, p, (CGMouseButton)button);
    if (!e) return;
    CGEventSetIntegerValueField(e, kCGMouseEventClickState, last.count);
    CGEventSetFlags(e, current_flags());
    post(e);
}

static void out_move(double dx, double dy) {
    static double rx, ry;
    rx += dx; ry += dy;
    double ix = trunc(rx), iy = trunc(ry);
    if (!ix && !iy) return;
    rx -= ix; ry -= iy;
    CGPoint at = pointer(), to = {at.x + ix, at.y + iy};
    uint32_t count = 0;
    CGDirectDisplayID display;
    if (CGGetDisplaysWithPoint(to, 1, &display, &count) || !count) {
        // Stay on the current display at an outer edge.
        if (CGGetDisplaysWithPoint(at, 1, &display, &count) || !count) display = CGMainDisplayID();
        CGRect r = CGDisplayBounds(display);
        to.x = fmin(fmax(to.x, CGRectGetMinX(r)), CGRectGetMaxX(r) - 1);
        to.y = fmin(fmax(to.y, CGRectGetMinY(r)), CGRectGetMaxY(r) - 1);
    }
    int button = down_buttons & 1 ? 0 : down_buttons & 2 ? 1 : down_buttons ? 2 : -1;
    CGEventType type = button < 0 ? kCGEventMouseMoved : button == 0 ? kCGEventLeftMouseDragged
                     : button == 1 ? kCGEventRightMouseDragged : kCGEventOtherMouseDragged;
    CGEventRef e = CGEventCreateMouseEvent(source, type, to, button < 0 ? 0 : (CGMouseButton)button);
    if (!e) return;
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, (int64_t)ix);
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, (int64_t)iy);
    CGEventSetFlags(e, current_flags());
    post(e);
}

static void out_scroll(double vertical, double horizontal, int touch) {
    static double rest[2];
    // Wheels give the device's direction. Fingers already give the natural one.
    double sign = (touch ? !out_natural : out_natural) ? -1 : 1;
    rest[0] += sign * vertical * 53 / 120;
    rest[1] -= sign * horizontal * 53 / 120;
    int v = (int)rest[0], h = (int)rest[1];
    if (!v && !h) return;
    rest[0] -= v; rest[1] -= h;
    CGEventRef e = CGEventCreateScrollWheelEvent2(source, kCGScrollEventUnitPixel, 2, v, h, 0);
    if (!e) return;
    CGEventSetFlags(e, current_flags());
    post(e);
}

static struct sink *sink_of(int fd) {
    for (int i = 0; fd >= 0 && i < SINKS; i++) if (sinks[i].s.used && sinks[i].fd == fd) return &sinks[i].s;
    return NULL;
}

int kh_uinput(void) {
    if (!CGPreflightPostEventAccess() && !AXIsProcessTrusted()) {
        CGRequestPostEventAccess();
        return -1;
    }
    for (int i = 0; i < SINKS; i++) {
        if (sinks[i].s.used) continue;
        // Reserve a descriptor number, so the caller can treat it as a file.
        sinks[i].fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (sinks[i].fd < 0) return -1;
        sink_init(&sinks[i].s);
        return sinks[i].fd;
    }
    return -1;
}

int kh_bit(int fd, int kind, uint16_t code) {
    struct sink *s = sink_of(fd);
    return s ? sink_bit(s, kind, code) : -1;
}
int kh_set_axis(int fd, uint16_t code, const int32_t *v, size_t n) {
    struct sink *s = sink_of(fd);
    return s ? sink_axis(s, code, v, n) : -1;
}

int kh_create(int fd, const char *name, size_t len, const uint16_t *id, size_t n) {
    (void)name; (void)len; (void)id; (void)n;
    if (!sink_of(fd)) return -1;
    if (source) return 0;
    source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (!source) return -1;
    CGEventSourceSetLocalEventsSuppressionInterval(source, 0);
    out_natural = natural_scroll();
    find_layout();
    repeat_delay = repeat_setting(CFSTR("InitialKeyRepeat"), 25);
    repeat_rate = repeat_setting(CFSTR("KeyRepeat"), 6);
    pthread_t thread;
    if (pthread_create(&thread, NULL, repeat_main, NULL)) return -1;
    pthread_detach(thread);
    return 0;
}

int mac_write(int fd, const void *buf, size_t size, int *sent) {
    struct sink *s = sink_of(fd);
    if (!s) return 0;
    pthread_mutex_lock(&post_lock);
    *sent = sink_write(s, kh_now(), buf, size);
    pthread_mutex_unlock(&post_lock);
    return 1;
}

int mac_close(int fd) {
    struct sink *s = sink_of(fd);
    if (!s) return close_source(fd);
    pthread_mutex_lock(&post_lock);
    sink_release(s, kh_now());
    s->used = 0;
    pthread_mutex_unlock(&post_lock);
    close(fd);
    return 1;
}

void kh_destroy(int fd) { mac_close(fd); }

// ---- Waiting ---------------------------------------------------------------

static int signal_pipe[2] = {-1, -1};
static void on_signal(int number) {
    int saved = errno;
    unsigned char b = (unsigned char)number;
    ssize_t ignored = write(signal_pipe[1], &b, 1);
    (void)ignored;
    errno = saved;
}

int kh_signals(void) {
    if (pipe(signal_pipe)) return -1;
    for (int i = 0; i < 2; i++) {
        fcntl(signal_pipe[i], F_SETFL, O_NONBLOCK);
        fcntl(signal_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
        sigaction(SIGUSR1, &action, NULL)) return -1;
    return signal_pipe[0];
}

int kh_poll(const int *fds, size_t count, unsigned char *ready, size_t n, int signals, int writing, int timeout) {
    if (count > 257 || count != n) return -1;
    struct pollfd p[258];
    for (size_t i = 0; i < count; i++) p[i] = (struct pollfd){.fd = fds[i], .events = POLLIN};
    if (writing && count) p[0].events |= POLLOUT;
    p[count] = (struct pollfd){.fd = signals, .events = POLLIN};
    uint64_t until = timeout < 0 ? 0 : kh_now() + (uint64_t)timeout * 1000000;
    int rc;
    // poll() returns early for a signal even with SA_RESTART. The handler has
    // filled the pipe by then, so the next pass reports it.
    while ((rc = poll(p, (nfds_t)count + 1, timeout)) < 0 && errno == EINTR) {
        uint64_t now = kh_now();
        if (timeout >= 0) timeout = now < until ? (int)((until - now) / 1000000 + 1) : 0;
    }
    if (rc < 0) return -1;
    if (p[count].revents) {
        unsigned char b;
        if (read(signals, &b, 1) != 1) return -1;
        return b == SIGUSR1 ? -3 : -2;
    }
    for (size_t i = 0; i < count; i++)
        ready[i] = !!(p[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) | ((p[i].revents & POLLOUT) ? 2 : 0);
    return rc;
}

int kh_pidfd(int pid) {
    int kq = kqueue();
    if (kq < 0) return -1;
    struct kevent ev;
    EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (!kevent(kq, &ev, 1, NULL, 0, NULL)) return kq;
    close(kq); // already gone, so the caller reaps it directly
    return -1;
}

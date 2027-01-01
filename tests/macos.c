// Capture and injection through the real macOS event system. Needs the
// Accessibility permission. Uses F20, which does nothing by default.
#include "../src/posix.c"
#include "../src/macos.c"

#define CHECK(x) do { if (!(x)) { printf("failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// Count what gets past the sender's tap to the rest of the system.
static _Atomic int local_keys, local_repeats, local_moves, local_scroll;
static _Atomic int watching;
static CGEventRef count_event(CGEventTapProxy proxy, CGEventType type, CGEventRef e, void *context) {
    (void)proxy; (void)context;
    if (type == kCGEventKeyDown && CGEventGetIntegerValueField(e, kCGKeyboardEventKeycode) == 90) {
        local_keys++;
        if (CGEventGetIntegerValueField(e, kCGKeyboardEventAutorepeat)) local_repeats++;
    }
    if (type == kCGEventMouseMoved) local_moves++;
    if (type == kCGEventScrollWheel) local_scroll++;
    return e;
}
static void *watch(void *context) {
    (void)context;
    CFMachPortRef port = CGEventTapCreate(kCGSessionEventTap, kCGTailAppendEventTap, kCGEventTapOptionListenOnly,
        CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventMouseMoved) | CGEventMaskBit(kCGEventScrollWheel),
        count_event, NULL);
    if (!port) { watching = -1; return NULL; }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), CFMachPortCreateRunLoopSource(NULL, port, 0), kCFRunLoopCommonModes);
    watching = 1;
    CFRunLoopRun();
    return NULL;
}

// Like hardware: posted without our mark.
static void raw(CGEventRef e) { CHECK(e); CGEventPost(kCGHIDEventTap, e); CFRelease(e); }
static void raw_key(int key, int down, CGEventFlags flags, int modifier) {
    CGEventRef e = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)key, down);
    CHECK(e);
    if (modifier) CGEventSetType(e, kCGEventFlagsChanged);
    CGEventSetFlags(e, flags);
    raw(e);
}
static int expect(int fd, int type, int code) {
    struct event e[64];
    for (uint64_t until = kh_now() + 2000000000; kh_now() < until;) {
        unsigned char ready = 0;
        if (kh_poll(&fd, 1, &ready, 1, -1, 0, 200) <= 0) continue;
        int n = kh_read(fd, e, sizeof e) / (int)sizeof *e;
        for (int i = 0; i < n; i++) if (e[i].type == type && e[i].code == code) return e[i].value;
    }
    return -9999;
}
static void drain(int fd) { char b[1536]; while (kh_read(fd, b, sizeof b) > 0) {} }

int main(void) {
    if (!AXIsProcessTrusted()) { puts("SKIPPED: no Accessibility permission here"); return 0; }
    pthread_t thread;
    pthread_create(&thread, NULL, watch, NULL);
    while (!watching) usleep(1000);
    CHECK(watching == 1);

    int keys = kh_event("event0", 6), mouse = kh_event("event1", 6);
    uint8_t held[KEY_BYTES];
    CHECK(keys >= 0 && mouse >= 0 && !kh_query(keys, -4, held, KEY_BYTES));
    raw_key(90, 1, 0, 0);
    CHECK(expect(keys, EV_KEY, 190) == 1);   // visible on both sides before the grab
    raw_key(90, 0, 0, 0);
    CHECK(expect(keys, EV_KEY, 190) == 0);
    usleep(100000);
    CHECK(local_keys == 1);

    CHECK(!kh_grab(keys, 1) && !kh_grab(mouse, 1));
    drain(keys); drain(mouse);
    int moves = local_moves;
    raw_key(90, 1, 0, 0);
    CHECK(expect(keys, EV_KEY, 190) == 1);
    raw_key(90, 0, 0, 0);
    CHECK(expect(keys, EV_KEY, 190) == 0);
    raw_key(62, 1, kCGEventFlagMaskControl | NX_DEVICERCTLKEYMASK, 1); // sides stay distinct
    CHECK(expect(keys, EV_KEY, 97) == 1);
    raw_key(62, 0, 0, 1);
    CHECK(expect(keys, EV_KEY, 97) == 0);
    CGPoint at = pointer();
    CGEventRef e = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, at, 0);
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, 9);
    raw(e);
    CHECK(expect(mouse, EV_REL, REL_X) == 9);
    raw(CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitPixel, 2, 53, 0, 0));
    CHECK(expect(mouse, EV_REL, REL_WHEEL_HI) == (natural_scroll() ? -120 : 120));
    usleep(100000);
    CHECK(local_keys == 1 && local_moves == moves && local_scroll == 0);

    // A key still down when control returns stays hidden until released.
    raw_key(90, 1, 0, 0);
    CHECK(expect(keys, EV_KEY, 190) == 1);
    kh_grab(keys, 0); kh_grab(mouse, 0); kh_close(keys); kh_close(mouse);
    CHECK(tap_state == 3);
    raw_key(90, 0, 0, 0);
    uint64_t start = kh_now();
    kh_finish();
    usleep(100000);
    CHECK(tap_state == 0 && kh_now() - start < 900000000 && local_keys == 1);

    // Injection, including key repeat and release of an abandoned device.
    int32_t axis[] = {0, 0, 4000, 0, 0, 40};
    uint16_t id[4] = {0};
    int fd = kh_uinput();
    CHECK(fd >= 0 && !kh_bit(fd, EV_REL, REL_WHEEL_HI) && !kh_set_axis(fd, MT_X, axis, 6) && !kh_create(fd, "x", 1, id, 4));
    struct event move[] = {{{0}, EV_REL, REL_X, at.x > 100 ? -20 : 20}, {{0}, 0, 0, 0}};
    struct event wheel[] = {{{0}, EV_REL, REL_WHEEL_HI, 120}, {{0}, 0, 0, 0}};
    struct event down[] = {{{0}, EV_KEY, 190, 1}, {{0}, 0, 0, 0}};
    at = pointer();
    CHECK(kh_write(fd, move, sizeof move) == sizeof move && kh_write(fd, wheel, sizeof wheel) == sizeof wheel);
    CHECK(kh_write(fd, down, sizeof down) == sizeof down);
    usleep((useconds_t)(repeat_delay / 1000 + 4 * repeat_rate / 1000));
    CHECK(local_repeats >= 2 && local_scroll == 1);
    CHECK(fabs(fabs(pointer().x - at.x) - 20) < 1);
    kh_destroy(fd);
    usleep(100000);
    int total = local_keys;
    usleep((useconds_t)(3 * repeat_rate / 1000));
    CHECK(total == local_keys);
    puts("macos capture and injection ok");
    return 0;
}

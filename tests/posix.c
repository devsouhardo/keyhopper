// Streams, signals, locks and handoff on Linux and macOS. Needs no input
// devices or permissions.
#include "../src/posix.c"
#undef NDEBUG
#include <assert.h>
#ifdef __APPLE__
#include "../src/macos.c"
#else
#include "../src/linux.c"
#endif

static int next(int fd, int timeout) {
    unsigned char ready = 0;
    return kh_poll(&fd, 1, &ready, 1, -1, 0, timeout) > 0 && ready;
}

int main(void) {
    char dir[1024], path[1100], buf[64];
    int n = kh_runtime(dir, sizeof dir);
    assert(n > 0 && n < 1000);
    snprintf(path, sizeof path, "%.*s/keyhopper-test-%d.lock", n, dir, getpid());

    // A child process: echo, exit notification, status.
    int pid, fd = kh_spawn("cat", 4, 1, &pid);
    assert(fd >= 0 && kh_read(fd, buf, sizeof buf) == -2);
    uint64_t start = kh_now();
    for (int i = 0; i < 1000; i++)
        assert(kh_write(fd, "0123456789", 10) == 10 && next(fd, 2000) && kh_read(fd, buf, sizeof buf) == 10);
    printf("stream round trip: %.1f us\n", (kh_now() - start) / 1e6);
    int child = kh_pidfd(pid);
    assert(child >= 0 && !next(child, 20) && kh_wait(pid, 0) == 0);
    kh_close(fd);
    assert(next(child, 2000) && kh_wait(pid, 0) == 1);
    kh_close(child);

    // Signals arrive through the same wait, including ones already pending.
    int signals = kh_signals(), none = -1;
    unsigned char ready;
    assert(signals >= 0 && kh_poll(&none, 1, &ready, 1, signals, 0, 20) == 0);
    kill(getpid(), SIGUSR1);
    assert(kh_poll(&none, 1, &ready, 1, signals, 0, 2000) == -3);

    // The session lock resumes its own target, refuses others, and stops.
    int lock = kh_toggle(path, strlen(path), "host", 4, 0);
    assert(lock >= 0);
    const struct { const char *target; int stop, result, signal; } cases[] = {
        {"host", 0, -2, -3}, {"else", 0, -3, 0}, {"", 1, -2, -2}};
    for (int i = 0; i < 3; i++) {
        pid_t p = fork();
        if (!p) _exit(kh_toggle(path, strlen(path), cases[i].target, strlen(cases[i].target), cases[i].stop)
                      != cases[i].result);
        int status;
        assert(kh_poll(&none, 1, &ready, 1, signals, 0, cases[i].signal ? 2000 : 100) == cases[i].signal);
        assert(waitpid(p, &status, 0) == p && status == 0);
    }
    kh_close(lock);
    assert(kh_toggle(path, strlen(path), "", 0, 1) == -2);
    unlink(path);

    // A replacement receiver takes over once the previous one lets go.
    int pair[2], watch;
    assert(!pipe(pair));
    pid_t p = fork();
    if (!p) {
        int lease = kh_lease("keyhopper-test", 14, &watch);
        if (lease < 0 || write(pair[1], "L", 1) != 1 || !next(watch, 3000)) _exit(1);
        kh_close(watch);
        kh_close(lease);
        _exit(0);
    }
    assert(read(pair[0], buf, 1) == 1);
    int lease = kh_lease("keyhopper-test", 14, &watch), status;
    assert(lease >= 0 && !next(watch, 20));
    assert(waitpid(p, &status, 0) == p && status == 0);
    kh_close(watch);
    kh_close(lease);
    snprintf(path, sizeof path, "%.*s/keyhopper-recv-keyhopper-test.lock", n, dir);
    unlink(path);
#ifdef __APPLE__
    for (int key = 0; key < 128; key++) {
        int code = from_mac(key);
        if (code && code != 183 && code != 184 && code != 185) assert(to_mac(code) == key);
    }
    assert(ns_event_class());
#endif
    puts("posix backend ok");
    return 0;
}

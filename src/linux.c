// Linux ABI for the Blood code. Slices arrive as pointer/length pairs.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

_Static_assert(sizeof(struct input_event) == 24 &&
               offsetof(struct input_event, type) == 16 &&
               __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "requires 64-bit LE evdev");

int kh_runtime(char *buf, size_t size) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    int n = dir && *dir ? snprintf(buf, size, "%s", dir)
                        : snprintf(buf, size, "/run/user/%u", getuid());
    return n < 0 || (size_t)n >= size ? -1 : n;
}

void kh_finish(void) {}

int kh_event(const char *name, size_t len) {
    char path[300];
    if (len > 255 || memchr(name, '/', len)) return -1;
    snprintf(path, sizeof path, "/dev/input/%.*s", (int)len, name);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return fd < 0 && errno == EACCES ? -2 : fd;
}

int kh_query(int fd, int kind, void *buf, size_t n) {
    switch (kind) {
    case -1: return ioctl(fd, EVIOCGNAME(n), buf);
    case -2: return n == sizeof(struct input_id) ? ioctl(fd, EVIOCGID, buf) : -1;
    case -3: return ioctl(fd, EVIOCGPROP(n), buf);
    case -4: return ioctl(fd, EVIOCGKEY(n), buf);
    default: return kind >= 0 && kind <= EV_MAX ? ioctl(fd, EVIOCGBIT(kind, n), buf) : -1;
    }
}

int kh_axis(int fd, uint16_t code, int32_t *values, size_t n) {
    struct input_absinfo a;
    if (code > ABS_MAX || n != 6 || ioctl(fd, EVIOCGABS(code), &a) < 0) return -1;
    int32_t fields[] = {a.value, a.minimum, a.maximum, a.fuzz, a.flat, a.resolution};
    memcpy(values, fields, sizeof fields);
    return 0;
}

int kh_grab(int fd, int on) { return ioctl(fd, EVIOCGRAB, on); }
int kh_uinput(void) { return open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC); }

int kh_bit(int fd, int type, uint16_t code) {
    unsigned long cmd;
    switch (type) {
    case -1: cmd = UI_SET_PROPBIT; break;
    case 0: cmd = UI_SET_EVBIT; break;
    case EV_KEY: cmd = UI_SET_KEYBIT; break;
    case EV_REL: cmd = UI_SET_RELBIT; break;
    case EV_ABS: cmd = UI_SET_ABSBIT; break;
    case EV_MSC: cmd = UI_SET_MSCBIT; break;
    default: return -1;
    }
    return ioctl(fd, cmd, code);
}

int kh_set_axis(int fd, uint16_t code, const int32_t *v, size_t n) {
    if (code > ABS_MAX || n != 6) return -1;
    struct uinput_abs_setup a = {.code = code, .absinfo = {v[0],v[1],v[2],v[3],v[4],v[5]}};
    return ioctl(fd, UI_ABS_SETUP, &a);
}

int kh_create(int fd, const char *name, size_t len, const uint16_t *id, size_t n) {
    if (n != 4) return -1;
    struct uinput_setup u = {.id = {id[0], id[1], id[2], id[3]}};
    memcpy(u.name, name, len < sizeof u.name ? len : sizeof u.name - 1);
    if (ioctl(fd, UI_DEV_SETUP, &u) < 0) return -1;
    return ioctl(fd, UI_DEV_CREATE);
}

void kh_destroy(int fd) { ioctl(fd, UI_DEV_DESTROY); close(fd); }

int kh_signals(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &set, NULL) < 0) return -1;
    return signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
}

// Slot zero is SSH. Return readable/writable bits, treating hangup as readable.
int kh_poll(const int *fds, size_t count, unsigned char *ready, size_t n,
            int signals, int writing, int timeout) {
    if (count > 257 || count != n) return -1;
    struct pollfd p[258];
    for (size_t i = 0; i < count; ++i)
        p[i] = (struct pollfd){.fd = fds[i], .events = POLLIN};
    if (writing && count) p[0].events |= POLLOUT;
    p[count] = (struct pollfd){.fd = signals, .events = POLLIN};
    int rc = poll(p, count + 1, timeout);
    if (rc < 0) return -1;
    if (p[count].revents) {
        struct signalfd_siginfo info;
        if (read(signals, &info, sizeof info) != sizeof info) return -1;
        return info.ssi_signo == SIGUSR1 ? -3 : -2;
    }
    for (size_t i = 0; i < count; ++i)
        ready[i] = !!(p[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) |
                   ((p[i].revents & POLLOUT) ? 2 : 0);
    return rc;
}

int kh_pidfd(int pid) {
#ifdef SYS_pidfd_open
    return syscall(SYS_pidfd_open, pid, 0);
#else
    (void)pid;
    return -1;
#endif
}

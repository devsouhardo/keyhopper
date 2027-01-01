# Keyhopper on Blood

[Interactive comparison](blood-benchmarks.html) · [Test harness](../tests/lab.py) · [Original Python study](performance.md)

The Blood release build cut the median time to deliver a 64-event batch by **57.5%**. Ordinary key frames took **13.5% less time** in this local test. The biggest improvement for users may be the escape chord. The sender now releases the local grab before it waits for SSH to exit.

## Before and after

The values below come from the second run, after a clean rebuild. Lower is better. The startup and release columns measure individual sessions. Active input rows pool observations across those sessions.

| Measurement | Samples per version | Python median | Blood median | Python p99 | Blood p99 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Start to grab | 20 | 280.84 ms | 243.56 ms | — | — |
| Key + SYN_REPORT | 2,000 | 54.82 µs | 47.43 µs | 118.24 µs | 81.27 µs |
| 64 events | 200 | 121.60 µs | 51.71 µs | 167.92 µs | 77.76 µs |
| Return chord to ungrab | 20 | 4.097 ms | 0.0209 ms | — | — |
| Return with stalled SSH exit | 3 | 2,002.109 ms | 0.0201 ms | — | — |

The first run produced median startup times of 280.60 and 242.27 ms, key times of 53.70 and 46.58 µs, and burst times of 121.70 and 51.03 µs for Python and Blood respectively. The first run's normal release medians were 4.089 and 0.0200 ms. With stalled SSH exit they were 2,002.120 and 0.0155 ms. The small sample counts for switching and failure recovery do not support reliable tail estimates.

## What changed

- The compiled sender and receiver start without Python. Both implementations keep the 200 ms discovery wait for nonempty device sets. That accounts for about 82% of the Blood startup median. Faster repeated activation would require a change to device lifecycle, such as an optional warm session.
- The Blood receiver advances through incoming bytes with an offset, preserves incomplete frames and emits consecutive same-device runs in order. The Python receiver copies the remaining suffix per event. These measurements compare complete implementations and cannot attribute the gain to the language alone.
- Under a simulated three-second SSH shutdown delay, Python waits up to two seconds before ungrabbing. Blood ungrabs first. The timing stops at the simulated ioctl. SSH cleanup can continue afterward. A silent network failure before chord detection is a different case.
- Protocol v2, OpenSSH and the ten-byte wire format remain unchanged. The benchmark-only handshake now skips discovery when no devices are requested. The measurements above use real sharing mode with one simulated keyboard, so both versions pay the discovery delay.

## Reproduce

Run `make test` and `make benchmark` from a checkout with Git history containing Python revision `a215330`. See [development dependencies](../README.md#development). The two reported runs used Linux x86-64, glibc 2.44, Python 3.15.3, Blood 0.0.26 in release mode and OpenSSH 10.6p2. The harness alternates which implementation runs first. Each side starts fresh for each session. The test uses disposable SSH keys, a temporary SSH configuration and sshd in stdio mode inside Bubblewrap. It opens no listening port.

The harness uses a private device namespace and [simulated ioctls](../tests/devices.c). It times process start to the first grab call. Once active, it writes a key-down or key-up plus SYN_REPORT to a FIFO, then reads and compares the full native event bytes at the output FIFO. Each session includes 100 key frames spaced by 1 ms after each response, followed by ten 64-event batches. The return timer starts immediately before queuing Super+Ctrl+K and ends on the first ungrab call. Three separate sessions per implementation delay the remote command's exit after EOF.

This is a **single-machine software-path benchmark**. SSH encryption, scheduling, IPC and the harness are included. Physical devices, a network hop, real kernel device setup, compositor behavior and display refresh are excluded. The results establish neither a 100× improvement in ordinary input nor a change in failure probability. Verify hardware behavior and network tails on the target pair before switching everyday use.

# Key, button and pointer latency

[Interactive comparison](input-latency.html) · [Measurements](input-results.csv) · [Continuous input benchmark](../tests/latency.py)

## Measured results

With 1 ms of added delay each way, the median time from releasing the switch shortcut to grabbing all three inputs fell from **2.542 ms to 0.057 ms**. That is 97.8% less waiting for this step. During active sharing, median delivery changed by less than one microsecond in all four workloads.

| Input | Samples per build | Median before → after | p99 before → after | Maximum before → after |
| --- | ---: | ---: | ---: | ---: |
| Key | 2,400 | 1.055 → 1.055 ms | 1.102 → 1.089 ms | 1.164 → 5.870 ms |
| Click | 2,400 | 1.055 → 1.055 ms | 1.105 → 1.089 ms | 2.148 → 3.905 ms |
| Motion in mixed stream | 19,200 | 1.055 → 1.055 ms | 1.101 → 1.088 ms | 2.280 → 6.002 ms |
| Motion at 8 kHz | 64,000 | 1.046 → 1.045 ms | 1.074 → 1.072 ms | 1.751 → 3.047 ms |

All 88,000 scheduled input frames per build passed the payload and ordering checks. The longest individual delays increased. The p99 improvements in the eight-round run reversed in a shorter four-round run with the same network delay. These results support a faster handoff and no consistent change in active latency. They do not establish why the outliers occurred. The CSV includes both runs and a four-round loopback control. The first portion of the longer run overlapped the end of the loopback test.

Both builds used Blood 0.0.26 in release mode and OpenSSH 10.6p2. The baseline was the persistent-session build saved immediately before this change (SHA-256 prefix `f8ed4441e753`). The updated executable begins `0874b088a2c1`. Neither version here is the original Python release.

## What changed

While switching, Keyhopper now listens to the device with a held key, button or contact. A release can wake the sender immediately. It checks every device again, discards input already delivered locally and grabs only when the devices are neutral. The build tested here checked for missing events every five milliseconds. The [current sender](battery.md) uses a 100 ms fallback timer. The three-second limit, SSH failure handling and local cancellation remain in place.

The sender now tracks just the four Ctrl and Super keys needed for the return shortcut, separately for each keyboard. It packs the original eight payload bytes with a two-byte header. The receiver reuses space for 64 Linux events and leaves the timestamp fields zero. It flushes on device changes, control messages, a full buffer or the end of a read. No timer waits for additional reports. The receiver still tracks remote keys, buttons and contacts for cleanup.

## Choosing the route

In a separate live test the desktop sent 1,000 ICMP echoes per route to the same laptop. Both endpoints were on the same LAN and Tailscale reported a direct peer. Four 250-packet blocks per route ran at 25 ms intervals in alternating order. All 2,000 probes returned.

| Route | Median RTT | p95 | p99 | Max |
| --- | ---: | ---: | ---: | ---: |
| Direct LAN | 1.40 ms | 6.13 ms | 21.30 ms | 35.30 ms |
| Direct Tailscale | 2.27 ms | 7.77 ms | 22.60 ms | 40.20 ms |

The LAN median was 38% lower. These are reverse-direction round trips. Dividing the difference by two suggests about 0.44 ms per input if the path is symmetric. No SSH input or clock synchronization was involved in this test. The routes had similar long spikes. Increasing the frequency of background pings failed to eliminate those spikes, so this experiment did not increase heartbeat frequency.

When both machines share a LAN, compare the two SSH paths from the sender. Use an existing SSH host identity for the desktop and its current LAN address. The example assumes the verified host key is recorded under `my-desktop`. Replace both sample names and the documentation address with the actual values.

```sh
keyhopper --bench my-desktop
KEYHOPPER_SSH_OPTS='-o HostName=192.0.2.10 -o HostKeyAlias=my-desktop -o StrictHostKeyChecking=yes' \
  keyhopper --bench my-desktop
```

Use the faster verified path with `--persistent` if it also has acceptable p95 and p99 results. Stop any existing parked session before changing options. Preserve any necessary existing SSH options. [OpenSSH HostKeyAlias](https://man.openbsd.org/ssh_config#HostKeyAlias) chooses the identity for host key verification. If identity verification fails or LAN SSH is unreachable, keep the existing route. No network or firewall changes are part of this build.

For occasional stutters, repeat this comparison with the laptop on Ethernet when practical. The desktop already has a gigabit full-duplex wired link. This experiment did not establish the cause of the spikes.

## Display

The tested display was switched from 60 Hz to 143.614 Hz at 1920×1080. The corresponding frame intervals are 16.67 ms and 6.96 ms. For input arriving at a uniformly random phase of a refresh cycle, the average wait for the next refresh falls by 4.85 ms. This is a timing model. It excludes compositor scheduling, application work, scanout and panel response. No display or mouse configuration is applied by Keyhopper.

## Reproduce the input tests

```sh
make all
python3 tests/lab.py --input
make benchmark-input
```

For a paired comparison, point `KH_COMPARE` at a directory containing a previous persistent sender and receiver. The benchmark alternates which version runs first. Four rounds are the default. Use `KH_ROUNDS=8` for the longer run. Each round uses a new OpenSSH session and a private network namespace with only loopback. The delayed run applies netem to that interface. No real input devices or user SSH keys are used.

Each session schedules 3,000 frames at 1,000 Hz, mixing 300 keyboard transitions, 300 mouse button transitions and 2,400 motion reports. Then it schedules 8,000 motion reports at 8,000 Hz. The next write is independent of previous deliveries. Python scheduling may bunch writes. Each sample starts just before the synthetic event is written and ends when the harness reads the corresponding output from the fake uinput device. The harness checks every payload, synchronization marker and per-device ordering. Both presses and releases are counted. Touchpad tap recognition, physical switch debounce, USB polling, kernel device handling and desktop rendering are outside the measurement.

A separate 25 switches per session exercise the held shortcut. The measured interval starts when the synthetic release report is written after remote activation and ends at the last of three simulated device grabs. It excludes connection setup, time spent holding the shortcut and the first delivered input. The harness verifies that the release stays local and a subsequent signed scroll reaches the receiver.

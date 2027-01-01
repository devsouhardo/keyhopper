# Keyhopper performance and recovery study

This pre-port study covers the Python implementation. See the [Blood port benchmarks](blood-benchmarks.md) for the current version.

Based on [a215330](https://github.com/devsouhardo/keyhopper/tree/a2153300361876cbd3b6a7b348c83ee3c254ed16) · protocol v2 · [Interactive results and budget](switch-budget.html) · [Reproduction script](performance-lab.py)

**Keep the receiver ready between hops.** The biggest avoidable cost is rebuilding the session every time. Fix the return hotkey first, then offer an opt-in warm mode that reuses the sender, SSH channel, receiver and virtual devices. Keep the existing one-shot command for occasional use.

A 100× improvement is plausible for **repeat activation on a fast link**. It remains unverified on two desktops. There is no evidence for that multiplier on continuous input, throughput or failure rates.

## What changes when you press the hotkey

```text
Today   launch → scan → SSH → receiver → create devices → wait 200 ms
        → READY → wait for all keys up → drain and grab → forward

Warm    prepare once ────────────────────────────┐
        hotkey → confirm receiver is armed ──────┼→ drain and grab → forward
              └→ wait for all keys up ──────────┘

Return  detect chord → stop forwarding → ungrab locally → finish remote reset
                                         ↑ never wait here for SSH
```

The [sender](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/bin/keyhopper#L96-L131) benchmarks an empty device list. The [receiver](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/bin/keyhopper-recv#L81-L100) still waits 200 ms, even with zero devices. Its ping reply can precede pending device writes. The [README](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/README.md#L114-L129) reports about 300 ms to start and 1 ms median one-way estimated from half a round trip. Those numbers exclude the real grab, desktop pickup and application response. Even removing all 200 ms from that nominal 300 ms would give only 3×. Removing the wait on a newly created device could lose the first key. [Linux uinput documentation](https://docs.kernel.org/input/uinput.html) explains the userspace discovery interval.

### What we actually timed

Linux x86-64, Python 3.15.3, OpenSSH 10.6p2. The first three rows end after a synthetic key-down and SYN_REPORT are written to a sink and acknowledged. All times are milliseconds. Two independent runs gave similar medians.

| Path | Samples per run | Median A | Median B | Run A maximum |
| --- | ---: | ---: | ---: | ---: |
| Fresh SSH and receiver | 20 | 272.746 | 272.702 | 285.347 |
| SSH master reused, new receiver | 20 | 232.704 | 234.143 | 250.254 |
| Open receiver, ping then key | 1,000 | 0.1281 | 0.1322 | 1.647 |
| Return with stalled child, current order | 3 | 2,001.103 | 2,002.081 | 2,002.079 |
| Same fault, ungrab first in memory | 3 | 0.0107 | 0.0096 | 0.017 |

Connection sharing saved about 40 ms in run A. Keeping the remote process alive also skipped its launch, handshake and sleep. The warm path's p95 was 0.226 ms and p99 was 0.405 ms in A, versus 0.159 and 0.180 ms in B. These are repeated samples on one channel per run. The variation is a reason to measure tails on the target machines.

**Scope.** Real OpenSSH over local pipes, disposable keys, no network listener. Timing begins inside a running Python sender at connection start or the warm probe. The receiver runs through a Python test wrapper, replaces device creation with a file descriptor and acknowledges a completed write to `/dev/null`. The warm probe uses v2 ping as a cost proxy for a future activation exchange. There is no implemented warm mode. The test excludes a hotkey process launch, network, evdev, uinput, desktop and display. It moves startup outside the repeated measurement. It cannot predict an end-to-end multiplier.

The fault test feeds a synthetic chord through the real share loop, substitutes a non-exiting child, and times the call to a **mock** ungrab. The comparison swaps only the order of the cleanup blocks in memory. The reduction proves the ordering issue. The tiny remaining time says nothing about physical device recovery or remote release.

### The 3 ms budget

For planning, divide the README's rough 300 ms by 100. An already-running sender with a fresh activation acknowledgement needs about one round trip plus local work to become ready. At 2 ms RTT and an **assumed** 0.5 ms of local work, readiness takes 2.5 ms. An immediately available key takes another 1 ms to reach the receiver on a symmetric path, before injection. At 12 ms RTT, readiness alone takes 12.5 ms. Launching a fresh Python CLI or polling every 10 ms can consume the entire budget. Initiate the acknowledgement on hotkey press and overlap it with key release. Report the held-key interval separately.

A 100× reduction of a 1 ms one-way estimate would require **10 µs** total. The existing route alone is orders of magnitude too slow. Improve jitter and avoid queueing. Confirm direct versus relayed paths with `tailscale status` and `tailscale ping HOST`, then compare a direct LAN route under identical load. [Tailscale connection types](https://tailscale.com/docs/reference/connection-types) explains the latency difference.

## Implementation order

### 1. Make local control independent of the transport

* [Sender lines 173–215](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/bin/keyhopper#L173-L215) wait up to two seconds for SSH before ungrabbing. Stop accepting events, invalidate the active session, ungrab and close every input fd first. Send a best-effort reset and reap SSH separately. Keep a cleanup path for partial grabs and device removal. Announce local control only after ungrab.
* A blocking stdin write can prevent the loop from even reading the escape chord. Use nonblocking pipes and a selector, give input and cancellation priority, and bound unsent work by age and size. Handle partial writes and EOF. If the queue exceeds budget, release locally and invalidate the session. Never silently drop key-up, button-up or contact transitions. [Python raw I/O](https://docs.python.org/3/library/io.html#io.RawIOBase.write) allows short writes.
* Add monotonic deadlines for greeting, READY, write progress and acknowledgements. SSH connection and [server-alive settings](https://man.openbsd.org/ssh_config#ServerAliveInterval) cannot detect a hung receiver while sshd still answers. Validate each benchmark reply and exit status. Replace the [PID-file toggle](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/bin/keyhopper#L133-L140) with exclusive ownership and a user-private Unix control socket to avoid races and stale PID signalling.
* Track held keys per physical keyboard. A release on one must not clear another's modifier. On [SYN_DROPPED](https://docs.kernel.org/input/event-codes.html#ev-syn), stop forwarding stale state. Initially end the session safely. For seamless recovery later, discard through the next SYN_REPORT and query current keys, axes and contact slots before resuming. Handle hot-unplug similarly.

### 2. Prototype an opt-in warm session

1. Start an unprivileged, per-user helper on demand. Prepare SSH, negotiate a new protocol version and create virtual devices once. Retain normal SSH host verification. No extra network listener. Keep v2 as a separate cold path and reject incompatible warm peers before grabbing. Use a short idle expiry, for example 60 seconds, then destroy devices and exit. Measure idle CPU, wakeups and battery cost.
2. Use a compositor shortcut with a lightweight local signal or socket client. Include that cost in benchmarks. While idle keep physical devices ungrabbed and avoid collecting local keystrokes. Revalidate device identities and capabilities on activation. Rebuild changed devices and fall back to cold readiness when needed. Never grab before a positive receiver response.
3. Use ordered messages such as `ARM(session)`, `ARMED(session)`, `EVENTS(session, sequence, ...)`, `RESET(session)` and `RESET_ACK(session)`. Accept events only for the current session. Require a neutral device state before rearming. Replace the 10 ms sleep loop with event-driven readiness and a final state check. Retain the pre-grab queue drain and test the race around each grab.
4. Preserve the ten-byte event representation where practical and the [receiver's ordered device runs](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/bin/keyhopper-recv#L68-L100). Preserve complete SYN frames and cross-device transitions such as Ctrl+click. Use cumulative acknowledgements after successful writes, outside the per-key critical path. Expire stale sessions at **both** ends, even during silence. Start testing with 100 ms probes and a 500 ms expiry. Tune from measured loss and scheduling stalls. A frozen process cannot run its own timer, so test independent supervision for a frozen grab owner or receiver.
5. On reset, expiry or disconnect, release keys and buttons, terminate each active [type-B multitouch slot](https://docs.kernel.org/input/multi-touch-protocol.html) with tracking ID −1 and send SYN_REPORT. Destroy and recreate devices if state is uncertain. The current [teardown](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/bin/keyhopper-recv#L101-L108) tracks EV_KEY and destroys devices each time. Warm mode loses that automatic reset. Discard old queues on reconnect and require an explicit new activation. Never replay buffered typing.

### 3. Optimize only the work that shows up in traces

The receiver slices off the remaining buffer for each event. For a full 65,520-byte contiguous event block this copies about 215 MB of suffixes. Replace repeated slicing with an offset and compact only the incomplete tail. Preserve fragmented D/E messages, mixed tags and write order. The sender can use `Struct.iter_unpack` to avoid record slices. Keep immediate per-read batching, with no timer added to ordinary keystrokes.

| Synthetic contiguous events | Current µs per chunk | Cursor µs | Interpretation |
| ---: | ---: | ---: | --- |
| 2 | 1.206 | 1.215 | No meaningful gain |
| 64 | 30.502 | 26.755 | Small saving |
| 1,024 | 578.457 | 444.670 | 1.30× |
| 6,552 | 7,101.342 | 2,868.113 | 2.48× under stress |

Median of seven timed groups per size, single-device key/SYN pairs. The extracted event branch and cursor variant produced identical bytes and held state for these inputs. No I/O, partial frames or multitouch in this microbenchmark. Record real chunk sizes before prioritizing this change.

| Alternative | When it earns its cost |
| --- | --- |
| [OpenSSH multiplexing](https://man.openbsd.org/ssh_config#ControlMaster) | A simple improvement for repeated launches when a persistent receiver is undesirable. Each new receiver still waits. |
| Native Rust or C helper | If hotkey launch, CPU profiles or scheduling traces miss the budget after reuse. Keep the Python implementation as a reference during parity tests. |
| QUIC streams and [datagrams](https://www.rfc-editor.org/rfc/rfc9221.html) | Only if loss tests tie stalls to transport ordering. Unreliable delivery loses relative motion and state transitions. Preserve reliable ordering for keys, buttons and touch frames. Account for peer authentication, deployment and extra listeners. |
| [libei](https://libinput.pages.freedesktop.org/libei/) or [Deskflow](https://github.com/deskflow/deskflow) | Evaluate for compositor-managed access or clipboard sharing. Test raw gesture fidelity, global shortcuts and compositor coverage before replacing evdev/uinput. No speed comparison was measured. |

## Touchpad direction belongs to the receiver

The sender forwards raw contact coordinates. [The receiver](https://github.com/devsouhardo/keyhopper/blob/a2153300361876cbd3b6a7b348c83ee3c254ed16/bin/keyhopper-recv#L32-L50) recreates the touchpad and the receiving compositor interprets it. For an Omarchy desktop, set `input.touchpad.natural_scroll` independently of `input.natural_scroll`. Explicit three-finger left/right actions must be remapped separately. Keep four-finger gestures and physical mouse direction unchanged. Reversing raw axes in transit would change cursor tracking too. See [libinput scrolling](https://wayland.freedesktop.org/libinput/doc/latest/scrolling.html) and [Hyprland input settings](https://wiki.hypr.land/configuring/core/config-options/).

## What would prove the result

Run `python3 docs/performance-lab.py` in a checkout with Git history containing the studied revision, Python 3 and OpenSSH client and server binaries available. It uses a private temporary directory under the home directory and starts sshd only in stdio mode. Run as an ordinary user. Source checks pin the in-memory experiments to the studied scripts. No real input is captured.

Then run a two-machine acceptance test. The following are proposed release criteria.

| Measure | Test and decision |
| --- | --- |
| Activation | Alternate cold and warm runs on the same machines and route. Record press, last hotkey release, receiver ready and successful final grab. Report press-to-grab and release-to-grab separately. Include misses, cold starts and cache hit rate. Claim 100× only for a named metric whose matched median ratio reaches 100, with uncertainty across independent sessions. |
| Input | Record trace IDs and timestamps at read, enqueue, write completion and a test application. Use return acknowledgements for RTT. For one-way results bound clock offset or use an external common clock. Report p50/p95/p99/max and loss over 10,000+ frames per scenario. Require no p99 regression. Test Wi-Fi, wired LAN, direct and relayed paths, idle and CPU load, high-rate mice and simultaneous typing. |
| Recovery | Target p99 under 20 ms from a detected escape chord to actual local ungrab, even if SSH stops reading. Test blocked pipes, suspended peers, unplug, sleep/resume, network blackholes and process death. Verify remote neutral state within the tested lease plus scheduling tolerance. Record false disconnects and any stale input. |
| Fidelity | Across 10,000 switch cycles check for first-key loss, duplicates, stuck modifiers, Ctrl+click ordering, drags, scrolling, three/four-finger gestures and hotplug. Include two keyboards holding the same modifier. Confirm the physical mouse remains unchanged. Any stuck or replayed input blocks rollout. |

Report failures per 10,000 switches alongside recovery times. Zero failures in 10,000 independent trials still permits about three per 10,000 at a one-sided 95% upper bound. A claim of 100× reliability needs a measured baseline failure rate and enough trials to distinguish it from the new one.

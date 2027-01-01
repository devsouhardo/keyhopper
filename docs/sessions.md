# Repeat switching and transport performance

[Interactive results](sessions.html) · [Benchmark data](session-results.csv) · [Implementation](../src/sender.blood) · [Test harness](../tests/transports.py)

**Keep SSH for Keyhopper.** The largest measured gain comes from keeping both endpoints and their input devices ready. With 1 ms of delay each way, median activation fell from 342.62 ms for a new session to 2.85 ms for a repeat switch. That is **120× faster for repeat activation**. A key in an already active session still took about 1.06 ms. Replacing the transport made little difference to that figure.

## What the new switch does

Use `keyhopper --persistent HOST` on the sender with the new build installed on both machines. The first launch opens SSH and creates the virtual devices. Subsequent invocations signal the owner through the kernel lock holder. The command returns after signalling. The desktop notification confirms the actual switch.

```text
First call     Open SSH → negotiate v3 → create devices → discovery wait → arm
Repeat call    Reopen inputs → compare capabilities → arm and await reply
Sharing        Check all inputs neutral → drain → grab → relay events
Return chord   Ungrab → close local inputs → release remote state → await reset
Parked         Keep SSH and virtual devices → resume or expire after 60 seconds
```

Each activation requires an acknowledgement on the ordered SSH stream. The receiver accepts input only in its sharing state. A suspend acknowledgement follows outstanding writes, key and button releases, and the end of tracked [multitouch contacts](https://docs.kernel.org/input/multi-touch-protocol.html). A fresh activation rereads the physical slot and drops pre-grab events. If device descriptions differ, the sender rebuilds the channel. No events are replayed on reconnection.

The build in this study sent a probe every 500 ms while sharing and allowed 2 seconds for a reply. The [current sender](battery.md) spaces probes further apart when idle. The receiver expires after 5 seconds of active input-stream silence or 65 seconds of parked silence. These are software deadlines. They require the corresponding process to be scheduled. A nonresponsive receiver in the test triggered local release before SSH shutdown. A frozen local grab owner requires separate supervision. Use `keyhopper --stop` to terminate the owner. The idle window is configurable from 1 to 60 seconds with `KEYHOPPER_IDLE_SECONDS`.

## Activation

All values are medians in milliseconds. Timing starts immediately before launching the sender command and ends at the simulated grab call, with no keys held. The repeat measurement includes a new CLI process, local signalling, device enumeration and remote confirmation. It excludes human hotkey hold time.

| Mode | Loopback | 1 ms added each way |
| --- | ---: | ---: |
| One-shot SSH, new devices | 324.975 | 342.618 |
| Existing SSH master, new devices | 207.654 | 213.585 |
| Persistent SSH, first launch | 325.884 | 344.716 |
| Persistent SSH, repeat | **0.833** | **2.846** |
| Mutual TLS, first launch | 212.243 | 222.201 |
| Mutual TLS, repeat | 0.827 | 2.817 |
| Plain TCP control, first launch | 206.638 | 214.753 |
| Plain TCP control, repeat | 0.792 | 2.817 |

The repeat improvement over one-shot SSH was 390× locally and 120× with added delay. SSH repeat p95 was 1.149 ms and 2.956 ms respectively. The first persistent connection still pays for authentication and the 200 ms device discovery window. [OpenSSH connection sharing](https://man.openbsd.org/ssh_config#ControlMaster) saved about 129 ms with delay but launched another receiver and recreated all devices.

## Active input with 1 ms added each way

| Path | Key p50 | Key p99 | 64 events p50 | Local return p50 |
| --- | ---: | ---: | ---: | ---: |
| One-shot SSH | 1.063 ms | 1.115 ms | 1.068 ms | 26.9 µs |
| SSH master | 1.063 ms | 1.114 ms | 1.070 ms | 24.0 µs |
| Persistent SSH | 1.065 ms | 1.099 ms | 1.071 ms | 18.7 µs |
| Persistent mutual TLS | 1.058 ms | 1.104 ms | 1.062 ms | 17.3 µs |
| Plain TCP control | 1.054 ms | 1.090 ms | 1.056 ms | 18.9 µs |

The mutual TLS prototype saved 6.75 µs on median key delivery and 29 µs on median repeat activation. Its key p99 was marginally higher. In a preliminary run the two secure paths differed by just 0.11 µs on median key delivery, with SSH ahead. Those differences are too small and variable to justify a transport migration on this evidence.

## Alternatives investigated

- **Mutually authenticated TLS 1.3** saved about 123 ms on the delayed first launch. A pre-existing server accepted a connection using disposable client and server certificates. The experiment used socat adapters at both ends, including certificate and peer-name checks. It compares entire deployment designs, including process startup. It does not isolate encryption cost. A shipping service would need peer authorization, credential provisioning and revocation, and an explicit way to restrict access to the input receiver. The lab used short-lived identities and no revocation checks. See [RFC 8446](https://www.rfc-editor.org/rfc/rfc8446.html#section-4.3.2).
- **Plain TCP** was an isolated control with synthetic input. It has no authentication or confidentiality. The small difference in this setup gives little reason to trade away the protection of keyboard input. There is no TCP listener in the shipped application.
- **QUIC** merits a loss-and-jitter experiment if real users see stalls. [QUIC streams](https://www.rfc-editor.org/rfc/rfc9000.html#section-2) provide ordering within each stream. Sending related key and pointer events on different streams would require restoring cross-device order. [QUIC datagrams](https://www.rfc-editor.org/rfc/rfc9221.html) can lose events. Dropping key-up, click or contact transitions is unacceptable, and even relative movement accumulates error if deltas disappear. No QUIC performance claim was tested.
- **Network route** should be checked on the target machines. For Tailscale, compare direct and relayed routes using `tailscale ping HOST`. [Tailscale connection types](https://tailscale.com/docs/reference/connection-types) explains the extra hops. The injected delay alone added about a millisecond to each key and two to the activation acknowledgement.

## Reproduce and interpret

Run `make test`, `make benchmark`, `make benchmark-transports` and `make benchmark-delay`. Requirements are listed in the [README](../README.md#development). The transport experiments run entirely on loopback in a new network namespace. The delayed run uses [Linux netem](https://man7.org/linux/man-pages/man8/tc-netem.8.html) for 1 ms in each direction. Only the private namespace receives this configuration. The receiver writes timestamp-free events to a FIFO in a private device namespace. The harness checks each delivered frame byte for byte.

Each network condition rotates five modes over ten rounds. Each persistent mode has 10 fresh connections, 100 repeat activations, 2,000 key frames, 200 bursts and 110 returns. Each one-shot mode has 10 launches, 1,000 key frames, 100 bursts and 10 returns. The master starts before timing. Key delivery spans writing a simulated key plus sync to receiving the last byte at the sink. Return timing ends at the first simulated ungrab. Percentiles use sorted element `floor(n × q)` capped at the last element. With 10 launches, p95 and p99 equal the observed maximum. Repeats within one connection are correlated.

The original Python-versus-Blood benchmark was rerun separately over SSH stdio pipes. Its one-shot medians were 282.67 vs 244.21 ms for setup, 53.92 vs 46.68 µs for a key and 119.95 vs 52.80 µs for a burst. Those absolute times use a different transport fixture. Compare persistence against the one-shot **TCP loopback SSH** rows above. The new tests used Blood 0.0.26 on Linux x86-64, OpenSSH 10.6p2, socat 1.8.1.3 and OpenSSL 4.1.1.

No physical keyboard was grabbed. This study excludes real Wi-Fi loss, compositor discovery, actual ioctl latency, display refresh and battery cost. The 100× finding is specific to warm activation, with synthetic devices and this route. It does not establish a 100× improvement in typing latency or reliability.

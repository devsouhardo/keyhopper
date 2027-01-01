# Battery and input responsiveness

The sender made **75% fewer health checks during pauses**. The parked connection recorded zero writes on this laptop. These are measurements of process activity. Battery life also depends on the display, other applications, wireless conditions and hardware power management. This test did not isolate watt-hours or measure runtime on a full charge.

## Live laptop test

The laptop was discharging with its power-saver profile selected. Each build ran twice, first in baseline–updated order and then in reverse. Each run included 12 seconds of quiet sharing and 12 seconds parked. The two builds used the same desktop receiver over direct LAN SSH. Synthetic devices in private device namespaces on both ends kept real input out of the experiment.

The figures below sum both runs for each build, for 24 seconds per state. The baseline sender was built from `5ea7b6d` and the updated sender from `b26a427`. The sampled commands used persistent sharing with the same heartbeat code as sessions configured with a fallback.

| Measure | Before | Updated |
| --- | ---: | ---: |
| Quiet sender probe writes | 48 | 12 |
| Quiet sender and SSH voluntary context switches | 190 | 48 |
| Quiet sender and SSH scheduled CPU time | 29.885 ms | 7.417 ms |
| Parked sender and SSH writes | 8 | 0 |
| Parked sender and SSH voluntary context switches | 16 | 0 |

The benchmark reads per-process write counts, voluntary context switches and scheduled CPU time from Linux procfs. These counters exclude setup, teardown, the switch itself, device drivers, other processes and background traffic from services such as Tailscale. A write count is not a radio wake count. The CPU measurements are small and subject to scheduling noise.

## What changed

- During input, the sender can append a heartbeat to an outgoing batch after 500 ms without an acknowledgement. It never waits to collect more events.
- While sharing quietly, the next check is due after two seconds. The 2.5-second deadline leaves about half a second for the reply on a quiet connection. An unusually slow reply can therefore cause a switch to the backup path sooner than in the original build.
- The sender no longer requests additional three-second SSH keepalives for persistent sessions. SSH configuration and server policy may still generate traffic. The 60-second default parked lifetime stays the same.
- Input release wakes the sender immediately. A missed report triggers a state recheck within about 100 ms, up from 5 ms. On supported kernels the sender waits for SSH exit using a process file descriptor.

## Responsiveness

Four alternating rounds used real OpenSSH on isolated loopback with 1 ms of added delay each way and synthetic devices. All 44,000 scheduled reports per build passed payload and ordering checks. The values below are milliseconds from synthetic input write to simulated output read.

| Input | Median before → after | p99 before → after | Max before → after |
| --- | ---: | ---: | ---: |
| Keys | 1.057 → 1.057 | 1.135 → 1.099 | 2.657 → 6.467 |
| Clicks | 1.057 → 1.057 | 1.114 → 1.097 | 6.585 → 1.755 |
| Motion in 1 kHz stream | 1.057 → 1.057 | 1.130 → 1.100 | 4.926 → 5.761 |
| Motion at 8 kHz | 1.045 → 1.045 | 1.070 → 1.066 | 2.564 → 1.198 |

Median shortcut release to capture was 62.5 µs before and 63.7 µs after. Typical delivery stayed stable. Some maximum delays rose, including the slowest key sample. The experiment cannot attribute individual spikes to a specific cause.

## Reproduce locally

Run `make benchmark-power` for a local version of the activity test with OpenSSH, socat and private synthetic devices. This uses loopback and will not measure Wi-Fi power. For paired comparisons, save both executables from the earlier build outside the source tree, then pass their directory to the two benchmarks.

```sh
KH_COMPARE=/path/to/earlier/build make benchmark-power
KH_COMPARE=/path/to/earlier/build KH_ROUNDS=4 make benchmark-input
make test
```

The [input measurement notes](input-latency.md) describe the continuous event stream. The integration tests cover quiet pauses, steady input, unresponsive receivers, cancellation and handoff.

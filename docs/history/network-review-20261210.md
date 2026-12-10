# Network Stack and AIC8800 Wi-Fi Driver Review

**Historical: an external model's review and rewrite plan for the receive path, from 2026-12-10, kept as written. The rewrite was merged with review fixes (branch work/net-rx-review-1210); the code and its checks are the current reference.**

This document reviews the AIC8800 SDIO Wi-Fi driver, radio session manager, radio interrupt coordinator, network task, reorder buffer, socket rings, and SunstoneOS TCP stack (`stcp`). It records the interfaces and hardware invariants the code must preserve, the defects found in the current implementation, and the target structure for the rewrite.

Files in scope (8,845 lines of C across 22 source files, plus their headers):

- `drivers/net/`: `aic8800_sdio_transport.c` (1,241), `aic8800_sdio_codec.c` (192), `aic8800_dispatch.c` (174), `aic8800_data.c` (386), `aic8800_netdev.c` (354), `aic8800_wifi.c` (474), `aic8800_runtime.c` (134), `aic8800_firmware.c` (258), `aic8800_frame_trace.c` (219), `a733_radio_session.c` (380), `a733_radio_events.c` (146).
- `network/`: `net.c` (890), `allocator.c` (9), `reorder.c` (250), `sockring.c` (213), `tcp/tcp.c` (938), `tcp/tcp_in.c` (481), `tcp/tcp_out.c` (495), `tcp/tcp_loss.c` (572), `tcp/tcp_bbr.c` (765), `tcp/tcp_cc.c` (190), `tcp/tcp_rate.c` (84).
- Headers in `include/` and `network/`.

Out of scope except at their call boundary: `aic8800_supplicant.c`, `aic8800_supplicant_os.c`, `aic8800_openssl.c`, `aic8800_sae.c`, `aic8800_security.c`, `network/net_lwip.c`, `drivers/storage/sunxi_sdio.c`, `drivers/net/a733_radio_platform*.c`, `apps/board/radio.c`, and `apps/os/radio.c`.

---

## 1. Invariants and Interfaces

### External callers and public contracts

1. **Board radio owner and OS integration (`apps/board/radio.c`, `apps/os/radio.c`, `apps/bluetooth/bluetooth.c`):**
   - `a733_radio_session` owns the platform lifecycle from `PREPARE` through `BOOTSTRAP`, `FIRMWARE`, `RUNTIME`, `DISPATCH`, and `NETWORK`, plus bounded graceful shutdown (`a733_radio_session_stop`, `a733_radio_session_stop_release`, `a733_radio_session_stop_held`, `a733_radio_session_peer_stopped`) and fault retention (`a733_radio_session_retain`).
   - Bluetooth shares the physical AIC8800 module with Wi-Fi and inspects `a733_radio_session_bootstrap` and `a733_radio_session_stop_held`.
   - `apps/board/radio.c` directly reads fields of `struct a733_radio_session`, `struct aic8800_sdio_transport`, `struct aic8800_netdev`, `struct reorder`, `struct aic8800_tcp_trace`, and `struct a733_radio_events` for telemetry, timelines, and wake planning (`aic8800_transport_event_work`, `aic8800_transport_event_deadline`, `aic8800_netdev_work`, `aic8800_netdev_deadline`, `aic8800_netdev_tx_depth`, `aic8800_netdev_sent`).
   - `a733_radio_events` coordinates the SDIO card interrupt (GIC SPI -> `a733_radio_events_irq`) with the radio owner task's precise deadline waits (`sunstone_deadline_wait_until`).
   - `apps/os/large.c` overrides the weak `net_alloc_large` and `net_free_large` symbols declared in `network/net.h` and defined in `network/allocator.c`.

2. **WPA2/RSN supplicant and security boundary (`aic8800_security.h`, `aic8800_supplicant.h`):**
   - `aic8800_sdio_transport` invokes `aic8800_security_observe`, `aic8800_security_next`, `aic8800_security_response`, `aic8800_supplicant_observe`, `aic8800_supplicant_next`, `aic8800_supplicant_eapol`, and `aic8800_supplicant_eapol_confirmed`.
   - EAPOL frames always request firmware TX confirmation (non-zero host ID) and are routed to the supplicant on RX rather than delivered to `aic8800_netdev`.

3. **Network task and application socket ABI (`network/net.h`, `network/sockring.h`, `include/sunstone_net.h`):**
   - One owner task executes `net_pass`, `net_rx`, and `net_rx_end`. Application threads interact concurrently only through lock-free SPSC rings (`ss_sock_send`, `ss_sock_recv`, `ss_sock_send_dgram`, `ss_sock_recv_dgram`) and wake the owner via `net_notify`.
   - `network/net_lwip.c` implements DHCP, ARP, DNS, ICMP, and UDP-by-lwIP fallback; `network/net.c` owns IPv4 framing, TCP (`stcp`), fast-path UDP, priority output scheduling, and socket lifecycle.
   - `network/tcp/tcp.h` is also used standalone by `checks/net-tcp.py` and `checks/net-tcp-linux.py`.

### Wire, firmware, and hardware invariants

1. **AIC8800D80 SDIO framing and flow control (`docs/radio-wifi.md`, `aic8800_sdio_codec.c`):**
   - Function 1 registers: `0x03` flow-control credit count, `0x04`/`0x05` RX block count low/high, `0x07` byte-mode length, `0x08` wake register (`1` wakes, `0` sleeps), `0x0f` RX FIFO, `0x10` TX FIFO. Function 0: `0xf1`/`0xf2` pad config, `0x110`/`0x111` block size (512 bytes).
   - Data frames go to firmware without requesting transmit confirmation (`host_id = 0` in the 32-byte `hostdesc` + 60-byte TX header); only EAPOL frames carry a non-zero `host_id`.
   - TX flow control reads the chip's free-buffer count register (`fn1:0x03`) before writing a data batch, reserving `DATA_RESERVE` (4) credits for management commands unless `ahead` traffic overrides.
   - Up to 60 bytes of TX/RX firmware descriptor precede each 802.11 MPDU; RX records are 4-byte aligned inside a 512-byte-blocked CMD53 aggregate (up to 57,344 bytes / 112 blocks).
   - A-MPDU RX reordering maintains a 64-frame window per TID (0..7), drops duplicates behind the window start, holds an A-MSDU's subframes as a single reorder slot, and releases stalled gaps after 50 ms.
   - Station keeps the AP's advertised EDCA parameters (no channel-access override) and preserves all vendor firmware/calibration/RF settings documented in `docs/radio-wifi.md`.

2. **Timing, interrupt, and event invariants:**
   - The SDIO interrupt latch must be acknowledged (`sunxi_sdio_ack_irq`) before reading the chip's empty RX status register; acknowledging afterwards creates a lost-wakeup race.
   - Idle transport polls must dispatch due RSN/supplicant timers even when no SDIO transfer is active.
   - `a733_radio_events_prepare` and `a733_radio_events_wait` must sleep on `sunstone_deadline_wait_until`, never tick-polling with `vTaskDelay`.
   - Monotonic clock checks in transport and session fault immediately if the clock moves backwards or exceeds the active lease deadline.
   - `include/a733_radio_profile.h` enum values and `include/a733_radio_result.h` wire offsets are decoded by `tools/radio_result.py` and must not be renumbered.

---

## 2. Defects Found

### Correctness, stack safety, and concurrency defects

1. **61 KiB stack allocation in `aic8800_transport_init` (`drivers/net/aic8800_sdio_transport.c:252`):**
   `struct aic8800_sdio_transport initial = {0};` allocates the entire transport struct—including `rx[57344]` and `tx[1536]`—on the caller's stack before copying it to `*t`. On FreeRTOS tasks with 4–8 KiB stacks, this overflows the stack unless the compiler elides the temporary. The same pattern appears in `drivers/net/aic8800_wifi.c:51` (`struct aic8800_wifi`, ~4 KiB), `drivers/net/aic8800_firmware.c:59` (~2 KiB), and `drivers/net/aic8800_runtime.c:40`. Each should `memset` the destination directly.

2. **Unchecked `t->data` dereferences (`drivers/net/aic8800_sdio_transport.c:776,1042`):**
   Line 776 dereferences `t->data->ceiling` without testing `t->data`, and line 1042 tests `t->supplicant && t->data->held` without testing `t->data`. Both rely on implicit attachment ordering rather than guarding the pointer.

3. **ISR data race on interrupt counter (`drivers/net/a733_radio_events.c:59`, `include/a733_radio_events.h:20`):**
   `a733_radio_events_irq` increments plain `uint64_t e->interrupts` in ISR context while the owner task reads `r->events.interrupts` without atomic semantics. Making `interrupts` an `_Atomic uint64_t` with relaxed atomic increment eliminates the C11 data race.

4. **Allocation before zero-size validation (`network/tcp/tcp.c:206-210`):**
   `stcp_conn_new` calls `ring_alloc(s, c->tx_size)` and `ring_alloc(s, c->rx_size)` before checking `o->tx_size == 0 || o->rx_size == 0` on line 210, passing a 0-byte size to the allocator on invalid options.

5. **Unsigned underflow in `mtu_room` (`network/tcp/tcp_out.c:192`):**
   `size_t mtu_room = c->mtu - 40u - ol - o->datalen;` underflows if `40u + ol + o->datalen > c->mtu`.

6. **Divide-by-zero on zero-length ring access (`network/sockring.c:6-17`):**
   `ss_ring_read` and `ss_ring_write` compute `at % size` unconditionally even when `n == 0`. Calling either with `n == 0` on an unallocated/listener socket (`size == 0`) divides by zero.

7. **Unchecked 32-bit truncation of gap wait time (`network/reorder.c:124-125`):**
   `r->fill_wait_max_us = (uint32_t)(now - t->gap_since);` truncates if the difference exceeds `UINT32_MAX` and assumes `now >= t->gap_since`.

### Performance defects driving the ~39 µs/frame core-0 RX cost

The measured ~39 µs/frame receive cost on core 0 breaks down to ~19 µs in transport calls, ~7 µs in the owner pass, and ~6 µs in TCP input. The root causes are directly visible in the hot path:

8. **One-record-per-poll round-trip across four layers (`drivers/net/aic8800_sdio_transport.c:995-1078,1107-1185`, `drivers/net/aic8800_dispatch.c:116-163`, `drivers/net/aic8800_netdev.c:224-301`):**
   `parse()` decodes only one record per `aic8800_transport_poll_receive` call, parks it in `t->unrelated` with `t->held = 1`, and returns. `aic8800_netdev_poll` loops calling `aic8800_dispatch_poll`, then `drain` (`peek_data` -> `reorder_rx` -> `net_rx` -> `consume_data` -> `peek_data`). For **every single received frame**, this executes:
   - **4 calls to `observe()`** (`poll_receive` entry line 1107, `post:` line 1148, `consume_receive` entry line 1164, `consume_receive` exit line 1172), each reading the SDIO clock (`sunxi_sdio_time`) and calling all 6 sub-worker `observe()`/expiry functions (`runtime`, `wifi`, `data_expire`, `data_observe`, `security`, `supplicant`)—plus a 5th `aic8800_data_observe` inside `aic8800_data_response` (`drivers/net/aic8800_data.c:301`). That produces **~10 timer/expiry checks and 4 clock reads per frame**.
   - **~80 pointer-overlap checks** via `independent()` (`aic8800_sdio_transport.c:126,427`, `aic8800_dispatch.c:18,141,158`) repeated across `peek_data`, `consume_data` (which calls `peek_data` again), and the loop-exit `peek_data`.
   - **Yield on CMD53 completion (`drivers/net/aic8800_sdio_transport.c:1121`):** `if (t->phase == PARSE) goto post;` returns immediately after a CMD53 RX transfer finishes without decoding the first record, forcing another full owner/session poll round-trip before RX data starts draining.

9. **Full-frame payload copy in `aic8800_data_response` (`drivers/net/aic8800_data.c:276,373-374`):**
   Every received Ethernet frame (up to 1,514 bytes) is copied out of `t->rx` into `d->ethernet` even though the 802.11 header and SNAP header directly precede the contiguous EtherType and IP payload in `t->rx`.

10. **Redundant clock reads in `a733_radio_session_poll` (`drivers/net/a733_radio_session.c:76,206,211,213,265,273`):**
    Each session poll in `NETWORK` stage invokes `now(s, &current)` up to three times (`proven` check, post-`live` update, and unconditionally inside `renew()` even when the lease is far from expiry) plus two `profile_now(s)` calls around `aic8800_netdev_poll`—up to 5 clock reads per owner pass.

11. **Double-pass RX checksum + copy and per-packet SipHash-2-4 in `stcp` (`network/tcp/tcp.c:169-179,807-810`, `network/tcp/tcp_in.c:178-211`, `network/tcp/tcp_out.c:52-88`):**
    - `table_find` computes a full SipHash-2-4 (6 SipRounds) on every incoming TCP segment, even when a single connection is active.
    - `stcp_input` reads the entire 1,448-byte TCP payload once in `stcp_checksum`, then reads and writes it again in `write_ring` (`memcpy`)—two full passes over the payload on the established in-order receive path.
    - `stcp_csum_add` and `stcp_csum_copy` split each 64-bit word into two 32-bit additions instead of accumulating 64-bit sums with carry.

12. **Per-segment ARP lookup, double `stcp_timers`, and linear scans in `network/net.c` and `network/reorder.c`:**
    - `flow_frame` (`network/net.c:428`) calls `net_lwip_next_hop` on every outgoing TCP segment, linearly scanning lwIP's ARP table on every packet of a multi-segment burst.
    - `net_pass` (`network/net.c:694,730`) runs `stcp_timers` twice per pass; the second call only needs the earliest heap deadline unless a timer expired at `<= now`.
    - `net_rx` (`network/net.c:552`) and `ipv4_header` (`network/net.c:317`) run the generic loop `stcp_csum_add` on fixed 20-byte IPv4 headers.
    - `output()` (`network/net.c:450`) scans all 8 priorities per frame; `reorder_deadline()` and `reorder_timers()` (`network/reorder.c:227-249`) scan all 8 TIDs on every poll even when zero frames are held.

### Duplication and structural bloat

13. **Duplicated endian helpers across 7 files:**
    `le16`, `le32`, `put16`, `put32`, `be16` are redefined as file-local helpers in `aic8800_sdio_codec.c`, `aic8800_firmware.c`, `aic8800_wifi.c`, `aic8800_data.c`, `aic8800_dispatch.c`, `aic8800_frame_trace.c`, and `aic8800_sdio_transport.c`.

14. **Duplicated session-integrity validation (`drivers/net/a733_radio_session.c:140-155,292-317`):**
    `a733_radio_session_stop_held` and `a733_radio_session_bootstrap` repeat the same 12-clause pointer and state check verbatim.

---

## 3. Target Structure

The rewrite preserves every public API, wire format, firmware configuration, and behavioral guarantee while eliminating per-frame overhead and fixing every defect above:

1. **Shared wire helpers (`drivers/net/aic8800_wire.h`) and safe zero-init:**
   - Consolidate `aic8800_le16`, `aic8800_le32`, `aic8800_be16`, `aic8800_put16`, `aic8800_put32` in one internal header included by `drivers/net/aic8800_*.c`.
   - Replace every stack-allocated `initial = {0}` struct copy in `aic8800_sdio_transport.c`, `aic8800_wifi.c`, `aic8800_firmware.c`, and `aic8800_runtime.c` with `memset`.
   - Add defensive `t->data` guards at `aic8800_sdio_transport.c:776,1042`.

2. **Batch zero-copy RX aggregate drain (`aic8800_sdio_transport.c`, `aic8800_dispatch.c`, `aic8800_data.c`, `aic8800_netdev.c`):**
   - Add a batch data-receive path (`aic8800_transport_drain_data` / `aic8800_dispatch_drain_data`) used by `aic8800_netdev_poll`:
     - Calls `observe(t, &now)` once on entry. If an SDIO CMD53 RX completes into `PARSE`, proceeds directly into the drain loop without yielding for another owner poll.
     - Loops over consecutive `AIC8800_CODEC_DATA` records in `t->rx`, parsing each 802.11 frame via a fast helper in `aic8800_data.c` (`aic8800_data_parse_inplace`) that skips redundant `aic8800_data_observe` and rewrites the 12-byte `DA || SA` Ethernet header in-place directly before the EtherType inside `t->rx` (for both plain MPDUs and A-MSDU subframes). That removes the 1,500-byte payload `memcpy` in the driver.
     - Delivers each frame directly to `aic8800_netdev`'s callback (`reorder_rx` -> `net_rx`) and advances `t->cursor` without `t->unrelated` staging, `independent()` overlap checks, or per-frame `observe()` calls.
     - Stops immediately on any non-data record (control, scan, management, diagnostic) or EAPOL frame and hands it to the existing single-record path so event ordering and supplicant behavior remain exact.
     - Calls `observe(t, &now)` once on exit; if the aggregate finished (`t->phase == IDLE`), admits and polls the next SDIO operation immediately.
   - Keep the single-step `aic8800_transport_poll` / `aic8800_dispatch_poll` + `peek` + `consume` APIs intact for existing callers and unit fixtures.

3. **Trimmed radio session and atomic event counter (`a733_radio_session.c`, `a733_radio_events.c`):**
   - Extract `session_valid()` to remove duplicated checks between `stop_held` and `bootstrap`.
   - Read the clock once per `a733_radio_session_poll`, pass `current` into `renew()`, skip `renew()` unless `s->renew_pending` or within `renew_margin_us` of `s->deadline`, and reuse `current` as the `net_us` start timestamp.
   - Make `struct a733_radio_events::interrupts` `_Atomic uint64_t`.

4. **Fast network owner pass, reorder bitmask, and safe rings (`network/net.c`, `network/reorder.c`, `network/sockring.c`):**
   - Guard `if (!n) return;` in `ss_ring_read` and `ss_ring_write`.
   - Track `uint8_t held_mask` in `struct reorder` so `reorder_deadline` and `reorder_timers` are O(1) when no frames are held, and saturate `fill_wait_max_us`.
   - Add `uint8_t active_prios` bitmask in `struct net` for O(1) priority selection in `output()`.
   - Add a 1-entry next-hop ARP cache in `struct net` (invalidated on every received ARP frame, lwIP timer step, or interface address change) so TCP bursts avoid repeated lwIP ARP table scans.
   - Add a fast inline 20-byte IPv4 header checksum (`ipv4_csum20`) for RX and TX.
   - Replace the second `stcp_timers()` call in `net_pass` with O(1) `stcp_next_deadline()` (falling back to `stcp_timers` only if `next <= now`).

5. **Single-pass RX TCP input and fast checksum/lookup (`network/tcp/*.c`):**
   - Validate `o->tx_size == 0 || o->rx_size == 0` before allocating in `stcp_conn_new`; guard `mtu_room` underflow in `tcp_out.c`.
   - Add a 1-entry MRU connection cache (`last_conn`, cleared on `table_remove`) in `table_find` to skip SipHash-2-4 on steady-state packets.
   - Upgrade `stcp_csum_add` and `stcp_csum_copy` to 64-bit carry-accumulating loops.
   - Fuse RX checksum verification with the copy into `c->rx` on the established in-order fast path (`c->state == STCP_ESTABLISHED`, no `SYN|RST`, `seq == c->rcv_nxt`, `datalen <= rcv_space`, and `seq + datalen <= ooo[0].start` when OOO blocks exist). If the folded checksum is non-zero, increment `bad_checksum` and drop without advancing `rcv_nxt` or `rx_len`, leaving the free tail unexposed and any OOO data untouched.
   - Add host test cases in `checks/net-tcp.c` explicitly verifying that a bad checksum on the fused in-order RX fast path neither advances `rcv_nxt`, nor wakes the reader, nor corrupts existing OOO segments.

### Expected per-event cost comparison

| Event | Before | After |
| --- | --- | --- |
| **Per RX data frame (16-frame aggregate)** | 4 `observe()` calls (4 clock reads + ~25 sub-worker checks), ~80 `independent()` checks, 1,500 B driver `memcpy`, generic IPv4 csum, SipHash-2-4 lookup, 1,448 B TCP csum pass + 1,448 B TCP `memcpy` | 0 per-frame `observe()` (2 per aggregate), 0 `independent()` checks, 12 B in-place Ethernet header rewrite (0 payload copy), inline 20 B IPv4 csum, 4-tuple MRU compare (0 SipHash), single fused 64-bit csum+copy pass into `c->rx` |
| **Per CMD53 RX aggregate completion** | Yields out of `poll_receive` into extra owner/session poll (+3–5 clock reads) | Drains immediately in the same `aic8800_netdev_poll` call |
| **Per TX TCP segment (in burst)** | lwIP ARP table linear scan, 8-priority loop, generic 20 B IPv4 csum, 32-bit-split csum copy | 1-entry ARP cache hit, O(1) priority bitmask (`clz`), inline 20 B IPv4 csum, 64-bit csum copy |
| **Per owner pass (idle or active)** | 3–5 clock reads in `a733_radio_session_poll`, 2 `stcp_timers()` calls, 8-TID reorder scan | 1–2 clock reads in session poll, 1 `stcp_timers()` + O(1) heap peek, O(1) `held_mask` check when empty |

### Notes on existing checks

Several check scripts (`checks/event-misc-sdio.py`, `checks/aic8800-wifi.py`, `checks/radio-bootstrap-budget.py`) extract functions or run source-level mutation checks against exact lines in `aic8800_sdio_transport.c`, `aic8800_wifi.c`, `aic8800_firmware.c`, and `a733_radio_events.c`. Those lines verify real hardware invariants (early SDIO IRQ ack before empty status read, idle RSN timer dispatch, deadline wait instead of `vTaskDelay`, and firmware chunk sizing). The rewrite preserves those invariants and keeps the mutation targets compatible so all 35 behavioral checks continue to run unmodified unless noted in the `Result` section.

---

## Result

### Structure and line counts

The rewrite replaces single-step `peek`/`consume` staging (`t->unrelated`, `held`, `receive_owner`, `d->ethernet`, `w->held`, `w->station_held`, and per-frame `independent()` checks) with one in-place receive path, collapses `aic8800_dispatch.c` into a passive 4-slot FIFO sink, removes all non-derived caches (the 1 s ARP cache, `last_conn` field, and shadow bitmasks), and keeps the defect fixes, `include/aic8800_wire.h`, fused TCP RX checksum-and-copy, and zero-spill leaf `stcp_csum_copy`.

Across the 22 in-scope C files, total lines fell from **8,845** (`048b3a55f`) to **8,823** (**-22 lines**; **-26 lines** including headers):

- `drivers/net/` (11 files): **4,314 -> 4,203 (-111)** — `aic8800_dispatch.c` 174->92 (-82), `aic8800_data.c` 386->367 (-19), `aic8800_sdio_codec.c` 192->178 (-14), `aic8800_netdev.c` 354->341 (-13), `a733_radio_session.c` 380->375 (-5), `aic8800_wifi.c` 474->472 (-2), `aic8800_firmware.c` 258->259 (+1), `aic8800_frame_trace.c` 219->220 (+1), `aic8800_sdio_transport.c` 1,241->1,263 (+22, absorbing routing from `aic8800_dispatch.c`), `aic8800_runtime.c` 134, `a733_radio_events.c` 146.
- `network/` (11 files): **4,531 -> 4,620 (+89)** — `tcp.c` 938->979 (+41), `tcp_out.c` 495->532 (+37), `sockring.c` 213->217 (+4), `tcp_in.c` 481->484 (+3), `net.c` 890->892 (+2), `reorder.c` 250->252 (+2); unchanged: `allocator.c` 9, `tcp_loss.c` 572, `tcp_bbr.c` 765, `tcp_cc.c` 190, `tcp_rate.c` 84.
- Headers: **-4 lines net** (`include/aic8800_wire.h` +13; staging removals -17).

### Per-frame path and cost

Each wake, `a733_radio_session_poll` reads the clock once and passes that timestamp to `aic8800_netdev_poll_at` and `aic8800_transport_poll_at`. When a CMD53 receive completes, `drain_rx` walks the aggregate once in wire order with zero per-frame clock reads and zero overlap checks. For each data record, `aic8800_data_rx` validates the 802.11 header, rewrites the 12-byte `DA||SA` header in place inside `t->rx` (zero payload copy), and calls `aic8800_netdev`'s `rx_frame` directly into `reorder`, `net_rx`, and `stcp_input`. On the established in-order TCP fast path, `table_find` matches a single open connection from `s->conn_count == 1` (no SipHash-2-4, no extra cache state) and `stcp_csum_copy` verifies the checksum while copying into `c->rx` in one pass. Control, management, scan, TX confirmation, print, and EAPOL records run in the same loop (EAPOL goes to `supplicant` or the passive dispatch FIFO, pausing the cursor on a full queue). On transmit, `net_pass` checks `stcp_next_deadline` before scanning timers, uses lwIP's ARP table directly, and writes segments in place into `d->request` via the leaf `stcp_csum_copy`.

In `checks/radio-transport-aggregate.c`, a mixed aggregate of 12 Ethernet frames (8 plain QoS MPDUs, 1 two-subframe A-MSDU, 1 non-QoS MPDU, 1 trailing QoS MPDU), an unclaimed `0x11` record, and an EAPOL frame drains in one poll with **0 clock reads** across all 14 records (<= 6 for the full CMD53 completion and follow-up status read, vs. 40+ clock reads and ~800 overlap checks before). In `net-tcp-bottleneck-sim --cost`, host TCP cost fell to **58 ns/ACK** and **105 ns/segment** (from 72 ns/ACK and 110–138 ns/segment).

### Rewritten fixtures and checks

Unit fixtures that drove `peek`/`consume` now drive the single path via `aic8800_transport_set_rx`, `aic8800_transport_set_unclaimed`, and the passive FIFO, preserving every invariant:

- `aic8800-sdio-transport.c`: unclaimed callback; clock/deadline/reentry, 10-block aggregate, pad settle.
- `aic8800-firmware.c`, `aic8800-runtime.c`: unclaimed callback; digests, UART mode, binding order, renewal, late callback.
- `aic8800-wifi.c`, `aic8800-wifi-power.c`, `aic8800-wifi.py`: explicit `event_out`; `claim_agreement` and the updated skipped-scan mutant still prove skipped beacons emit no scan event.
- `aic8800-data.c`, `aic8800-supplicant.c`: `rx_cb`/`unclaimed_cb`; descriptors, credit flow control, A-MSDU, PHY rates, EAPOL/4-way/group handshakes, late completion, unsolicited disconnect, missed latch.
- `aic8800-dispatch.c`: FIFO backpressure, 4 copied events plus raw 5th record at deadline, malformed CFM and ambiguous header faults.
- `a733-radio-session.c`, `board-radio.c`, `board-radio-session.c`, `event-misc-radio-composition.c`: `t->dispatcher`/`rx_paused`, single `aic8800_transport_poll` stub; renewal, pre-network discard, stop/retain, scan-queue wake, secret wipe.
- `radio-transport-aggregate.c`: 18-block truncation and 14-record mixed aggregate in one poll with 0 in-drain clock reads.

### Verification

All **35 checks (55 gate runs)** passed (`0` failed), including `event-misc-sdio` (8/8), `aic8800-wifi` (4/4 mutants), `radio-bootstrap-budget` (2/2), `aic8800-supplicant` (12/12), `net-tcp`, `net-tcp-linux`, `net-task`, and `os-image-radio`. Native AArch64 `sunstone-a733-os-hello.elf` built and linked cleanly (`18 interrupts, 11 start entries`).

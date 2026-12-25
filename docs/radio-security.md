# Native WPA2 and WPA3 station security

SunstoneOS implements WPA2-Personal (four-way handshake and group-key renewal) and the WPA3-Personal SAE (Simultaneous Authentication of Equals) exchange by adapting the BSD-licensed RSN (Robust Security Network) code from `wpa_supplicant 2.12`. Two native workers connect that state machine to the AIC8800D80 firmware (`include/aic8800_security.h`, `drivers/net/aic8800_security.c`, `include/aic8800_supplicant.h`, `drivers/net/aic8800_supplicant.c`, `drivers/net/aic8800_sae.c`).

WPA2-PSK with CCMP-128, key installation, controlled-port opening, and encrypted IPv4/SSH traffic are board-demonstrated on ports 3-1 and 3-3 using the bring-up CE entropy reservoir ([status/radio.md](status/radio.md), [radio-entropy.md](radio-entropy.md)). Production entropy qualification, firmware key-replacement verification, and WPA3 SAE association remain open.

## WPA2-PSK admission and action ordering

`aic8800_supplicant_init()` validates and copies the caller's `struct aic8800_supplicant_config`, requiring a 32-byte prederived Pairwise Master Key (PMK), the access point's observed RSN information element, nonzero entropy and beacon evidence records, and an entropy callback returning `1` only after filling every requested byte. `aic8800_rsn_ciphers_accepted()` ([include/aic8800_supplicant_rsn.h](../include/aic8800_supplicant_rsn.h)) requires CCMP-128 group cipher, CCMP-128 pairwise cipher, PSK key management, and PMF (Protected Management Frames) not required. Enterprise EAP, fast transition, multi-link operation, and PMKSA caching are disabled.

When the upstream RSN state machine emits outgoing EAPOL frames or key installs, callbacks copy them into an 8-slot `actions[]` ring (`AIC8800_SUPPLICANT_ACTIONS`), executed one firmware operation at a time.

1. **Four-way handshake.** After M1–M3 and sending M4, the adapter waits for M4's nonzero firmware TX confirmation (`0x12`, ignoring the ACK bit as the vendor SDIO driver does so AP retransmissions recover lost frames), then installs the pairwise key (`MM_KEY_ADD_REQ`, message 36, 44 bytes, key ID 0, AP `sta_idx`, cipher 2) and group key (key ID 1–3, `sta_idx = 0xff`), verifying status `0` and unique `hw_key_idx` in `MM_KEY_ADD_CFM` (message 37, at least 2 bytes).
2. **Controlled port.** Only after the state machine reaches `WPA_COMPLETED` and every queued action finishes does the worker send `ME_SET_CONTROL_PORT_REQ` (message 5124, 2 bytes) and await `ME_SET_CONTROL_PORT_CFM` (message 5125), setting `authorized`, `port_confirmed`, and `wifi.link = AIC8800_WIFI_SECURED`.
3. **Group rekeying and command-lane sharing.** Group renewals install the new group key before replying and reopening data access. Identical key material is never reinstalled into an active slot so firmware receive packet numbers are preserved. Security commands share the firmware command lane with Wi-Fi management and wait only while `aic8800_wifi_command_pending()` is true, allowing group rekeys during an active associated scan.
4. **Deferred EAPOL input.** While one action is in flight, the adapter buffers at most one incoming EAPOL frame from the admitted BSSID (`deferred_rx[]`) and drops excess duplicates (`dropped_eapol`) so firmware confirmations continue draining without deadlock.

## Failure states, retirement, and memory arena

The supplicant distinguishes recoverable handshake failure from internal or firmware faults.

- **Handshake failure (`AIC8800_SUPPLICANT_FAILED`).** Triggered when the handshake deadline expires, the link drops mid-handshake, or the RSN machine requests deauthentication or reconnect (such as a wrong passphrase). Any in-flight firmware command drains, queued actions drop, and the board owner disconnects, retires security, and retries with backoff ([radio-service-stages.md](designs/radio-service-stages.md#retries)).
- **Terminal fault (`AIC8800_SUPPLICANT_FAULT`).** Triggered by entropy refusal, clock regression, action-queue overflow, rejected key add, generation mismatch, or retirement timeout. Faults close data access immediately, record `stop_site`, and retain state until external recovery.
- **Retirement and rearm.** `aic8800_supplicant_retire()` closes the controlled port and deletes all installed keys (`MM_KEY_DEL_REQ`, message 38) when the link is still up. After an unsolicited link-down, the firmware station and pairwise key are already gone, so retirement deletes only group keys and wipes pairwise state locally. Once retired, the PMK, key records, timers, and static arena (32 × 2 KiB + 4 × 16 KiB blocks, wiped on free) are zeroed, and `aic8800_supplicant_rearm()` allows reuse on a later association generation. Retirement is refused while roaming is unresolved.

<a id="wpa3-personal-authenticates-but-cannot-yet-associate"></a>

## WPA3 SAE authentication status

SAE authenticates a password in two 802.11 Authentication frames each way (commit and confirm) to derive a fresh 32-byte PMK and 16-byte PMKID. In builds with `SUNSTONE_AIC8800_SAE`, `aic8800_supplicant_sae_start()`, `aic8800_supplicant_sae_receive()`, and `aic8800_supplicant_sae_clear()` ([drivers/net/aic8800_sae.c](../drivers/net/aic8800_sae.c)) implement the station side using unmodified `wpa_supplicant` `sae.c` and `dragonfly.c`.

- **Curves and password element.** Tries NIST P-256, P-384, and P-521 (groups 19, 20, 21) in order on status 77 refusals, with downgrade rejection on H2E commits. Uses Hash-to-Element (H2E) when the AP's RSNXE (`ap_rsnx`) advertises H2E, otherwise hunting-and-pecking.
- **Anti-clogging and bounds.** Handles status 76 anti-clogging token requests (with or without H2E token containers), caps total commits at 5, discards reflected commits, enforces `sae_deadline`, and wipes the password on `sae_clear()`.

Four pieces are still required before WPA3-Personal can associate on hardware (so `aic8800_supplicant_claim()` currently refuses `AIC8800_SUPPLICANT_SAE`).

1. **External authentication path.** Handling `SM_EXTERNAL_AUTH_REQUIRED_IND`, sending/receiving management Authentication frames through the data/management path, and answering `SM_EXTERNAL_AUTH_REQUIRED_RSP`.
2. **Protected Management Frames (PMF).** Setting `MFP_IN_USE`, advertising PMF in the RSN IE, checking `MM_FEAT_MFP_BIT`, and installing BIP-CMAC-128 integrity group keys (IGTK).
3. **SAE association and handshake check.** Allowing SAE AKM in `SM_CONNECT_REQ` and host-testing the SAE four-way handshake.
4. **Board profile support.** Adding a security-mode selector and password support to the board radio profile, plus testing against a WPA3 access point.

## OpenSSL supplies the elliptic-curve arithmetic

Because `wpa_supplicant 2.12` implements `crypto_ec_*` and `crypto_bignum_*` only via OpenSSL or wolfSSL, SAE builds link a minimal static `libcrypto.a` from OpenSSL 3.5.9 (`cmake/openssl.cmake`, `drivers/net/aic8800_openssl.c`, `drivers/net/aic8800_openssl_libc.c`) and replace `wpa_supplicant`'s internal hash/AES files with `crypto_openssl.c`.

- **Configuration and seeding.** Built once per build directory with `-Os`, `no-threads`, `no-asm`, `no-cached-fetch` (saving ~65 KiB of heap), `--with-rand-seed=none`, and all unused ciphers/protocols disabled. Every allocation uses the FreeRTOS heap and is wiped on free. A built-in provider feeds OpenSSL's AES-256 CTR-DRBG strictly from the entered supplicant's `os_get_random` callback (failing outside supplicant entry with no wall-clock reseed).
- **Footprint and board integration constraints.** Measured in the retired AArch64 network model under QEMU, OpenSSL added 991,775 bytes of code/rodata (+37,553 bytes for SAE), held 80,491 bytes of FreeRTOS heap after two exchanges, and peaked at 130,422 bytes during setup. Linking SAE into a board image requires resolving two build conflicts. First, OpenSSL's recipe emits FP/SIMD instructions while board C files compile with `-mgeneral-regs-only`. Second, `aic8800_openssl_libc.c` defines `malloc`, `free`, `abort`, `__errno`, `_ctype_`, `strtoul`, and `qsort`, which collide with newlib (`runtime/newlib.c`).

## Provenance, security advisories, CMake, and host checks

- **wpa_supplicant 2.12.** Archive [wpa_supplicant-2.12.tar.gz](https://w1.fi/releases/wpa_supplicant-2.12.tar.gz), SHA-256 `08e23937e16d0155e55cab2b51f51fbe10d80a1aa91c4e15442645059b737ef6`, BSD license (`COPYING` and `wpa_supplicant/README` must accompany distributions). Checked against [w1.fi/security/](https://w1.fi/security/) on 2026-10-16. The archive includes mitigations for [advisory 2026-2 (PMKSA context)](https://w1.fi/security/2026-2/missing-network-context-validation-for-pmksa-caching.txt) and [advisory 2026-1 (multi-link parsing)](https://w1.fi/security/2026-1/missing-ml-parsing-validation.txt).
- **OpenSSL 3.5.9.** Archive [openssl-3.5.9.tar.gz](https://github.com/openssl/openssl/releases/download/openssl-3.5.9/openssl-3.5.9.tar.gz), SHA-256 `603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a`, Apache-2.0 (`LICENSE.txt` must accompany distributions), fetched with `tools/fetch-sources.py openssl`.
- **CMake helpers.** Include `cmake/radio-security.cmake` and call `sunstone_enable_radio_security(target /abs/path/wpa_supplicant-2.12)` (verifies archive hashes and defines `SUNSTONE_AIC8800_RSN`). For SAE, set `SUNSTONE_OPENSSL_DIR`, include `cmake/openssl.cmake`, and call `sunstone_enable_radio_sae(target /abs/path/wpa_supplicant-2.12)` afterward (defines `SUNSTONE_AIC8800_SAE`).
- **Host checks.** `checks/aic8800-supplicant.py` (with `--case NAME` and optional `--openssl`) tests the four-way handshake, group rekey, replay rejection, associated scan + rekey, bad MIC, key timeout/failure, trace variants, early EAPOL, and retirement. `checks/aic8800-security.py --native` checks the freestanding AArch64 link closure. `checks/sae-openssl.py` verifies IEEE 802.11-2020 Annex J.10 vectors, hunting-and-pecking, H2E, group fallback, anti-clogging, downgrade/reflection rejection, entropy refusal, and deterministic repeatability under fixed entropy.

# Video, image codecs and deinterlacing

An OS image can link any combination of the JPEG, H.264 and High Efficiency
Video Coding (HEVC) decoders on Video Engine 0 (`VE0`). Applications
[select one codec per open](../video-decode-os.md) and close `VE0` before
switching. On board port 3-1, one boot decoded a JPEG, closed the session and
reopened `VE0` for three 720p High-profile H.264 pictures, matching reference
pixels on all four. Applications can also encode JPEG and H.264 on Video
Engine 1 (`VE1`) and run the `DI301` hardware deinterlacer.

## Capabilities

| Capability | Board-demonstrated scope | Measurement or limit |
| --- | --- | --- |
| JPEG to G2D | [Frame 32](display-g2d.md#g2d) from a saved 1080p USB capture. Luma matched software decode within 1 code, and chroma stayed within 1 code of the paired source row range. | Decode 13.667 ms, scale to 480 × 270 in 7.406 ms, handoff and Cyclic Redundancy Check (CRC) 12.084 ms. One frame gives no sustained rate. |
| `VE0` JPEG resolution changes | One open session on port 3-1 decoded 48 × 32, 1920 × 1080 and 48 × 32 images, all matching reference output. | [Captured stream](../evidence/video.jsonl) `1797996480035962783-c33fec40`. The corrected host decoder verified clean close offline. |
| `VE0` restart with G2D open | Port 3-1 converted 60 alternating 1080p JPEGs across two decoder sessions while G2D reused the same `YU12` and RGB surfaces with intact guards and checksums. | [Replay](display-g2d.md#g2d) measured 33.12 frames/s including validation. |
| `VE0` cold start | Port 3-1 at the vendor 624 MHz operating point | Open configures `PLL_VE0` with `N = 78` and `P0 = 3`. Clean close allows reopening JPEG or switching codecs. [PLL design](../designs/video-pll.md) |
| Baseline JPEG decode | 64 exact 48 × 32 frames on one public API open on port 3-1 | First owner request took 642.0 µs. Warm application requests took 343.8 µs median through pixel publication (12.8 µs median trigger to interrupt). Host checks cover larger sizes and portrait geometry. [Decoder service](../video-decode-os.md#board-stages) |
| H.264 decode | On port 3-1, an Instantaneous Decoder Refresh (IDR) and two P pictures matched FFmpeg byte for byte for 720p High from `VE1` and 1080p Constrained Baseline with 8 cropped rows. | [Video evidence](../evidence/video.jsonl) `1798051384249629973-d643f36a` and `1798051450904449385-9ed985ec`. Continuation across calls needs board verification. |
| HEVC cropping | Port 3-1 decoded the same four pictures with 6 pixels removed on the left, 4 on the right, 2 at the top and 8 at the bottom. Both prediction slots kept the full 2048 × 1080 frame. | All four 2038 × 1070 NV12 outputs matched an independent crop of the FFmpeg decode. [Run 1798228446362566904-9c52f478](../evidence/video.jsonl) |
| HEVC decode | Main 8-bit 2048 × 1080 on port 3-1. Three calls on one open decoded an IDR and three P pictures, reusing both reference slots. | All four `NV12` frames matched FFmpeg. With only input cleaned on continuation, pictures 3 and 4 reached trigger 684 and 651 µs after the previous copy (including inter-call time). [Video evidence](../evidence/video.jsonl) `1798073035111524763-d35a3473`. |
| `DI301` `WEAVE` | Standalone diagnostic on port 3-1 with one exact 640 × 480 `NV12` frame | All 460,800 bytes matched. `START` to interrupt took 1.710 ms, and programming through output copy took 12.138 ms. [DI301 evidence](../evidence/deinterlace-native.jsonl) |
| `DI301` `WEAVE` and `MOTION` service | Public API check on port 3-3 with 640 × 480 `NV12` inputs and a moving bar | `WEAVE` recombined alternating rows. `MOTION` preserved top-field rows, interpolated bottom-field chroma and interpolated bottom-field luma where motion occurred (interpolating all bottom-field luma rows with fresh history). Output field timing remains open. [OS deinterlacer](../os-device-services.md#di301-deinterlacer) |
| `VE1` cold start | Port 3-1 at the vendor 624 MHz operating point | Open acquires PCK600 power domain 3 and programs `PLL_VE1`. [Encoder design](../designs/video-encode.md#the-cold-start-of-the-encoder) |
| Shared NV12 input | On 3-1, G2D scaled a VGA frame and VE1 encoded the same allocation as JPEG. | Both readers finished before release. The diagnostic copied the preview to preserve it across destination reuse. [Record](../evidence/video.jsonl) `1798323758880402164-00b03cb4` |
| JPEG encode | Public API on port 3-1 with `NV12`, `NV21`, `I420` and `YV12` inputs across a test grid through 1080p | Quality 75 streaming reached 871 pictures/s at VGA and 296 pictures/s at 720p. [Encoder design](../designs/video-encode.md#the-service-and-the-interface) |
| H.264 encode | Fixed-QP High profile at VGA, 720p and 1080p on port 3-1. FFmpeg decoded all 36 1080p pictures with minimum luma Peak Signal-to-Noise Ratio (PSNR) of 41.69 dB. | The 1080p queue reached 143.3 pictures/s during encoding (excluding frame generation, capture and transport). [Video evidence](../evidence/video.jsonl) `1798051547635271126-36a00f5c`. |

The [encoder API](../../include/sunstone_video_encode.h) provides blocking
open and close plus an ordered submit/reap queue for one producer task. `VE1`
maps application inputs directly for both codecs, writes JPEG entropy bytes
into application outputs, and stages H.264 access units in a private bitstream
ring before copying them out. Reap every result before closing to finish all
queued pictures (an early close marks unstarted pictures as failed after
shutdown), and reap all remaining results after a clean close before opening
another stream. A device fault blocks further opens until reboot. On port 3-1,
run `1798134385447803059-bb266f51` ([video evidence](../evidence/video.jsonl))
encoded 36 VGA H.264 pictures, closed cleanly and reopened `VE1` for JPEG,
producing a 14,054-byte JPEG identical byte for byte to the standalone run.

Keep both encoder allocations live from first submission through close. The
owner pins both in the memory ledger on first preparation. After a device
fault, failed pictures become reapable once the owner stops Direct Memory
Access (DMA) and returns outputs to the CPU.

The [DI301 API](../../include/sunstone_deinterlace.h) provides blocking open,
run and close for `NV12` pictures from 32 × 32 up to 2048 × 1280, mapping
application planes for Input-Output Memory Management Unit (IOMMU) master 9.
Host checks validate job admission and compare register words. `DI301` keeps
allocations mapped if interrupt masking fails or an active engine cannot be
reset, whereas an idle engine detaches before closing clock gates. If local
shutdown fails, the service retains its `DE_SYS` use and parent clocks and
refuses further jobs. [`checks/deinterlace-service.c`](../../checks/deinterlace-service.c)
covers retries after failed interrupt masking, reset and lease returns.

## Open work

1. Qualify sustained live JPEG decoding with varying sizes, lengths and
   buffer growth, and verify board fault recovery.
2. Qualify longer HEVC and H.264 picture groups, sustained decode, broader
   profiles (CABAC, Main 10, multiple references) and recovery under load.
3. Establish `DI301` `MOTION` output field timing for both field orders, and
   add interfaces and board tests for temporal noise reduction (TNR) and film
   detection.
4. Exercise encoder shutdown under load, distinct per-picture input buffers,
   wider strides and rate control.
5. Verify `DI301` shutdown on hardware with an interrupt in flight, checking
   DMA retirement and shared `DE_SYS` clock ownership while another user
   remains active.

## Evidence

See [the video decoder PLL design](../designs/video-pll.md) for PLL evidence.

Board results are recorded in `docs/evidence/video.jsonl`. Add new entries
with `tools/evidence.py add`.

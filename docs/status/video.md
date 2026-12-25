# Video, image codecs and deinterlacing

An image can link any combination of JPEG, H.264 and HEVC decoders.
Applications [select one codec per open](../video-decode-os.md) and close
the decoder before switching. On port 3-1, one boot decoded a JPEG,
closed the session and reopened the engine for three 720p High H.264
pictures. All four matched the reference pixels.
Applications can also encode JPEG and H.264 and use the DI301 deinterlacer.

## Capabilities

| Capability | Board-demonstrated scope | Measurement or limit |
| --- | --- | --- |
| JPEG to G2D | [Frame 32](display-g2d.md#g2d) from a saved 1080p USB capture. Luma was within one code of the software decode. Chroma was within one code of the paired source row range. | Decode 13.667 ms, scale to 480 × 270 in 7.406 ms, handoff and CRC 12.084 ms. This single frame gives no sustained rate. |
| VE0 JPEG resolution changes | One session on 3-1 decoded 48×32, 1920×1080 and 48×32 images. All three matched the reference output. | [Captured stream](../evidence/video.jsonl), `1797996480035962783-c33fec40`. The corrected host decoder verified the closed state offline. |
| VE0 restart with G2D open | Port 3-1 converted 60 alternating 1080p JPEGs across two decoder sessions. G2D reused the same YU12 and RGB surfaces. All guards and checksums matched. | [Replay](display-g2d.md#g2d) measured 33.12 frames/s including validation. |
| VE0 cold start | Port 3-1 at the vendor 624 MHz operating point | Open configures PLL_VE0 with N=78 and P0=3. A clean close permits a new JPEG open on the board. [PLL design](../designs/video-pll.md) |
| Baseline JPEG decode | 64 exact 48-by-32 frames under one public API open on port 3-1 | The first owner request took 642.0 µs. Warm application requests took a median of 343.8 µs through pixel publication, with a median of 12.8 µs from trigger to IRQ. Host checks cover larger images and portrait geometry. [Decoder service](../video-decode-os.md#board-stages) |
| H.264 decode | On 3-1, the IDR and two P pictures matched FFmpeg byte for byte for 720p High from the board encoder and 1080p Constrained Baseline with eight cropped rows. | [Video evidence](../evidence/video.jsonl) `1798051384249629973-d643f36a` and `1798051450904449385-9ed985ec`. Continuation across calls needs board verification. |
| HEVC decode | Main 8-bit 2048 × 1080 on port 3-1. Three calls decoded an IDR and three dependent P pictures, reusing both reference slots. | All four NV12 frames matched FFmpeg. With only the input cleaned on continuation, the third and fourth pictures reached the trigger 684 and 651 µs after the preceding copy, including time between calls. [Video evidence](../evidence/video.jsonl) `1798073035111524763-d35a3473`. |
| DI301 WEAVE | Standalone diagnostic on port 3-1 with one exact 640-by-480 NV12 frame | All 460,800 bytes matched. START to IRQ took 1.710 ms. Programming through output copy took 12.138 ms. [DI301 evidence](../evidence/deinterlace-native.jsonl) |
| DI301 WEAVE and MOTION service | Public API check on port 3-3 with 640-by-480 NV12 inputs and a moving bar | WEAVE recombined alternating rows. MOTION preserved top-field rows, interpolated bottom-field chroma and interpolated bottom-field luma where motion was detected. With fresh history it interpolated all bottom-field luma rows. Output field timing remains open. [OS deinterlacer](../os-device-services.md#di301-deinterlacer) |
| VE1 cold start | Port 3-1 at the vendor 624 MHz operating point | Open acquires power domain 3 and programs PLL_VE1. [Encoder design](../designs/video-encode.md#the-cold-start-of-the-encoder) |
| JPEG encode | Public API on port 3-1 with NV12, NV21, I420 and YV12 inputs across a test grid through 1080p | Quality 75 streaming reached 871 pictures/s at VGA and 296 pictures/s at 720p. [Encoder design](../designs/video-encode.md#the-service-and-the-interface) |
| H.264 encode | Fixed-QP High at VGA, 720p and 1080p on 3-1. FFmpeg decoded all 36 pictures at 1080p with minimum luma PSNR of 41.69 dB. | The 1080p queue delivered 143.3 pictures/s during encoding. [Video evidence](../evidence/video.jsonl) `1798051547635271126-36a00f5c`. This excludes source generation, capture and transport. |

The [encoder API](../../include/sunstone_video_encode.h) provides blocking
open and close and an ordered submit/reap queue for one producer task. The
encoder maps the application's input directly for both codecs. It writes
JPEG entropy data into the application's output and stages H.264 access units
in a private bitstream ring before copying them out. Reap all answers before
closing a stream to finish every picture. An early close reports any
unstarted pictures as failures after shutdown. After a clean close, reap all
remaining results before opening another stream. A device fault blocks further
opens until reboot. The host model switched from JPEG to H.264. On 3-1,
[run `1798134385447803059-bb266f51`](../evidence/video.jsonl) encoded
36 VGA H.264 pictures, closed the stream and reopened VE1 for JPEG.
The 14,054-byte JPEG matched the standalone capture byte for byte.

The [DI301 API](../../include/sunstone_deinterlace.h) provides blocking open,
run and close. It accepts NV12 up to 2048 by 1280 and maps application planes
for master 9. Host checks exercise job admission and compare register
programming. DI301 keeps the job's allocations mapped if interrupt masking
fails or an active engine cannot be reset. An idle engine can detach before
its gates close. If local shutdown fails, the service keeps its DE_SYS use
and parent clocks and refuses jobs. The [service check](../../checks/deinterlace-service.c)
covers retries after failed interrupt masking, reset and lease returns.

Keep both encoder allocations alive from the first
submission through close. The encoder takes ledger holds when it prepares
the first picture. A failed job becomes available to reap after the owner
has stopped DMA and returned the output to the CPU.

## Open work

1. Qualify sustained live JPEG decoding with varying lengths, dimensions
   and buffer growth. Check fault recovery on the board.
2. Qualify longer HEVC and H.264 groups, sustained
   decode, broader profiles and recovery under load.
3. Establish the MOTION output's field timing and behavior for both field
   orders. Temporal noise reduction and film detection need service
   interfaces and physical qualification.
4. Exercise encoder shutdown under load, then qualify distinct per-picture
   inputs, wider geometry and rate control.
5. Verify DI301 shutdown on the board with an interrupt in flight.
   Check DMA retirement and shared clock ownership through failure and
   recovery while another DE_SYS user remains active.

## Evidence

The [video decoder PLL design](../designs/video-pll.md) links to the PLL evidence.

Board results are records in `docs/evidence/video.jsonl`; add one with `tools/evidence.py add`.

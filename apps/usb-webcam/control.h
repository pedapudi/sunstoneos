#ifndef USB_WEBCAM_CONTROL_H
#define USB_WEBCAM_CONTROL_H

/* Diagnostic wire format. Timestamps are 24 MHz ticks unless marked _us. */
#include <stdint.h>
#include <stddef.h>

#define CONTROL_MAGIC UINT32_C(0x31544355) /* UCT1 */
#define DECODE_MAGIC UINT32_C(0x33544355) /* UCT3 */
#define COUNTER_PER_US 24u
#define CONTROL_PERIOD_US 1000u
#define CONTROL_PERIODS 2000u
#define CONTROL_MAX_FRAMES 128u
#define CONTROL_WIDTH 1920u
#define CONTROL_HEIGHT 1080u
#define CONTROL_JPEG_BYTES (CONTROL_WIDTH * CONTROL_HEIGHT * 2u)

enum control_sample_status {
    CONTROL_SKIPPED, CONTROL_ADC_FAILED, CONTROL_LATE_SAMPLE,
    CONTROL_WRITE_FAILED, CONTROL_READBACK_FAILED, CONTROL_OK
};
struct control_sample {
    uint32_t wake, sampled, written;  /* ticks from the beginning of the phase */
    uint16_t code;
    uint8_t level, status;
};
struct control_phase {
    uint64_t began;
    struct control_sample sample[CONTROL_PERIODS];
};
struct control_frame {
    uint64_t acquired, sequence;
    uint32_t bytes, valid;
};
struct control_result {
    uint32_t magic, camera_requested;
    int32_t adc_open, gpio_open, adc_close, gpio_close, camera_status;
    uint32_t frames, extra_frames, jpeg_bytes;
    struct control_phase phase[2];
    struct control_frame frame[CONTROL_MAX_FRAMES];
};
/* UCT1 appends the first JPEG. UCT3 appends this report, the reduced
 * luma plane, the last gathered JPEG and its packed YU12 pixels.
 * Both pixel arrays are omitted if the final frame failed. */
struct decode_frame {
    uint64_t gathered, released, trigger, irq, published, returned;
    uint64_t completed_us, no_slot_drops, ready, luma_sad;
};
struct decode_report {
    int32_t allocated, opened, closed, freed;
    uint32_t fault_step, fault_value, decoded, pixel_bytes;
    struct decode_frame frame[CONTROL_MAX_FRAMES];
};
_Static_assert(sizeof(struct control_sample) == 16, "control sample wire size");
_Static_assert(sizeof(struct control_frame) == 24, "camera frame wire size");
_Static_assert(offsetof(struct control_result, phase) == 40, "control header wire size");

_Static_assert(sizeof(struct decode_frame) == 80, "decode frame wire size");
_Static_assert(offsetof(struct decode_report, frame) == 32, "decode header wire size");
#define CONTROL_PIXEL_BYTES (CONTROL_WIDTH * CONTROL_HEIGHT * 3u / 2u)
_Static_assert(!(CONTROL_WIDTH % 8 || CONTROL_HEIGHT % 8), "luma reduction reads complete 8 by 8 blocks");
#define CONTROL_LUMA_BYTES ((CONTROL_WIDTH / 8u) * (CONTROL_HEIGHT / 8u))
#define USB_WEBCAM_CONTROL_BYTES (sizeof(struct control_result) + sizeof(struct decode_report) + \
                                  CONTROL_LUMA_BYTES + CONTROL_JPEG_BYTES + CONTROL_PIXEL_BYTES)
void usb_webcam_camera_phase(struct control_result *result, void *work, uint64_t end);
void *usb_webcam_camera_open(struct control_result *result);
void usb_webcam_decoder_close(struct control_result *result, void *work);
void usb_webcam_control_if_requested(void);

#endif

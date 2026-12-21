#ifndef USB_WEBCAM_CONTROL_H
#define USB_WEBCAM_CONTROL_H

/* Diagnostic wire format. Counter fields are 24 MHz ticks. */
#include <stdint.h>
#include <stddef.h>

#define CONTROL_MAGIC UINT32_C(0x31544355) /* UCT1 */
#define CONTROL_PERIOD_US 1000u
#define CONTROL_PERIODS 2000u
#define CONTROL_MAX_FRAMES 128u
#define CONTROL_JPEG_BYTES (1920u * 1080u * 2u)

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
    uint8_t jpeg[CONTROL_JPEG_BYTES];
};
_Static_assert(sizeof(struct control_sample) == 16, "control sample wire size");
_Static_assert(sizeof(struct control_frame) == 24, "camera frame wire size");
_Static_assert(offsetof(struct control_result, phase) == 40, "control header wire size");

#define USB_WEBCAM_CONTROL_BYTES sizeof(struct control_result)
void usb_webcam_control_if_requested(void);

#endif

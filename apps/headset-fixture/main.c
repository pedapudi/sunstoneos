/* headset-fixture: an application that declares the headset device, so that its image links the headset service, the
 * Bluetooth stack and the mSBC codec (cmake/sunstone-image.cmake). The gate builds it to check that library; the
 * profile's mode chooses CVSD (2) or mSBC (3) at run time, so one image covers both codecs. It captures one segment and
 * finishes with its length. */
#include "sunstone_app.h"
#include "sunstone_classic.h"

/* One headset and one incoming refusal, SDP and RFCOMM, one SCO link and key. */
SS_BLUETOOTH_CLASSIC_DECLARE(2,2,1,1);

void headset_fixture_main(const struct ss_grant *grant);
void headset_fixture_init(void);

struct headset_fixture_result {
    uint64_t bytes;
    uint32_t frames, reserved;
};
_Static_assert(sizeof(struct headset_fixture_result) <= 48, "headset-fixture result fits the --result-bytes of its session");

/* The headset's format, 16 kHz mono 16-bit, with room for ten seconds of samples. */
static const struct ss_audio_format format = {16000, 1, 16, 1, 160000};

void headset_fixture_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
void headset_fixture_main(const struct ss_grant *grant)
{
    if (ss_capture_open(&format) != 1) ss_fail(3);
    void *pcm;
    size_t bytes = 0;
    int r;
    while ((r = ss_capture(1, &pcm, &bytes)) == 0) {
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_usb_wait(1000);
    }
    if (r < 0) ss_fail(2);
    const struct headset_fixture_result result = {bytes, grant->capture_frames, 0};
    ss_finish(&result, sizeof(result));
}

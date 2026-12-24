/* Display test: list the outputs through the OS service (include/sunstone_display_service.h), read the modes of the
 * first connected one, set its preferred mode (else its first) in XRGB8888, show colour bars in two frames that
 * alternate for a few flips, play optional HDMI audio, turn the output off, and report what it found. The report is
 * the record below, which the host decodes by its layout; a board with nothing connected reports that and finishes. */
#include "sunstone_app.h"
#include "sunstone_audio_stream.h"
#include "sunstone_display_service.h"
#include <errno.h>

void display_test_main(void);
void display_test_init(void);

#define MODES 8u
#define FLIPS 8u
struct report {
    uint64_t magic;                                  /* "DISPLAY2" */
    int32_t outputs_status, modes_status, set_status, off_status, memory_status, info_status;
    struct ss_display_output outputs[SS_DISPLAY_OUTPUTS];
    int32_t output;                                  /* the output used, -1 none connected */
    struct sunstone_display_mode modes[MODES], chosen;
    int32_t show_status[FLIPS];
    uint64_t show_ticks[FLIPS], set_ticks, off_ticks;
    struct ss_display_info info;
    int32_t release_status;                          /* 1 unattempted, else ss_memory_status */
    int32_t audio_status;                            /* 0 skipped, 1 drained, -1 failed */
    uint64_t audio_frames;                           /* stereo frames queued */
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);

void display_test_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    /* Setting a mode reads the EDID (about 0.1 s a block) and waits 50 ms for the link. */
    ss_progress_window(2000000);
}
/* Eight vertical bars (white, yellow, cyan, green, magenta, red, blue, black), rotated by `shift` bars, with a black
 * frame two pixels wide so that overscan is visible. */
static void bars(uint32_t *p, unsigned width, unsigned height, unsigned shift)
{
    static const uint32_t colour[8] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0};
    for(unsigned y = 0; y < height; ++y)
        for(unsigned x = 0; x < width; ++x)
            p[(size_t)y * width + x] = x < 2 || y < 2 || x + 2 >= width || y + 2 >= height ? 0 :
                colour[(x * 8u / width + shift) & 7u];
}
/* Keep the bars on screen until the last stereo frame drains. A wait
 * after each commit signals either a free slot or final completion. */
static int play_pcm(unsigned output)
{
    const int fd = ss_file_open("/input/pcm", SS_FILE_READ);
    if(fd < 0) return fd == -ENOENT ? 0 : -1;
    const size_t period = SS_I2S_PERIOD_WORDS * sizeof(int16_t);
    uint64_t left;
    int status = -1;
    if(ss_display_info(output, &report.info) != 1 || !report.info.edid_lpcm48_stereo ||
       ss_file_fstat(fd, &left, NULL) || !left || left % 4u) goto close;
    while(left) {
        const size_t bytes = left > period ? period : (size_t)left;
        const enum ss_i2s_part part = left > period ? SS_I2S_PERIOD :
                                      report.audio_frames ? SS_I2S_LAST : SS_I2S_CLIP;
        void *pcm;
        if(ss_hdmi_audio_reserve(bytes, part, &pcm) != 1) {
            if(!report.audio_frames) goto close;
            goto stop;
        }
        if(ss_file_read(fd, UINT64_MAX, pcm, bytes) != (long)bytes || ss_i2s_play_commit() != 1) goto stop;
        left -= bytes;
        report.audio_frames += bytes / 4u;
        if(ss_i2s_wait_until(ss_counter_ticks() / 24u + 1500000u) != 1) goto stop;
        ss_progress();
    }
    if(ss_i2s_play_done() == 1) {
        status = 1;
        goto close;
    }
stop:
    /* Stop also cancels an outstanding slot after a short read. */
    ss_progress();
    if(ss_i2s_play_stop() == 0 && ss_i2s_wait_until(ss_counter_ticks() / 24u + 1500000u) == 1)
        (void)ss_i2s_play_stop();
close:
    return ss_file_close(fd) ? -1 : status;
}
void display_test_main(void)
{
    report.magic = UINT64_C(0x3259414c50534944);
    report.output = -1;
    report.release_status = 1;
    report.outputs_status = ss_display_outputs(report.outputs);
    for(int i = 0; i < report.outputs_status && report.output < 0; ++i)
        if(report.outputs[i].state == SS_DISPLAY_CONNECTED) report.output = i;
    /* None connected: report the first output's record, which says why when it is unavailable. */
    if(report.output < 0) {
        report.info_status = ss_display_info(0, &report.info);
        ss_finish(&report, sizeof(report));
    }
    const unsigned output = (unsigned)report.output;
    report.modes_status = ss_display_modes(output, report.modes, MODES);
    if(report.modes_status <= 0) {
        (void)ss_display_info(output, &report.info);
        ss_finish(&report, sizeof(report));
    }
    report.chosen = report.modes[0];
    for(int i = 0; i < report.modes_status && i < (int)MODES; ++i)
        if(report.modes[i].flags & SUNSTONE_MODE_PREFERRED) { report.chosen = report.modes[i]; break; }
    const unsigned width = report.chosen.width, height = report.chosen.height;
    const uint64_t frame = (uint64_t)width * height * 4u;
    void *memory = 0;
    report.memory_status = ss_memory_acquire(2u * frame, SS_MEMORY_READ | SS_MEMORY_WRITE, &memory);
    if(report.memory_status != SS_MEMORY_OK) ss_finish(&report, sizeof(report));
    uint32_t *frames[2] = {memory, (uint32_t *)((uint8_t *)memory + frame)};
    bars(frames[0], width, height, 0);
    bars(frames[1], width, height, 4);
    uint64_t t = ss_counter_ticks();
    report.set_status = ss_display_set_mode(output, &report.chosen, SS_DISPLAY_XRGB8888);
    report.set_ticks = ss_counter_ticks() - t;
    ss_progress();
    for(unsigned i = 0; i < FLIPS && report.set_status == 1; ++i) {
        t = ss_counter_ticks();
        report.show_status[i] = ss_display_show(output, frames[i & 1u], width * 4u);
        report.show_ticks[i] = ss_counter_ticks() - t;
        ss_progress();
    }
    if(report.show_status[FLIPS - 1] == 1) report.audio_status = play_pcm(output);
    t = ss_counter_ticks();
    report.off_status = ss_display_off(output);
    report.off_ticks = ss_counter_ticks() - t;
    report.info_status = ss_display_info(output, &report.info);
    if(report.off_status == 1) report.release_status = ss_memory_release(memory);
    ss_finish(&report, sizeof(report));
}

/* SPDX-License-Identifier: GPL-2.0-only */
/* Input source for the hosted fixture. The real heat workers still compute and join. */
#include "sunstone_app.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void thermal_perf_init(void);
extern void thermal_perf_main(void);
static unsigned step;
static const char *scenario;
/* The heat's length (/input/heat-us): 12 s, the length the fixture had when a 35 s finish time less the cooling and join
 * budget set it. */
static const uint64_t heat_length_us = 12000000;

int ss_storage_files(unsigned files, size_t each) { (void)files; (void)each; return 0; }
int ss_file_open(const char *path, unsigned flags) { return strcmp(path, "/input/heat-us") || flags != SS_FILE_READ ? -2 : 3; }
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes)
{
    assert(fd == 3 && !offset && bytes == sizeof heat_length_us);
    memcpy(data, &heat_length_us, bytes);
    return (long)bytes;
}
int ss_file_close(int fd) { return fd == 3 ? 0 : -9; }
uint64_t ss_counter_ticks(void) { return (1000000u + step*25000u) * UINT64_C(24); }
void ss_fail_value(uint32_t detail, uint32_t value)
{ fprintf(stderr,"fixture failure %#x operand %u\n",detail,value); exit(2); }

void __wrap_ss_activity_begin(void)
{
    assert(step>=2); /* The first modeled read carries no sample. */
}

void __wrap_ss_thermal_status(struct ss_thermal_status *t)
{
    ++step;
    int passive = strcmp(scenario,"soak") && step >= 5 && step < 18;
    *t=(struct ss_thermal_status){.seen=31, .sequence=step, .level=(unsigned)passive,
        .cause=(unsigned)passive, .passive=(unsigned)passive, .now_us=ss_counter_ticks()/24,
        .millicelsius={passive ? 44500 : 40800, 39200, 38000, 40000, 39500}};
    if (step==1) { t->seen=0; t->sequence=0; t->cause=4; }
    if (!strcmp(scenario,"stale") && step==6) { t->stale=2; t->cause |= 2; }
    /* Time runs past the heat's end after an owner that kept the old voltage. */
    if (!strcmp(scenario,"rail") && step>=17) t->now_us+=8000000;
}

int __wrap_ss_clock_info(char *line, size_t bytes)
{
    int middle = strcmp(scenario,"soak") && step >= 12 && step < 23;
    return snprintf(line,bytes,
        "CLOCK cpu_l_mhz=%u cpu_b_mhz=%u cpu_l_mv=%u cpu_b_mv=%u transitions=%u dsu_mhz=%u sid=0\n",
        middle ? 1196 : 1794, middle ? 1404 : 2002, middle ? 800 : 1000,
        middle && strcmp(scenario,"rail") ? 800 : 1050, step < 12 ? 3 : middle ? 6 : 9, middle ? 910 : 1274);
}
int main(int argc, char **argv)
{
    if (argc!=2) return 2;
    scenario=argv[1];
    thermal_perf_init();
    thermal_perf_main();
    return 2;
}

#ifndef SUNSTONE_DEVICE_BOOT_H
#define SUNSTONE_DEVICE_BOOT_H

enum {
    OS_DISABLE_DISPLAY = 1u << 0,
    OS_DISABLE_CAMERA = 1u << 1,
    OS_DISABLE_PCIE = 1u << 2,
    OS_DISABLE_DEINTERLACE = 1u << 3,
};

/* The storage worker calls this once before publishing the mount result. */
void os_device_tasks_start(unsigned disabled);

/* Publish the decision once, after attempting all enabled owners. */
void os_obs_device_boot(unsigned disabled, unsigned failed);

int os_display_launch(void);
int os_camera_launch(void);
int os_pcie_launch(void);
int os_deinterlace_launch(void);

#endif

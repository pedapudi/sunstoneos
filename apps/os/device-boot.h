#ifndef SUNSTONE_DEVICE_BOOT_H
#define SUNSTONE_DEVICE_BOOT_H

/* Service, boot.txt name, disable bit and observation class. Every image
 * accepts the same names. Only linked owners participate in launch. */
#define OS_BOOT_DEVICES(X) \
    X(DISPLAY, display, 0, DISPLAY) \
    X(CAMERA, camera, 1, CAMERA) \
    X(PCIE, pcie, 2, PCIE) \
    X(DEINTERLACE, deinterlace, 3, ENGINE)

#define DECLARE_DEVICE(id, name, bit, kind) \
    enum { OS_DISABLE_##id = 1u << bit }; int os_##name##_launch(void);
OS_BOOT_DEVICES(DECLARE_DEVICE)
#undef DECLARE_DEVICE

/* The storage worker calls this once before publishing the mount result. */
void os_device_tasks_start(unsigned disabled);

/* Publish the decision once, after attempting all enabled owners. */
void os_obs_device_boot(unsigned disabled, unsigned failed);

#endif

/* The part of apps/os/os.h that the observer adapter (apps/os/npu-observe.c) uses: whether the NPU service has opened. */
#ifndef CPU_NPU_CHECK_OS_H
#define CPU_NPU_CHECK_OS_H
enum os_service { OS_SERVICE_NPU };
int os_service_started(enum os_service service);
#endif

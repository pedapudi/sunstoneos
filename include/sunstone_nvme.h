#ifndef SUNSTONE_NVME_H
#define SUNSTONE_NVME_H
/* An NVMe drive behind the PCIe port (include/sunstone_pcie.h): one namespace, read and written in logical blocks. The OS
 * runs the drive's admin queue and one I/O queue pair; a command's completion interrupt wakes the OS owner, which copies
 * the data between the application's buffer and the drive's DMA memory. Each call blocks its task until its commands
 * have completed. ss_nvme_info reports controller faults. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Open namespace namespace_id (1 for most drives) of the drive behind the port, bringing the port up first when it is not
 * open: 1 open, 0 link stayed down through the deadline, -1 the device is not an NVMe controller, the namespace does not exist or has a block
 * format this service does not run (metadata per block), or the controller did not start. The owner allows 127.5 s
 * per ready transition. Open rejects an NVMe 2.x controller that reports a longer ready-with-media timeout
 * (CRTO.CRWMT) before enabling it. Opening an open drive shuts it down and starts it again. */
int ss_nvme_open(uint32_t namespace_id);
/* The open namespace and its controller. blocks and block_bytes are the namespace's size and logical block size;
 * max_blocks is the most one command moves (the controller's MDTS, or one PRP list page where MDTS sets no limit) and
 * reads and writes of more blocks are split into commands of that size. queue_entries is each queue's size. status is
 * the last failed command's NVMe status field (completion dword 3 bits 31:17), fault the first failed step (0 none;
 * enum in apps/os/nvme.c). Strings are as the controller reports them, space padded, not terminated. 1 filled. */
struct ss_nvme_info {
    uint64_t blocks;
    uint32_t block_bytes, max_blocks, namespace_id, version;
    uint16_t vendor, queue_entries;
    char serial[20], model[40], firmware[8];
    uint32_t status, fault, fault_detail;
};
int ss_nvme_info(struct ss_nvme_info *);
/* Transfer a nonempty range starting at lba within the open namespace. Supply a data buffer of
 * blocks * block_bytes bytes and a completed_blocks output that does not overlap it. Both pointers are required.
 * Return 1 on full success, -1 on refusal or command failure. *completed_blocks counts consecutive blocks covered
 * by successful commands starting at lba (zero on refusal). Reads leave the rest of the buffer untouched. A failed write
 * command may have changed additional blocks. Use ss_nvme_flush for durability. */
int ss_nvme_read(uint64_t lba, uint32_t blocks, void *data, uint32_t *completed_blocks);
int ss_nvme_write(uint64_t lba, uint32_t blocks, const void *data, uint32_t *completed_blocks);
/* Make every block written so far survive a loss of power: a write may complete while its data is only in the drive's
 * volatile cache. 1 done, -1 when the drive is not open or the command failed. */
int ss_nvme_flush(void);
/* Delete the I/O queues, shut the controller down normally (which commits its volatile write cache), clear its bus
 * mastering and close the port (ss_pcie_close). 1 closed. */
int ss_nvme_close(void);

#ifdef __cplusplus
}
#endif
#endif

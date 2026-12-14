#ifndef SUNSTONE_A733_PCIE_NVME_H
#define SUNSTONE_A733_PCIE_NVME_H
#include "a733_pcie_function.h"
#define A733_PCIE_NVME_BYTES 4096u
#define A733_PCIE_NVME_CLASS UINT32_C(0x010802) /* Mass storage, NVM, NVMe I/O. */
struct a733_pcie_nvme_read_request {
    uint64_t lba;
    uint32_t blocks;
};
/* Owner-supplied CPU storage. The driver owns these records until stop. */
struct a733_pcie_nvme_read_state {
    struct a733_pcie_nvme_read_request request;
    unsigned done;
};
struct a733_pcie_nvme_config {
    uint64_t identity,timeout_us; /* Bounds each admin command, read batch and shutdown. */
    uint16_t vendor,device;
    unsigned function,irq,vectors;
    uint32_t namespace_id;
    unsigned read_concurrency;
    size_t read_bytes; /* Largest request per concurrent read. */
    struct a733_pcie_nvme_read_state *reads; /* read_concurrency entries. */
};
/* Copied controller and namespace identity; strings are not terminated. */
struct a733_pcie_nvme_identity {
    uint16_t vendor,subsystem_vendor;
    uint32_t version,namespaces;
    uint64_t blocks;
    unsigned lba_shift,mdts;
    uint32_t max_read_blocks;
    char serial[20],model[40],firmware[8];
};
/* Fixed read-only NVM command-set consumer of one PCIe function, adapted from
 * the pinned U-Boot polled driver (drivers/nvme/nvme.c). There is one serial
 * admin queue pair and one I/O pair sized for the registered read batch.
 * The BAR0 rule admits the exact commands and PRP lists built by the driver.
 * The controller must start disabled. Queue and data memory must be identity
 * mapped, non-cacheable and below 4 GiB. It stays retained after stop or fault. */
struct a733_pcie_nvme {
    struct a733_pcie_nvme *self;
    struct a733_pcie_function function;
    struct device_memory_pool *pool;
    struct a733_pcie_nvme_config config;
    struct device_memory_lease lease;
    struct device_memory_extent memory;
    struct a733_pcie_nvme_identity identity;
    size_t offsets[6],data_stride,data_pages;
    uint64_t deadline,ready_us;
    uint32_t stride,events,depth,batch_count,in_flight,unread;
    uint16_t tail[2],head[2],command_id,io_id;
    uint8_t phase[2];
    unsigned stage,failed,pending,cq_ack;
};
int a733_pcie_nvme_init(struct a733_pcie_nvme *,struct a733_pcie *,
    const struct a733_pcie_nvme_config *,struct device_memory_pool *,
    const struct a733_pcie_irq_ops *);
/* READY: idle with I/O queues; DONE data waits for copy. PENDING: progressing.
 * STOPPED: controller shut down, function stopped and port held in PERST.
 * deadline bounds this call's port access; each command keeps timeout_us. */
enum a733_pcie_result a733_pcie_nvme_poll(struct a733_pcie_nvme *,uint64_t deadline);
enum a733_pcie_result a733_pcie_nvme_identity(struct a733_pcie_nvme *,struct a733_pcie_nvme_identity *);
/* Publish the batch with one SQ doorbell. The owner serializes all calls.
 * The submitted array is copied and may be reused on return. A new batch
 * can start after the caller copies every read in the previous batch. */
int a733_pcie_nvme_submit_reads(struct a733_pcie_nvme *,
    const struct a733_pcie_nvme_read_request *,unsigned count);
enum a733_pcie_result a733_pcie_nvme_copy_read(struct a733_pcie_nvme *,
    unsigned index,void *out,size_t bytes);
/* Queue one 4096-byte diagnostic read if it contains at least one full logical block. */
int a733_pcie_nvme_read(struct a733_pcie_nvme *,uint64_t lba);
/* Copy a completed read out and return to READY. */
enum a733_pcie_result a733_pcie_nvme_copy(struct a733_pcie_nvme *,uint8_t[4096]);
/* Delete the I/O queues, request a normal controller shutdown, clear bus
 * mastering after shutdown completes, stop the function and then the port. */
int a733_pcie_nvme_shutdown(struct a733_pcie_nvme *);
/* Exact BAR0 write rule supplied to the function layer and native filter. */
int a733_pcie_nvme_write_allowed(const void *,unsigned bar,uint32_t offset,uint32_t value);
#endif

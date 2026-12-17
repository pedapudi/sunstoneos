#ifndef SUNSTONE_BT_H4_H
#define SUNSTONE_BT_H4_H
#include "a733_uart.h"

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
#include "bt_measure.h"
#else
#define BT_MEASURE_BEGIN(name) ((void)0)
#define bt_measure_fifo(start, rx, tx) ((void)0)
#define bt_measure_record(start, type, bytes, owner) ((void)0)
#endif

#define BT_H4_BUDGET 64u
#define BT_H4_FIFO_BYTES 256u /* UART1 receive FIFO depth. */
#define BT_H4_EVENT_BYTES (2u + UINT8_MAX)
#define BT_H4_MAX_PACKET 65539u
/* Packet bytes include the HCI header, excluding the H4 type byte. Event,
 * ACL, SCO and ISO are retained unchanged; payload semantics remain external. */
struct bt_h4_storage { uint8_t *bytes; size_t capacity; };
enum bt_h4_owner { BT_H4_FREE, BT_H4_PARTIAL, BT_H4_COMPLETE, BT_H4_OWNED };
struct bt_h4_record {
    struct bt_h4_storage storage;
    size_t length, expected;
    uint64_t serial, tag;
    unsigned type, header;
    enum bt_h4_owner owner;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    uint64_t received_ticks;
#endif
};
struct bt_h4_binding {
    struct a733_uart *uart;
    uint64_t firmware_generation, uart_generation, frame_timeout_us;
    uint32_t baud;
    /* Exact 1 attests live firmware bootstrap completion, H4 mode/baud,
     * exclusive UART1/pin/rail/clock ownership, and unchanged generations.
     * Bounded, non-reentrant; it must not access UART data/status registers. */
    int (*current)(void *, uint64_t firmware_generation, uint64_t uart_generation);
    void *context;
};
enum bt_h4_state { BT_H4_CLOSED, BT_H4_ACTIVE, BT_H4_FAULT };
enum bt_h4_fault { BT_H4_ERROR_NONE, BT_H4_ERROR_UART, BT_H4_ERROR_BINDING, BT_H4_ERROR_CLOCK,
    BT_H4_ERROR_STEP_DEADLINE, BT_H4_ERROR_PARTIAL_DEADLINE, BT_H4_ERROR_TX_DEADLINE,
    BT_H4_ERROR_TYPE, BT_H4_ERROR_LENGTH, BT_H4_ERROR_RECORD, BT_H4_ERROR_LINE };
/* Zero-init once. One serialized task owns transport and UART for the entire
 * lifetime. Other task/ISR UART accesses are forbidden. Keep the UART GIC
 * interrupt masked by default; the platform schedules bounded task polls.
 * irq_enable selects deferred owner-task IIR service under a mask-only ISR.
 * No buffer/object reinitialization on fault.
 * Storage and object lifetimes extend through external recovery on any fault.
 * No implicit firmware load, reset, generation change or H4 resynchronization. */
struct bt_h4 {
    struct bt_h4_binding binding;
    struct a733_uart_plan uart_plan;
    struct bt_h4_record *records;
    struct a733_uart_byte staging[BT_H4_FIFO_BYTES];
    uint8_t tx[259];
    const uint8_t *tx_payload;
    size_t tx_header;
    size_t tx_length, tx_offset, staged, stage_offset;
    uint64_t now, deadline, partial_deadline, tx_deadline, next_serial, stage_tag;
    uint64_t wake; /* bt_h4_wait */
    unsigned count, assembling, deferred_irq;
    enum bt_h4_state state;
    enum bt_h4_fault fault_reason;
};
/* Wake the owner at this time: called by the step that will act on it. The owner clears wake before each pass, so a time
 * that no step of the latest pass waits for is not listed. */
static inline void bt_h4_wait(struct bt_h4 *q, uint64_t at)
{ if (at && (!q->wake || at < q->wake)) q->wake = at; }
/* Each record supplies its .storage before init. Record metadata and packet
 * storage must be disjoint from each other, UART, transport and config.
 * Capacity 257..65539. Invalid input leaves object untouched and does no I/O.
 * A full pool retains staged bytes and stops FIFO reads; peer RTS/CTS and
 * worker scheduling must prevent overrun. A timeout still faults this lifetime. */
int bt_h4_init(struct bt_h4 *, const struct bt_h4_binding *,
               struct bt_h4_record *, unsigned count, uint64_t deadline);
/* Replace receive records at an idle boundary, preserving the UART lifetime
 * and serial numbers. 1 replaced, 0 busy, -1 invalid. No UART I/O. */
int bt_h4_use_receive(struct bt_h4 *, struct bt_h4_record *, unsigned count);
/* 1 when a range cannot alias receive record metadata or any packet bytes. */
int bt_h4_receive_disjoint(const struct bt_h4 *, const void *, size_t);
/* Opt in once immediately after init, before any frame/command and before
 * unmasking the source. The caller owns platform deferred_irq=1, a mask-only
 * ISR and the mask/sync/service/rearm sequence. Only the owner task touches
 * UART registers. Accepted command/ACL/SCO publication arms THRE directly.
 * An uncertain arm retains the frame and faults; never retransmit it. */
int bt_h4_irq_enable(struct bt_h4 *,uint64_t deadline);
/* Whether the deferred owner can rearm RX: staged bytes require task service
 * first, and a full record pool keeps the source masked until record release.
 * Record release and newly available work must notify the same owner. */
int bt_h4_irq_ready(const struct bt_h4 *);
/* Minimum of the caller's fixed lifetime/protocol bound and pending frame/TX
 * deadlines. Zero refuses a closed/faulted transport or zero caller bound. */
uint64_t bt_h4_deadline(const struct bt_h4 *,uint64_t until);
/* Commands only; parameters copied before return, length <=255. No automatic
 * retransmission. Returns 1 accepted, 0 busy, -1 invalid/fault. */
int bt_h4_command(struct bt_h4 *, uint16_t opcode, const uint8_t *, size_t,
                  uint64_t deadline);
/* Borrow an immutable ACL payload until the last frame byte is accepted or
 * external recovery resolves a fault. handle_flags includes the 12-bit handle
 * and PB flag (0 start on LE-U, 1 continuation, 2 start on ACL-U); broadcast
 * is forbidden. No data-credit
 * admission occurs here: an exclusive upper owner must reserve it first. */
int bt_h4_acl(struct bt_h4 *, uint16_t handle_flags, const uint8_t *, size_t,
              uint64_t deadline);
/* Borrow one synchronous payload; header status bits are zero on host TX.
 * The synchronous owner reserves its own controller credit before calling.
 * Payload1..255 bytes, handle0..0x0eff; same retained-fault contract as ACL. */
int bt_h4_sco(struct bt_h4 *,uint16_t handle,const uint8_t *,size_t,uint64_t deadline);
/* At most budget parser bytes per step. Default mode receives and transmits at
 * most budget bytes per step. Deferred mode receives or transmits up to one
 * UART FIFO on the decoded IIR cause (continuing an ACL/SCO payload after its
 * header in the same THRE wake) and parses RX across steps without rearming.
 * TX follows an RX-empty observation with no staged, partial or unprocessed
 * complete records. OWNED records allow TX when a free slot permits that
 * observation. tag labels eligibility at RX acquisition and stays attached
 * through staging. Fault retains all cursors and records. */
int bt_h4_step(struct bt_h4 *, unsigned budget, uint64_t tag, uint64_t deadline);
/* Earliest record with selected ownership. Pointer is immutable until exact
 * serial release; no ownership mutation by caller. COMPLETE is worker-private,
 * OWNED is application-visible. On fault records remain inspectable. */
const struct bt_h4_record *bt_h4_next(const struct bt_h4 *, enum bt_h4_owner);
int bt_h4_own(struct bt_h4 *, uint64_t serial);
int bt_h4_release(struct bt_h4 *, uint64_t serial);
void bt_h4_fail(struct bt_h4 *);
#endif

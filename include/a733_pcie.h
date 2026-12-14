#ifndef SUNSTONE_A733_PCIE_H
#define SUNSTONE_A733_PCIE_H
#include "a733_pmic.h"
#include "a733_fault_block.h"

enum a733_pcie_result { A733_PCIE_PENDING, A733_PCIE_READY, A733_PCIE_BUSY,
    A733_PCIE_INVALID, A733_PCIE_RETAINED, A733_PCIE_STOPPED };
/* This profile requires an authenticated V1.2 board/endpoint handoff: external
 * endpoint power is already stable, PD22 is its active-low PERST (the platform
 * asserts it when it takes the pins), and PD23 is not driven.
 * The caller excludes secure/remote writers, GIC handlers and interrupt-route
 * writers for INTIDs168–175/184/185, and all COMB1 USB3 users. Shared
 * SERDES100MHz and PCK7 are already ON. No global reset or rail write occurs.
 * Identity-mapped Device apertures and reviewed operation-specific recovery
 * are prerequisites: qualified independent reset, or supervised permanent
 * retention until confirmed whole-board power removal. Software deadlines
 * cannot recover stalled MMIO; the physical recovery path must be qualified before use.
 * deadline bounds bring-up's software progress, not an unresponsive physical
 * bus access. Every later operation takes its caller's deadline.
 */
struct a733_pcie_config {
    uint64_t owner, identity, topology, deadline;
    unsigned pck_client;
    struct a733_pin_config inherited[4]; /* PD20..23; PD22 GPIO output low. */
    uint32_t fabric[3]; /* Exact AHB/NSI/MBUS selectors/divisors/gates. */
    uint32_t fabric_hz[3];
    /* Advertised and target link speed: 1, 2 or 3 for 2.5, 5 or 8 GT/s. The
     * board kernel DTS and native applications select max-link-speed 3. */
    unsigned link_speed;
};
struct a733_pcie_ops {
    int (*now)(void *,uint64_t *);
    int (*current)(void *);
    int (*enter)(void *,uint64_t);
    void (*leave)(void *);
    void (*retain)(void *);
    int (*read)(void *,uintptr_t,unsigned width,uint32_t *);
    int (*write)(void *,uintptr_t,unsigned width,uint32_t);
    int (*outside)(void *,const void *,size_t);
};
struct a733_pcie_endpoint {
    uint16_t vendor, device, command, link_status;
    uint32_t class_revision;
    uint8_t header_type, pcie_cap, msi_cap;
};
/* Unrolled outbound iATU region registers and the DTS 32-bit MEM aperture. */
#define A733_PCIE_ATU_OUTBOUND(region) (UINT32_C(0x06300000)+UINT32_C(0x200)*(region))
#define A733_PCIE_MEM UINT32_C(0x22000000)
#define A733_PCIE_MEM_BYTES UINT32_C(0x06000000)
/* Last programming of one owned outbound region; bytes is zero until first use. */
struct a733_pcie_window { uint32_t type, cpu, pci, bytes; };
/* Private fixed storage, immutable after initialization except through this
 * API. Every dependency has platform lifetime; no copy, rebind or reinit.
 * One designated task advances it. Application configuration reads serialize
 * the same outbound window and cannot write endpoint command/BAR registers.
 */
struct a733_pcie_epf_test;
struct a733_pcie_function;
struct a733_pcie {
    struct a733_pcie *self;
    struct a733_pcie_config config;
    struct a733_pcie_ops ops;
    void *cookie;
    struct a733_clock_leases *clocks;
    struct a733_pins *pins;
    struct a733_rail_leases *rails;
    struct a733_pmic *pmic;
    struct a733_gpu_resource_manager *pck;
    struct a733_clock_token clock;
    struct a733_rail_token rail;
    struct a733_pin_lease_banked pin;
    struct a733_gpu_resource_lease pck_lease;
    struct a733_pmic_lifetime pmic_lifetime;
    struct a733_pmic_request request;
    /* DCDC2 core0.8V, then BLDO1 PD-bank1.8V; analog routing remains
     * separately authenticated for the fitted board. No BLDO2 inference. */
    struct a733_pmic_snapshot supplies[2];
    struct a733_pcie_endpoint endpoint;
    atomic_uint busy;
    uint64_t deadline,last_now,wait_until;
    uint64_t perst_since; /* Start of the current PERST timing interval: hold start, PHY completion, then release. */
    unsigned phase,phy_index,supply_index,held,failed,clock_retained,rail_retained;
    uint32_t fault_order; /* a733_fault_order.h: taken at the first fault */
    enum a733_fault_block block; /* what the first fault did to the port's own resets and gates */
    unsigned speed_change; /* Directed speed change requested above Gen1. */
    unsigned client_stopped; /* The claimed function client finished its orderly stop. */
    uintptr_t atu_address;
    uint64_t atu_started;
    uint32_t atu_expected;
    unsigned atu_failure; /* 0 none, 1 access/clock failure, 2 time bound, 3 read cap. */
    uint8_t root_cap;
    /* Region 0: core CFG0 window. Region 1: the claimed client's MEM window. */
    struct a733_pcie_window windows[2];
    uint32_t last_value;
    struct a733_pcie_epf_test *test; /* One-way concrete test ownership. */
    struct a733_pcie_function *function; /* One-way general function ownership. */
};
/* Pure initialization. One registry/rail ledger/PCK manager/pin manager must
 * cover every overlapping local and remote writer. Selected parents are held
 * explicitly. Successful snapshots remain borrowed from this same held rail
 * lifetime; they establish programmed values, not electrical measurements.
 */
int a733_pcie_init(struct a733_pcie *,const struct a733_pcie_config *,
    const struct a733_pcie_ops *,void *,struct a733_clock_leases *,struct a733_pins *,
    struct a733_rail_leases *,struct a733_pmic *,struct a733_gpu_resource_manager *);
/* Advances bring-up under config.deadline. A READY port returns READY with no
 * register or lease access. */
enum a733_pcie_result a733_pcie_poll(struct a733_pcie *);
/* READY publishes copied direct endpoint0:0 identity with BME observed clear.
 * Above Gen1 the link trains at 2.5 GT/s, then one directed speed change runs
 * before configuration access; any x1 speed up to link_speed is accepted and
 * every later identity check requires that same negotiated link status.
 * Cold endpoint compliance is trusted; disabled inbound iATU is NOT isolation.
 * No DMA, MSI activation, hotplug, bridge enumeration or memory reclamation is
 * authorized by this initial profile; a claimed client adds only its own
 * operations. Failures keep every lease and any held register mutex. There is
 * no automatic rollback or reset; a733_pcie_stop is the only orderly close.
 */
enum a733_pcie_result a733_pcie_identity(struct a733_pcie *,struct a733_pcie_endpoint *);
/* Read one aligned dword in the direct endpoint's 4KiB config space. Function0
 * is always valid; others require the observed multifunction header. Link,
 * resource health and absolute deadline are checked before/after access.
 * Output remains unchanged on refusal/uncertainty. All public outputs must be
 * disjoint from the complete provider/manager/adapter object graph.
 */
enum a733_pcie_result a733_pcie_config_read(struct a733_pcie *,unsigned function,
    unsigned offset,uint64_t deadline,uint32_t *);

int a733_pcie_output_outside(const struct a733_pcie *,const void *,size_t);
/* Internal client boundary. One client claims the port for its lifetime: the
 * concrete pci-epf-test client or one general function client. Claim
 * reestablishes function zero and cold endpoint state under the existing
 * mutex. No default getter/poll can advance a claimed port. Lock success keeps
 * busy+register ownership through client_end; fault retains resources and any
 * held register mutex. A function client sets client_stopped while it holds
 * that lock, only after its own orderly stop. */
enum a733_pcie_result a733_pcie_test_claim(struct a733_pcie *,struct a733_pcie_epf_test *,uint64_t deadline);
enum a733_pcie_result a733_pcie_test_lock(struct a733_pcie *,struct a733_pcie_epf_test *,uint64_t);
enum a733_pcie_result a733_pcie_function_claim(struct a733_pcie *,struct a733_pcie_function *,uint64_t deadline);
enum a733_pcie_result a733_pcie_function_lock(struct a733_pcie *,struct a733_pcie_function *,uint64_t);
enum a733_pcie_result a733_pcie_client_end(struct a733_pcie *,int);
/* Orderly port stop, advanced by repeated calls until STOPPED or RETAINED.
 * Allowed from READY with no client, or after the function client's stop.
 * The pci-epf-test client has no quiescence proof and cannot stop the port.
 * The port disables outbound region 0, clears LTSSM enable, observes link
 * down and then drives PD22 low to hold the endpoint in PERST. Every lease
 * stays held: no reviewed reverse sequence exists for PHY, clock, PCK or rail
 * state, so a stopped port cannot restart within this boot. */
enum a733_pcie_result a733_pcie_stop(struct a733_pcie *,uint64_t deadline);
/* Internal driver interface: callers already own the common register mutex. */
int a733_pcie_read(struct a733_pcie *,uintptr_t,unsigned,uint32_t *);
int a733_pcie_write(struct a733_pcie *,uintptr_t,unsigned,uint32_t);
/* Disable, observe clear, program and enable one outbound region. Region 0
 * admits only the CFG0 window for bus 1 device 0; region 1 admits one identity
 * MEM window inside the aperture after a client claim. Returns after enable
 * acknowledgment. The recorded window is the region's native write permission. */
int a733_pcie_atu_program(struct a733_pcie *,unsigned region,uint32_t type,
    uint32_t cpu,uint32_t pci,uint32_t bytes);
/* Internal callers hold the register mutex. Program returns after ENABLE is
 * observed; disable returns after clear, before releasing window ownership. */
int a733_pcie_atu_disable(struct a733_pcie *,unsigned region);
int a733_pcie_atu_write_allowed(const struct a733_pcie *,uintptr_t,uint32_t);
int a733_pcie_phy_step(struct a733_pcie *); /* 1 complete,0 pending,-1 fault. */
int a733_pcie_phy_address(uintptr_t,unsigned,unsigned writing);
#endif

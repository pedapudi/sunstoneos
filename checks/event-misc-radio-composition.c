/* Actual board orchestration, including its full existing source-backed
 * coordinator model; scripted lower-station progress isolates wait admission.
 * board-radio.c's event build supplies the event, deadline, notification and
 * network fakes. */
#define main board_reference_main
#define EVENT_MISC_RADIO_COMPOSITION
#include "board-radio.c"
#undef main
int main(void)
{
    assert(board_reference_main()==0);
    memset(&app,0,sizeof(app));atomic_store(&recovery_state,1);atomic_store(&shared.pmic_ready,1);
    time_us=100;app.self=&app;app.constructed=1;app.config.shared=&shared;app.config.recovery_state=&recovery_state;
    app.config.station.owner_task=task;app.config.scan_only=app.config.associate=1;
    app.config.startup_deadline_us=8000;
    app.platform.stage=RSTAGE_READY;app.platform.host.state=SUNXI_SDIO_READY;
    app.station.deadline=9000;app.station.transport.initialized=1;
    app.stage=SCANNING;app.operation_deadline=8000;app.entropy_begun=1;
    entropy_is_ready=1;entropy_is_failed=0;scan_finished=1;station_result=A733_STATION_MANAGEMENT;
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==STARTING&&app.event_ready);
    assert(board_radio_owner_wait(&app,0)==1&&!blocks&&!app.event_ready&&time_us==100);
    /* A bounded station pass advances to the pure-CPU START_RUNTIME transition. */
    app.config.associate=0;app.scan_started=1;app.station.transport.state=AIC8800_TRANSPORT_START_CONFIRMED;
    event_clock_cost=600;event_station_step=1;
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.event_ready);
    event_clock_cost=event_station_step=0;
    uint64_t before=time_us;assert(board_radio_owner_wait(&app,0)==1&&!blocks&&time_us==before);
    /* Former transport/station deadlines cannot pace controller retirement. */
    app.stage=SHUTTING_DOWN;app.platform.stop_requested=1;app.platform.stop_deadline=app.platform.deadline=9000;
    app.platform.host.state=SUNXI_SDIO_QUIESCED;app.platform.stage=RSTAGE_SHUTDOWN_CLOCKS;app.station.deadline=1;
    assert(board_radio_owner_wait(&app,0)==1&&blocks==1&&time_us==before+50);
    app.stage=ONLINE;app.platform.stop_requested=0;app.platform.aborting=1;atomic_store(&app.failed,1);
    app.station.netdev.initialized=1; /* a live network with a timer already due does not pace retirement either */
    before=time_us;assert(board_radio_owner_wait(&app,0)==1&&blocks==2&&time_us==before+50);
    /* Board run 1794712987077481541-5b26ea3e: a scan burst fills the dispatcher's four-event queue, so the next
     * scan record stays held in the transport, which then reports no work while its function interrupt stays
     * masked. The pass that drains the queue must publish ready work; otherwise the owner sleeps to the scan's
     * command deadline and the transport faults (a733_radio.c, stage MANAGEMENT). */
    memset(&app,0,sizeof(app));atomic_store(&recovery_state,1);blocks=0;
    time_us=100;app.self=&app;app.constructed=1;app.config.shared=&shared;app.config.recovery_state=&recovery_state;
    app.config.station.owner_task=task;app.config.scan_only=1;
    app.config.startup_deadline_us=8000;
    app.platform.stage=RSTAGE_READY;app.platform.host.state=SUNXI_SDIO_READY;
    app.station.deadline=9000;app.station.transport.initialized=1;app.station.dispatcher.initialized=1;
    app.stage=SCANNING;app.scan_started=1;app.operation_deadline=8000;
    scan_finished=0;station_result=A733_STATION_MANAGEMENT;staged=0; /* each pass takes one queued event */
    app.station.transport.rx_paused=1;app.station.transport.rx_bytes=64;app.station.transport.cursor=0;
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SCANNING&&app.event_ready);
    assert(board_radio_owner_wait(&app,0)==1&&!blocks&&time_us==100);
    /* With no event taken the held transport is waiting on its consumer; the owner sleeps. */
    staged=1;scan_events_left=0;
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&!app.event_ready);
    assert(board_radio_owner_wait(&app,0)==1&&blocks==1);
    /* A drained queue with nothing held publishes nothing either. */
    staged=0;app.station.transport.rx_paused=0;app.station.transport.cursor=app.station.transport.rx_bytes;
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&!app.event_ready);
    puts("PASS actual board poll preserves scan/budget ready work and retires inactive protocol timers");
    puts("PASS draining a full event queue while the transport holds the next record publishes ready work");
}

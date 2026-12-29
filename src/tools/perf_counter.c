/*
 * VMEXIT perf counter — see perf_counter.h.
 *
 * IOIO port bucket layout matches what we found during Hocus Pocus fade-
 * out diagnosis: 0x3DA vsync poll dominated, then DAC (0x3C8/9), CRTC/
 * Attr (0x3CX), PIT (0x4X), PS/2 (0x6X).  Anything else falls in "other".
 */

#include "tools/perf_counter.h"
#include "tools/serial.h"
#include "tools/tsc.h"
#include "tools/timer.h"   /* wheel telemetry — the preempt rate IS the wheel rate */

/* Off by default — flip to 1 manually when investigating VMEXIT
 * perf regressions.  Wire to an experiment.ini key if we want runtime
 * toggle without a rebuild. */
int perf_enabled = 0;

static UINT64 exit_hist[16];
static UINT64 ioio_bucket[8];
static UINT64 npf_hist[2];   /* [0]=write [1]=read */
static UINT64 total;
static UINT64 last_tsc;
static UINT64 last_total;

static UINT64 vmrun_cycles_sum, vmrun_cycles_count;
static UINT64 handle_cycles_sum[16], handle_count[16];
static UINT64 io_handle_by_port_sum[8], io_handle_by_port_cnt[8];

static UINT8 port_bucket(UINT16 port)
{
    if (port == 0x3C8 || port == 0x3C9)      return 1;
    else if ((port & 0xFFF0) == 0x3C0)       return 2;
    else if ((port & 0xFFF0) == 0x3D0)       return 3;
    else if ((port & 0xFFF0) == 0x220)       return 4;
    else if ((port & 0xFFF0) == 0x040)       return 5;
    else if ((port & 0xFFF0) == 0x060)       return 6;
    return 7;
}

void perf_record_exit(vm_exit_t reason)
{
    if (!perf_enabled) return;
    exit_hist[reason & 15]++;
    total++;
    if (PERF_DUMP_EVERY && (total & (PERF_DUMP_EVERY - 1)) == 0)
        perf_dump("auto");
}

void perf_record_io(UINT16 port)
{
    if (!perf_enabled) return;
    ioio_bucket[port_bucket(port)]++;
}

void perf_record_npf(BOOLEAN is_write)
{
    if (!perf_enabled) return;
    npf_hist[is_write ? 0 : 1]++;
}

void perf_record_vmrun_cycles(UINT64 cycles)
{
    if (!perf_enabled) return;
    vmrun_cycles_sum += cycles;
    vmrun_cycles_count++;
}

void perf_record_handle_cycles(vm_exit_t reason, UINT64 cycles)
{
    if (!perf_enabled) return;
    handle_cycles_sum[reason & 15] += cycles;
    handle_count[reason & 15]++;
}

void perf_record_io_handle_by_port(UINT16 port, UINT64 cyc)
{
    if (!perf_enabled) return;
    UINT8 b = port_bucket(port);
    io_handle_by_port_sum[b] += cyc;
    io_handle_by_port_cnt[b]++;
}

void perf_dump(const char *tag)
{
    UINT64 now = tsc_now();
    UINT64 dt_us = (last_tsc == 0) ? 0 : tsc_to_us(now - last_tsc);
    UINT64 d_total = total - last_total;
    UINT64 ns_per_exit = (d_total == 0 || dt_us == 0) ? 0 : (dt_us * 1000) / d_total;
    last_tsc = now;
    last_total = total;

    UINT64 vmrun_avg_cyc = (vmrun_cycles_count == 0) ? 0
                         : vmrun_cycles_sum / vmrun_cycles_count;
    UINT64 vmrun_avg_ns = (tsc_per_us == 0) ? 0
                        : (vmrun_avg_cyc * 1000) / tsc_per_us;
    UINT64 sw_overhead_ns = (ns_per_exit > vmrun_avg_ns) ? (ns_per_exit - vmrun_avg_ns) : 0;
    vmrun_cycles_sum = 0;
    vmrun_cycles_count = 0;

    UINT64 io_avg_ns = 0, npf_avg_ns = 0;
    if (handle_count[VM_EXIT_IOIO & 15]) {
        UINT64 c = handle_cycles_sum[VM_EXIT_IOIO & 15] / handle_count[VM_EXIT_IOIO & 15];
        io_avg_ns = (tsc_per_us == 0) ? 0 : (c * 1000) / tsc_per_us;
    }
    if (handle_count[VM_EXIT_NPF & 15]) {
        UINT64 c = handle_cycles_sum[VM_EXIT_NPF & 15] / handle_count[VM_EXIT_NPF & 15];
        npf_avg_ns = (tsc_per_us == 0) ? 0 : (c * 1000) / tsc_per_us;
    }

    {   /* Wheel side of the same window: INTR exits are preempt signals, and the
         * preempt deadline is the wheel's next deadline. */
        static UINT64 last_ticks, last_fires;
        UINT64 d_ticks = g_timer_wheel_ticks - last_ticks;
        UINT64 d_fires = g_timer_fires - last_fires;
        last_ticks = g_timer_wheel_ticks; last_fires = g_timer_fires;
        serial_print("[PERF:wheel] ticks=");   serial_print_dec((UINT32)d_ticks);
        serial_print(" fires=");               serial_print_dec((UINT32)d_fires);
        serial_print(" last_rearm_ns=");       serial_print_dec((UINT32)g_timer_min_delta_ns);
        serial_print(" by_entry=");            serial_print_dec((UINT32)g_timer_min_idx);
        serial_print(" its_period_us=");       serial_print_dec((UINT32)g_timer_min_interval_us);
        serial_print("\n");
    }
    serial_print("[PERF:");
    serial_print(tag ? tag : "?");
    serial_print("] dt_ms=");            serial_print_dec((UINT32)(dt_us / 1000));
    serial_print(" ns/exit=");           serial_print_dec((UINT32)ns_per_exit);
    serial_print(" vmrun_ns=");          serial_print_dec((UINT32)vmrun_avg_ns);
    serial_print(" sw_ns=");             serial_print_dec((UINT32)sw_overhead_ns);
    serial_print(" io_handle_ns=");      serial_print_dec((UINT32)io_avg_ns);
    serial_print(" npf_handle_ns=");     serial_print_dec((UINT32)npf_avg_ns);
    serial_print(" total=");             serial_print_dec((UINT32)total);
    serial_print(" IOIO=");              serial_print_dec((UINT32)exit_hist[VM_EXIT_IOIO & 15]);
    serial_print(" NPF=");               serial_print_dec((UINT32)exit_hist[VM_EXIT_NPF & 15]);
    serial_print(" (W=");                serial_print_dec((UINT32)npf_hist[0]);
    serial_print(" R=");                 serial_print_dec((UINT32)npf_hist[1]);
    serial_print(") INTR=");             serial_print_dec((UINT32)exit_hist[VM_EXIT_INTR & 15]);
    serial_print(" HLT=");               serial_print_dec((UINT32)exit_hist[VM_EXIT_HLT & 15]);
    serial_print(" ioio[3C8/9]=");       serial_print_dec((UINT32)ioio_bucket[1]);
    serial_print(" [3CX]=");             serial_print_dec((UINT32)ioio_bucket[2]);
    serial_print(" [3DX]=");             serial_print_dec((UINT32)ioio_bucket[3]);
    serial_print(" [22X]=");             serial_print_dec((UINT32)ioio_bucket[4]);
    serial_print(" [4X]=");              serial_print_dec((UINT32)ioio_bucket[5]);
    serial_print(" [6X]=");              serial_print_dec((UINT32)ioio_bucket[6]);
    serial_print(" [other]=");           serial_print_dec((UINT32)ioio_bucket[7]);

    /* Per-port io_handle averages: only print buckets with samples */
    const char *bnames[8] = {"oth0","DAC","3CX","3DX","22X","4X","6X","other"};
    for (int i = 0; i < 8; i++) {
        if (io_handle_by_port_cnt[i] == 0) continue;
        UINT64 avg = io_handle_by_port_sum[i] / io_handle_by_port_cnt[i];
        UINT64 ns  = (tsc_per_us == 0) ? 0 : (avg * 1000) / tsc_per_us;
        serial_print(" io_");
        serial_print(bnames[i]);
        serial_print("=");
        serial_print_dec((UINT32)ns);
    }
    for (int i = 0; i < 8; i++) {
        io_handle_by_port_sum[i] = 0;
        io_handle_by_port_cnt[i] = 0;
    }

    serial_print("\n");
}

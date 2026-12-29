#include <assert.h>
#include <vars.h>

extern void flag_via_t1_irq(int i);
extern void set_next_timer_id(uint8 timer);

static int cpu_irq_mask;
static int delivered_irq;
static unsigned cops_resets;

int is_vector_available(int level)
{
    return level > cpu_irq_mask || level == 7;
}

void reg68k_external_autovector(int level)
{
    if (is_vector_available(level))
        delivered_irq = level;
}

void cops_reset(void) { ++cops_resets; }

// These peripherals are disconnected in the test fixture.
void ProfileLoop(ProFileType *profile, int event) { abort(); }
void ProfileReset(ProFileType *profile) { abort(); }
XTIMER etherbox_next_event(EtherBoxType *etherbox) { abort(); }
void floppy_go6504(void) { abort(); }
void sound_play(uint16 frequency) { abort(); }
void sound_off(void) { abort(); }
uint8 via1_ira(uint8 reg) { abort(); }
void via1_ora(uint8 data, uint8 reg) { abort(); }

static void reset_fixture(void)
{
    memset(via, 0, sizeof(via));
    for (int i = 1; i <= 2; ++i)
    {
        via[i].t1_e = via[i].t2_e = via[i].sr_e = -1;
        via[i].via[IER] = VIA_IRQ_BIT_SET_CLR_ANY;
    }
    via[1].active = 1;
    via[1].irqnum = 2;
    cpu68k_clocks = 1000;
    virq_start = cops_event = tenth_sec_cycles = fdir_timer = z8530_event = -1;
    set_next_timer_id(0);
    cpu_irq_mask = delivered_irq = 0;
    cops_resets = 0;
    floppy_FDIR = 0;
}

static void test_masked_deadline(XTIMER *timer, uint8 source)
{
    reset_fixture();
    const XTIMER deadline = cpu68k_clocks + VIACLK_TO_CPUCLK(20);
    *timer = deadline;
    via[1].via[T1LL] = 20;
    via[1].via[ACR] = 2 << 2; // Shift input at the system clock rate.
    via[1].via[IER] |= source;
    cpu_irq_mask = via[1].irqnum;

    get_next_timer_event();
    assert(*timer == deadline);
    assert(cpu68k_clocks_stop == deadline);
    assert((via[1].via[IFR] & source) == 0);
    assert(delivered_irq == 0);

    cpu68k_clocks = deadline;
    set_next_timer_id(0);
    get_next_timer_event();
    assert(via[1].via[IFR] & source);
    assert(delivered_irq == 0);
}

static void test_irq_summary_bit(void)
{
    reset_fixture();
    via[1].via[IER] |= VIA_IRQ_BIT_T1;
    via[1].via[IFR] = VIA_IRQ_BIT_SET_CLR_ANY | VIA_IRQ_BIT_CA1;

    get_next_timer_event();
    assert(delivered_irq == 0);
    assert(via[1].via[IFR] & VIA_IRQ_BIT_CA1);

    via[1].via[IFR] |= VIA_IRQ_BIT_T1;
    get_next_timer_event();
    assert(delivered_irq == via[1].irqnum);
}

static void test_t1_free_run(void)
{
    reset_fixture();
    via[1].via[ACR] = 0x40;
    const uint16 latch = 0x012c;
    lisa_wb_Oxdc00_cops_via1(VIA1BASE + T1LL1, latch & 0xff);
    lisa_wb_Oxdc00_cops_via1(VIA1BASE + T1CH1, latch >> 8);
    const XTIMER first_deadline = via[1].t1_e;
    const XTIMER period = VIACLK_TO_CPUCLK(latch + 2);
    assert(first_deadline > cpu68k_clocks);

    cpu68k_clocks = first_deadline + 4; // CPU stopped after the deadline.
    flag_via_t1_irq(1);
    assert(via[1].t1_e == first_deadline + period);
    assert(via[1].t1_set_cpuclk == first_deadline);
    assert(via[1].via[T1CL] == (latch & 0xff));
    assert(via[1].via[T1CH] == (latch >> 8));

    cpu68k_clocks = first_deadline + period + 8;
    flag_via_t1_irq(1);
    assert(via[1].t1_e == first_deadline + 2 * period);
    assert(via[1].t1_fired == 2);
}

static void test_via1_port_b(void)
{
    reset_fixture();
    floppy_FDIR = 1; // PB4 is a live input even though the latch holds zero there.
    const uint32 port = VIA1BASE + ORB1;
    const uint32 direction = VIA1BASE + DDRB1;

    lisa_wb_Oxdc00_cops_via1(port, 0x05);      // Latch PB0 and PB2 while the pins are inputs.
    lisa_wb_Oxdc00_cops_via1(direction, 0x01); // Drive PB0 high when made an output.
    assert(cops_resets == 0);
    uint8 value = lisa_rb_Oxdc00_cops_via1(port);
    assert((value & 0x11) == 0x11);

    lisa_wb_Oxdc00_cops_via1(direction, 0x07); // Drive PB2 from the same latch.
    value = lisa_rb_Oxdc00_cops_via1(port);
    assert((value & 0x17) == 0x15);           // PB1 is low and PB4 is still an input.

    lisa_wb_Oxdc00_cops_via1(port, value ^ 0x02); // Read-modify-write volume.
    assert(cops_resets == 0);
    assert((lisa_rb_Oxdc00_cops_via1(port) & 0x07) == 0x07);
}

int main(void)
{
    test_masked_deadline(&via[1].t1_e, VIA_IRQ_BIT_T1);
    test_masked_deadline(&via[1].t2_e, VIA_IRQ_BIT_T2);
    test_masked_deadline(&via[1].sr_e, VIA_IRQ_BIT_SR);
    test_irq_summary_bit();
    test_t1_free_run();
    test_via1_port_b();
    puts("VIA regression tests passed");
    return 0;
}

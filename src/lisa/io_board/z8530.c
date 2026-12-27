/**************************************************************************************\
*                                                                                      *
*              The Lisa Emulator Project  V1.2.7      DEV 2007.12.04                   *
*                             http://lisaem.sunder.net                                 *
*                                                                                      *
*                  Copyright (C) 1998, 2020 Ray A. Arachelian                          *
*                                All Rights Reserved                                   *
*                                                                                      *
*           This program is free software; you can redistribute it and/or              *
*           modify it under the terms of the GNU General Public License                *
*           as published by the Free Software Foundation; either version 2             *
*           of the License, or (at your option) any later version.                     *
*                                                                                      *
*           This program is distributed in the hope that it will be useful,            *
*           but WITHOUT ANY WARRANTY; without even the implied warranty of             *
*           MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the              *
*           GNU General Public License for more details.                               *
*                                                                                      *
*           You should have received a copy of the GNU General Public License          *
*           along with this program;  if not, write to the Free Software               *
*           Foundation, Inc., 59 Temple Place #330, Boston, MA 02111-1307, USA.        *
*                                                                                      *
*                   or visit: http://www.gnu.org/licenses/gpl.html                     *
*                                                                                      *
*                                                                                      *
*                                                                                      *
*                          Z8530 SCC Functions for                                     *
*                            Lisa serial ports                                         *
\**************************************************************************************/

/*--------------------------------------------------------------------------------------
 * only basic functionality exists here because this is a very complex chip.
 *
 * Only async serial is used, most things are virtualized and won't necessarily behave
 * as a real serial port.  Sync-serial, SDLC options, ESCC support, not enabled.
 * 
 *--------------------------------------------------------------------------------------
 * NOTES:
 *
 * WR2, WR9 are identical on both port A and port B.
 * port=0 is serial port B, port=1 is serial port A/
 *
 * RR8=receive buffer, RR0,1,10,15=status, 12,13=baud rate generator
 * RR3 is always 0 in CHB/port=0, so only valid in channel A/port=1
 *
 * The simplified "receive" flow is:
 * Byte arrives -> it gets added to the "receive" FIFO queue 
 * -> scc_r[port].s.rr0.r.rx_char_available (aka RCA RR0 bit 0) bit gets set and /INT is asserted 
 * -> 68000 takes interrupt, reads vector to identify source 
 * -> Lisa reads the byte from RR8 (this removes it from the queue)
 * -> we clear bit scc_r[port].s.rr0.r.rx_char_available (aka RCA RR0 bit 0) 
 *    to indicate to the Lisa that there are no more bytes to consume at this point
 * -> Lisa issues Reset Highest IUS to re-arm the interrupt chain 
 * -> Ready for the next byte. 
 * 
 * So we offer to the Lisa 1 byte per IRQ, 
 * by clearing (setting to 0) scc_r[0].s.rr0.r.rx_char_available, once Lisa reads the byte from RR8.
 * A more sophisticated implementation would allow multiple bytes to be queued 
 * and read by the Lisa in one interrupt.
 * 
 * The SCC registers can be accessed in two ways. Example:
 * - scc_r[1].s.rr3.r.ch_a_rx_irq_pending can be used to manipulate just bit ch_a_rx_irq_pending (the 6th bit)
 * - scc_r[1].r[3] can be used to read/write the entire register.
 * This makes the code completely unreadable.
 *-------------------------------------------------------------------------------------*/

#include <vars.h>
#include <z8530_structs.h>

#ifndef __MSVCRT__
#include <sys/socket.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/poll.h>
#include <netinet/in.h>

#ifndef sun
#include <err.h>
#endif

#endif

#include <unistd.h>

sccfunc_t scc_fn[2];

static int scc_fifos_allocated = 0;

uint8 scc_bits_per_char_mask[2];

// FIFO queues for reading and writing data from/to the serial ports.
FLIFLO_QUEUE_t SCC_READ[2], SCC_WRITE[2]; // if changing this also change the extern in z8530-terminal.cpp!

// The SCC registers for reading and writing data from/to the serial ports.
scc_r_t scc_r[2]; // 0 is port B, 1 is port A
scc_w_t scc_w[2]; // 0 is port B, 1 is port A

int xoffflag[2];

int scc_interrupts_enabled = 0;

int irq_on_next_rx_char[2];

#define IMSK (reg68k_sr.sr_struct.i0 | (reg68k_sr.sr_struct.i1 << 1) | (reg68k_sr.sr_struct.i2 << 2))

// The throttling below was needed to work around a bug in the SCC code,
// where the Lisa software (e.g. a Terminal app) often hung when receiving a large amount of data from the host.
// The bug has been fixed, and throttling is no longer needed. It is left, for now, until more testing is done.
// It was set to 10000000 cpu cycles, now it's set to just 100.
// The throttling has two steps for each byte received on port B:
// 1) we wait for the Lisa to "consume" each received byte on port B, and
// 2) once the Lisa has consumed a byte, we also wait SCC_MIN_CYCLES_BETWEEN_READS number of clocks before reading the next byte from the sender.
// Note: We don't throttle receiving data on port A (port 1).
static uint8 waiting_for_lisa_to_read_port_b = 0;        // Set to 1 when we have received a byte on port B and are waiting for the Lisa to read it. Cleared when the Lisa reads the byte.
static XTIMER port_b_last_lisa_read_clock_timestamp = 0; // The cpu68k_clocks at the time when Lisa consumed a byte.
// Longer delays improve the reliability of receiving data, but make the transfer slower.  
// 5MHz/100 = throttle speed of at-most 50k bytes being read per second.
#define SCC_MIN_CYCLES_BETWEEN_READS 100

int total_scc_received_chars = 0; // Total number of characters received from the SCC ports since the emulator started.

#define RR3_IP_B_STAT 0x01 // Ext/status int pending, chan B
#define RR3_IP_B_TX 0x02   // Transmit int pending, chan B
#define RR3_IP_B_RX 0x04   // Receive int pending, chan B

#define RR3_IP_A_STAT 0x08 // Ditto for channel A
#define RR3_IP_A_TX 0x10
#define RR3_IP_A_RX 0x20

// ---------------------------------------------------------------------------
// Pending interrupts: one state per SOURCE and port (0 = B, 1 = A), as on
// the real Z8530.
//
//  * transmit (scc_tx_ip): latched.  Writing a data byte clears it and
//    marks the port busy; when the byte has gone (z8530_tx_done, after
//    Z8530_XMIT_DELAY cycles) it is set -- "transmit buffer empty".  WR0
//    command 5 (Reset Tx Int Pending) clears it.
//  * external/status (scc_ext_ip): latched.  Nothing sets it yet: changes of
//    DCD, CTS and so on are not reported.  (A WR14 write is not such a
//    change.)  WR0 command 2 (Reset Ext/Status Interrupts) clears it.
//  * receive: not stored -- pending whenever received bytes are waiting
//    (scc_rx_ip), so it cannot be lost and comes back by itself.  In WR1
//    mode 1 (first character only) it also has to be armed.
//
// A source interrupts only while its enable bit in its port's WR1 is on
// (and WR9 MIE).  The Lisa OS driver sets WR1 to 0 to keep its own port's
// interrupts out of its critical sections, and relies on that.  A source
// that is pending while disabled stays pending and interrupts once it is
// enabled again.  WR0 command 7 (Reset Highest IUS) does not clear pending
// sources, as on the real chip.  RR3 and the RR2 status are computed from
// these states.
// ---------------------------------------------------------------------------
static uint8 scc_tx_ip[2];   // transmit buffer empty, latched
static uint8 scc_tx_busy[2]; // a byte was written; scc_tx_ip follows at z8530_tx_done
static uint8 scc_ext_ip[2];  // external/status, latched

// The old event macros, kept for their callers: transmit and ext/status
// set their latch.  Receive needs no macro: its pending state is computed
// from the receive buffer (scc_rx_ip).
#define TX_BUFF_EMPTY(port) \
  {                         \
    scc_tx_ip[(port)] = 1;  \
  }
#define EXT_STATUS_CHANGE(port) \
  {                             \
    scc_ext_ip[(port)] = 1;     \
  }

// wrapper around fliflo_buff_has_data when software handshaking is enabled
#define HAS_DATA(port) ((xonenabled[port] && xoffflag[port]) ? 0 : fliflo_buff_has_data(&SCC_READ[port]))

// Protos for link to host devices - or emulation of ports

int get_scc_pending_irq(void);
void send_break(unsigned int port);
void set_dtr(unsigned int port, uint8 value);
void set_rts(unsigned int port, uint8 value);
void set_dtr_loopbackplug(unsigned int port, uint8 value);
void set_rts_loopbackplug(unsigned int port, uint8 value);
int get_dcd(unsigned int port);
int get_cts(unsigned int port);
int get_break(unsigned int port);
void signal_parity_error(unsigned int port);
void signal_crc_error(unsigned int port);
void set_even_parity(unsigned int port);
void set_odd_parity(unsigned int port);
void set_no_parity(unsigned int port);
void set_bits_per_char(unsigned int port, uint8 bitsperchar);
void set_stop_bits(unsigned int port, uint8 stopbits);
void write_serial_port(unsigned int port, char data);
void scc_hardware_reset_port(unsigned int port);
void scc_channel_reset_port(unsigned int port);
void initialize_scc(int actual);
void lisa_wb_Oxd200_sccz8530(uint32 address, uint8 data);
uint8 lisa_rb_Oxd200_sccz8530(uint32 address);
void dump_scc(void);

void write_serial_port_nothing(unsigned int port, char data);
void write_serial_port_loopbackplug(unsigned int port, char data);
void write_serial_port_localport(unsigned int port, char data);
#ifndef __MSVCRT__
void write_serial_port_pipe(unsigned int port, char data);
#endif
void write_serial_port_imagewriter(unsigned int port, char data);

uint32 get_baud_rate(unsigned int port);
void set_baud_rate(int port, uint32 baud);

// TelnetD works on every platform (Winsock on Windows).
extern void write_serial_port_telnetd(unsigned int port, char c);
extern int poll_telnet_serial_read(int portnum);
extern void check_telnet_connection(int portnum);

//::TODO:: find a way to implement a windows version of pty/tty
#ifndef __MSVCRT__

extern int read_serial_port_shell(unsigned int port);
extern void write_serial_port_shell(unsigned int port, char c);

extern int read_serial_port_pty(unsigned int port);
extern void write_serial_port_pty(unsigned int port, char c);
extern void set_dtr_pty(unsigned int port, uint8 value);

extern int read_serial_port_tty(unsigned int port);
extern void write_serial_port_tty(unsigned int port, char c);
extern void set_port_baud_tty(int port, uint32 baud);


#else
// temp disable for windows until we flesh these guys out
int read_serial_port_shell(unsigned int port) { return 0; }
int read_serial_port_pty(unsigned int port) { return 0; }
extern int read_serial_port_tty(unsigned int port);
#endif

// void write_serial_port_terminal(int port, uint8 data); //(jamesdenton) type mismatch between uint8 and char; need to address this
void write_serial_port_terminal(unsigned int port, char data);

static inline void on_read_irq_handle(int port);

/*
 * There's a clever way to reverse all the bits in an 8-bit word
 * W = abcdefgh;
 * W = (W & 0xf0)>>4 | (W & 0x0f)<<4  = efghabcd
 * W = (W & 0xcc)>>2 | (W & 0x33)<<2  = ghefcdab
 * W = (W & 0xaa)>>1 | (W & 0x55)<<1  = hgfedcba
 */

static inline uint8 reversebit(uint8 c)
{
  c = (c & 0xf0) >> 4 | (c & 0x0f) << 4;
  c = (c & 0xcc) >> 2 | (c & 0x33) << 2;
  c = (c & 0xaa) >> 1 | (c & 0x55) << 1;
  return c;
}

int verifybaud(int baud)
{
  switch (baud)
  {
  case 50:
    break;
  case 75:
    break;
  case 110:
    break;
  case 134:
    break;
  case 150:
    break;
  case 200:
    break;
  case 300:
    break;
  case 600:
    break;
  case 1200:
    break;
  case 1800:
    break;
    //       case 2000:   break;
  case 2400:
    break;
    //       case 3600:   break;
  case 4800:
    break;
  case 9600:
    break;
  case 19200:
    break;
  case 38400:
    break;
  case 57600:
    break;
    //       case 76800:  break;
  case 115200:
    break;
  default:
    baud = 0;
  }
  return baud;
}

void scc_hardware_reset_port(unsigned int port)
{
  register uint8 d;

  d = scc_r[port].r[0];
  scc_r[port].r[0] = ((d & (8 | 16 | 32 | 128)) | 64 | 4);
  d = scc_r[port].r[1];
  scc_r[port].r[1] = ((d & 1) | 2 | 4);
  d = scc_r[port].r[10];
  scc_r[port].r[10] = d & 64;

  scc_r[port].r[3] = 0;
  scc_w[port].w[0] = 0;
  scc_w[port].w[10] = 0;

  d = scc_w[port].w[1];
  scc_w[port].w[1] = d & (4 | 32);

  scc_w[port].w[11] = 16;
  scc_w[port].w[15] = 255 - 7;

  // wr2 is itself.
  // wr6 is itself
  // wr7 is itself
  // wr12 is itself
  // wr13 is itself

  d = scc_w[port].w[3];
  scc_w[port].w[3] = d & 254;
  d = scc_w[port].w[4];
  scc_w[port].w[4] = d | 4;
  d = scc_w[port].w[5];
  scc_w[port].w[5] = d & (64 | 32 | 1);
  d = scc_w[port].w[17];
  scc_w[port].w[17] = 32;
  d = scc_w[port].w[9];
  scc_w[port].w[9] = ((d & 3) | 128 | 64);

  d = scc_w[port].w[14];
  scc_w[port].w[14] = ((d & (128 | 64)) | (32 | 16));

  irq_on_next_rx_char[port] = 0;
  scc_tx_ip[port] = 0; // no pending interrupts after a reset
  scc_tx_busy[port] = 0;
  scc_ext_ip[port] = 0;

  scc_bits_per_char_mask[0] = 255;
  scc_bits_per_char_mask[1] = 255;
}

void scc_channel_reset_port(unsigned int port)
{
  register uint8 d;

  d = scc_r[port].r[0];
  scc_r[port].r[0] = ((d & (8 | 16 | 32 | 128)) | 64 | 4);
  d = scc_r[port].r[1];
  scc_r[port].r[1] = ((d & 1) | 2 | 4);
  d = scc_r[port].r[10];
  scc_r[port].r[10] = d & 64;

  scc_r[port].r[3] = 0;
  scc_w[port].w[0] = 0;

  // wr2=wr2
  // wr6=wr6
  // wr7=wr7
  // wr12=wr12
  // wr13=wr13

  d = scc_w[port].w[1];
  scc_w[port].w[1] = d & (4 | 32);
  d = scc_w[port].w[3];
  scc_w[port].w[3] = d & 254;
  d = scc_w[port].w[4];
  scc_w[port].w[4] = d | 4;
  d = scc_w[port].w[5];
  scc_w[port].w[5] = d & (64 | 32 | 1);

  d = scc_w[port].w[17];
  scc_w[port].w[17] = 32;

  d = scc_w[0].w[9];
  scc_w[port].w[9] = d & (255 - 32);
  d = scc_w[port].w[10];
  scc_w[port].w[10] = d & (64 | 32);
  d = scc_w[port].w[11];
  scc_w[port].w[11] = 16;

  d = scc_w[port].w[14];
  scc_w[port].w[14] = ((d & (128 | 64)) | (32 | 16));
  d = scc_w[port].w[15];
  scc_w[port].w[15] = 255 - 7;

  irq_on_next_rx_char[port] = 0;
  scc_tx_ip[port] = 0; // no pending interrupts after a reset
  scc_tx_busy[port] = 0;
  scc_ext_ip[port] = 0;
  scc_bits_per_char_mask[0] = 255;
  scc_bits_per_char_mask[1] = 255;
}

// extern void write_serial_port_terminal(int port, uint8 data); //(jamesdenton) type mismatch between uint8 and char; need to address this
extern void write_serial_port_terminal(unsigned int port, char data);

void read_port_if_ready_nothing(unsigned int port)
{
  (void)(port);
  return;
}

// called by the wx terminal; nothing to do: receive pending is computed
// from the receive buffer (scc_rx_ip)
void rx_char_available(int port) { (void)port; }

void read_port_if_ready_shell(unsigned int port)
{
  if (fliflo_buff_is_full(&SCC_READ[port]))
    return;
  if (port == 0 && waiting_for_lisa_to_read_port_b)
    return;
  if (port == 0 && (cpu68k_clocks - port_b_last_lisa_read_clock_timestamp < SCC_MIN_CYCLES_BETWEEN_READS))
    return;
  int data = read_serial_port_shell(port);
  if (data >= 0)
  {
    if (port == 0)
    {
      waiting_for_lisa_to_read_port_b = 1;
    }
    // ALERT_LOG(0,"---vvv---------------------------------------------------------------------------------------------------------------");
    // fliflo_dump(stderr,&SCC_READ[0],"BEFORE get from queue");
    fliflo_buff_add(&SCC_READ[port], (uint8)(data)&scc_bits_per_char_mask[port]);
    DEBUG_LOG(0, "Received 0x%02x (%d) %c from scc port:%d (mask:%02x) serial_b fliflo size is:%d",
              (uint8)(data), data,
              ((data > 31) ? ((uint8)(data)) : '.'),
              port, scc_bits_per_char_mask[0],
              fliflo_buff_size(&SCC_READ[0]));
    // fliflo_dump(stderr,&SCC_READ[0],"AFTER buff_add to queue");
    // ALERT_LOG(0,"----^^^-------------------------------------------------------------------------------------------------------------");
  }
}

#ifndef __MSVCRT__

static int poll_serial_port_pipe_byte(unsigned int port)
{
  FILE *f = port ? scc_a_port_F : scc_b_port_F;
  struct pollfd pfd;
  unsigned char data;
  int fd;
  ssize_t n;

  if (!f)
    return -1;

  fd = fileno(f);
  if (fd < 0)
    return -1;

  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;

  if (poll(&pfd, 1, 0) <= 0)
    return -1;

  if (!(pfd.revents & (POLLIN | POLLHUP)))
    return -1;

  n = read(fd, &data, 1);

  if (n == 1)
    return (int)data;

  return -1;
}


void read_port_if_ready_pipe(unsigned int port)
{
  int data;

  if (fliflo_buff_is_full(&SCC_READ[port]))
    return;

  if (port == 0 && waiting_for_lisa_to_read_port_b)
    return;

  if (port == 0 &&
      (cpu68k_clocks - port_b_last_lisa_read_clock_timestamp <
       SCC_MIN_CYCLES_BETWEEN_READS))
    return;

  data = poll_serial_port_pipe_byte(port);

  if (data < 0)
    return;

  if (port == 0)
    waiting_for_lisa_to_read_port_b = 1;

  fliflo_buff_add(&SCC_READ[port],
                  (uint8)data & scc_bits_per_char_mask[port]);

  DEBUG_LOG(0,
            "Received 0x%02x (%d) from pipe on scc port:%d",
            (uint8)data, data, port);
}

#endif


void read_port_if_ready_pty(unsigned int port)
{
  if (fliflo_buff_is_full(&SCC_READ[port]))
    return;
  if (port == 0 && waiting_for_lisa_to_read_port_b)
    return;
  if (port == 0 && (cpu68k_clocks - port_b_last_lisa_read_clock_timestamp < SCC_MIN_CYCLES_BETWEEN_READS))
    return;
  int data = read_serial_port_pty(port);
  if (data >= 0)
  {
    if (port == 0)
    {
      waiting_for_lisa_to_read_port_b = 1;
    }
    // ALERT_LOG(0,"---vvv---------------------------------------------------------------------------------------------------------------");
    // fliflo_dump(stderr,&SCC_READ[0],"BEFORE get from queue");
    fliflo_buff_add(&SCC_READ[port], (uint8)(data)&scc_bits_per_char_mask[port]);
    rx_char_available(port);
    ALERT_LOG(0, "Received %c (%d) on scc port:%d (mask:%02x) ; new fliflo size is:%d",
              data, data,
              port, scc_bits_per_char_mask[0],
              fliflo_buff_size(&SCC_READ[0]));
    // fliflo_dump(stderr,&SCC_READ[0],"AFTER buff_add to queue");
    // ALERT_LOG(0,"----^^^-------------------------------------------------------------------------------------------------------------");
  }
}

void read_port_if_ready_terminal(unsigned int port)
{
  if (fliflo_buff_is_full(&SCC_READ[port]))
    return;
  if (port == 0 && waiting_for_lisa_to_read_port_b)
    return;
  if (port == 0 && (cpu68k_clocks - port_b_last_lisa_read_clock_timestamp < SCC_MIN_CYCLES_BETWEEN_READS))
    return;
  // data already in the buffer raises receive pending by itself (scc_rx_ip)
}

void read_port_if_ready_tty(unsigned int port)
{
  if (fliflo_buff_is_full(&SCC_READ[port]))
    return;
  if (port == 0 && waiting_for_lisa_to_read_port_b)
    return;
  if (port == 0 && (cpu68k_clocks - port_b_last_lisa_read_clock_timestamp < SCC_MIN_CYCLES_BETWEEN_READS))
    return;
  int data = read_serial_port_tty(port);
  if (data >= 0)
  {
    if (port == 0)
    {
      waiting_for_lisa_to_read_port_b = 1;
    }
    fliflo_buff_add(&SCC_READ[port], (uint8)(data)&scc_bits_per_char_mask[port]);
    ALERT_LOG(0, "Received 0x%02x (%d) %c from scc port:%d (mask:%02x) serial_b fliflo size is:%d",
              (uint8)(data), data,
              ((data > 31) ? ((uint8)(data)) : '.'),
              port, scc_bits_per_char_mask[0],
              fliflo_buff_size(&SCC_READ[0]));
    ALERT_LOG(0, "----^^^-------------------------------------------------------------------------------------------------------------");
  }
}

void read_port_if_ready_telnetd(unsigned int port)
{
  if (fliflo_buff_is_full(&SCC_READ[port]) || (port == 0 && waiting_for_lisa_to_read_port_b))
  {
    check_telnet_connection(port); // no room for data, but a client may have come or gone
    return;
  }
  if (port == 0 && (cpu68k_clocks - port_b_last_lisa_read_clock_timestamp < SCC_MIN_CYCLES_BETWEEN_READS))
    return;
  // int, not char: a 0xff data byte read into a char equals -1 ("no data")
  // and was dropped.  Anything below 0 (-1 no data, -2 break) is not data.
  int data = poll_telnet_serial_read(port);
  if (data >= 0)
  {
    if (port == 0)
    {
      waiting_for_lisa_to_read_port_b = 1;
    }
    fliflo_buff_add(&SCC_READ[port], (uint8)(data)&scc_bits_per_char_mask[port]);
    DEBUG_LOG(0, "Received %02x %c from scc port:%d (mask:%02x) serial fliflo size is:%d",
              (uint8)(data),
              ((data > 31) ? ((uint8)(data)) : '.'),
              port, scc_bits_per_char_mask[port],
              fliflo_buff_size(&SCC_READ[port]));
    // fliflo_dump(stderr,&SCC_READ[0],"added to queue");
    // ALERT_LOG(0,"-----------------------------------------------");
  }
}

// can't allow actual scc connection to a live device such as pty which might send output
// as that will cause BOOT ROM error 56 for the I/O card as input comes in, so we need to
// do it twice. (Not necessary for to ROMless boot though)
void initialize_scc(int actual)
{
  int i;

  if (!scc_fifos_allocated)
  {
    xoffflag[0] = 0;
    xoffflag[1] = 0;
    // xonenabled[0]=0; xonenabled[1]=0;

    DEBUG_LOG(0, "Allocating FIFO's");
    // TO DO: The serial receiving code in this file is written so that we "feed" 1 byte at a time to the Lisa software, and then wait for Lisa to "get it".
    // Hence this buffer is an overkill. The code could be simplified to use a single byte variable for each port. Same for sending.
    if (fliflo_buff_create(&SCC_READ[0], SCC_BUFFER_SIZE))
    {
      EXIT(404, 0, "Out of memory!");
    }
    if (fliflo_buff_create(&SCC_WRITE[0], SCC_BUFFER_SIZE))
    {
      EXIT(405, 0, "Out of memory!");
    }
    if (fliflo_buff_create(&SCC_READ[1], SCC_BUFFER_SIZE))
    {
      EXIT(406, 0, "Out of memory!");
    }
    if (fliflo_buff_create(&SCC_WRITE[1], SCC_BUFFER_SIZE))
    {
      EXIT(407, 0, "Out of memory!");
    }
    scc_fifos_allocated = 1;

    for (i = 0; i < 18; i++)
    {
      scc_w[0].w[i] = 0;
      scc_w[1].w[i] = 0;
      scc_r[0].r[i] = 0;
      scc_r[0].r[i] = 0;
    }

    waiting_for_lisa_to_read_port_b = 0;
    port_b_last_lisa_read_clock_timestamp = 0;
    total_scc_received_chars = 0;

    // set handlers to default methods
    scc_fn[0].set_dtr = set_dtr;                         //   void (*set_dtr)(unsigned int port, uint8 value);
    scc_fn[0].send_break = send_break;                   //   void (*send_break)(unsigned int port);
    scc_fn[0].set_rts = set_rts;                         //   void (*set_rts)(unsigned int port, uint8 value);
    scc_fn[0].get_dcd = get_dcd;                         //   int  (*get_dcd)(unsigned int port);
    scc_fn[0].get_cts = get_cts;                         //   int  (*get_cts)(unsigned int port);
    scc_fn[0].get_break = get_break;                     //   int  (*get_break)(unsigned int port);
    scc_fn[0].signal_parity_error = signal_parity_error; //   void (*signal_parity_error)(unsigned int port);
    scc_fn[0].signal_crc_error = signal_crc_error;       //   void (*signal_crc_error)(unsigned int port);
    scc_fn[0].set_even_parity = set_even_parity;         //   void (*set_even_parity)(unsigned int port);
    scc_fn[0].set_odd_parity = set_odd_parity;           //   void (*set_odd_parity)(unsigned int port);
    scc_fn[0].set_no_parity = set_no_parity;             //   void (*set_no_parity)(unsigned int port);
    scc_fn[0].set_bits_per_char = set_bits_per_char;     //   void (*set_bits_per_char)(unsigned int port, uint8 bitsperchar);
    scc_fn[0].set_stop_bits = set_stop_bits;             //   void (*set_stop_bits)(unsigned int port,uint8 stopbits);
    scc_fn[0].read_port_if_ready = read_port_if_ready_nothing;
    scc_fn[0].write_serial_port = write_serial_port;             //   void (*write_serial_port)(unsigned int port, char data);
    scc_fn[0].scc_hardware_reset_port = scc_hardware_reset_port; //   void (*scc_hardware_reset_port)(unsigned int port);
    scc_fn[0].scc_channel_reset_port = scc_channel_reset_port;   //   void (*scc_channel_reset_port)(unsigned int port);
    scc_fn[0].set_baud_rate = set_baud_rate;

    scc_fn[1].send_break = send_break;
    scc_fn[1].set_dtr = set_dtr;
    scc_fn[1].set_rts = set_rts;
    scc_fn[1].get_dcd = get_dcd;
    scc_fn[1].get_cts = get_cts;
    scc_fn[1].get_break = get_break;
    scc_fn[1].signal_parity_error = signal_parity_error;
    scc_fn[1].signal_crc_error = signal_crc_error;
    scc_fn[1].set_even_parity = set_even_parity;
    scc_fn[1].set_odd_parity = set_odd_parity;
    scc_fn[1].set_no_parity = set_no_parity;
    scc_fn[1].set_bits_per_char = set_bits_per_char;
    scc_fn[1].set_stop_bits = set_stop_bits;
    scc_fn[1].read_port_if_ready = read_port_if_ready_nothing;
    scc_fn[1].write_serial_port = write_serial_port;
    scc_fn[1].scc_hardware_reset_port = scc_hardware_reset_port;
    scc_fn[1].scc_channel_reset_port = scc_channel_reset_port;
    scc_fn[1].set_baud_rate = set_baud_rate;

    scc_fn[0].scc_hardware_reset_port(0);
    scc_fn[1].scc_hardware_reset_port(1);

    irq_on_next_rx_char[0] = 0;
    irq_on_next_rx_char[1] = 0;
    scc_interrupts_enabled = 0;
    scc_bits_per_char_mask[0] = 255;
    scc_bits_per_char_mask[1] = 255;
  }

  int port, portkind[2];
  portkind[1] = actual ? serial_a : SCC_NOTHING;
  portkind[0] = actual ? serial_b : SCC_NOTHING;

  ALERT_LOG(0, "actual: %d", actual);
  ALERT_LOG(0, "serial a: %d", portkind[1]);
  ALERT_LOG(0, "serial b: %d", portkind[0]);

  for (port = 0; port < 2; port++)
    switch (portkind[port])
    {
    case SCC_LOCALPORT:
      scc_fn[port].write_serial_port = write_serial_port_localport;
      break;
    case SCC_IMAGEWRITER_PS:
    case SCC_IMAGEWRITER_PCL:
    case SCC_IMAGEWRITER:
      scc_fn[port].write_serial_port = write_serial_port_imagewriter;
      break;
    case SCC_LOOPBACKPLUG:
      scc_fn[port].write_serial_port = write_serial_port_loopbackplug;
      scc_fn[port].set_dtr = set_dtr_loopbackplug;
      scc_fn[port].set_rts = set_rts_loopbackplug;
      break;
    case SCC_TELNETD:
      scc_fn[port].write_serial_port = write_serial_port_telnetd;
      scc_fn[port].read_port_if_ready = read_port_if_ready_telnetd;
      break;

#ifndef __MSVCRT__
    case SCC_PIPE:
      scc_fn[port].write_serial_port = write_serial_port_pipe;
      scc_fn[port].read_port_if_ready = read_port_if_ready_pipe;
      break;

    case SCC_SHELL:
      scc_fn[port].write_serial_port = write_serial_port_shell;
      scc_fn[port].read_port_if_ready = read_port_if_ready_shell;
      break;

    case SCC_PTY:
      scc_fn[port].write_serial_port = write_serial_port_pty;
      scc_fn[port].read_port_if_ready = read_port_if_ready_pty;
      scc_fn[port].set_dtr = set_dtr_pty;
      break;

    case SCC_TTY:
      scc_fn[port].write_serial_port = write_serial_port_tty;
      scc_fn[port].read_port_if_ready = read_port_if_ready_tty;
      scc_fn[port].set_baud_rate = set_port_baud_tty;

      break;
#else
    // fallthrough to default for unsupported on windows
#endif
    case SCC_TERMINAL:
      scc_fn[port].write_serial_port = write_serial_port_terminal;
      scc_fn[port].read_port_if_ready = read_port_if_ready_terminal;
      break;

    default: // fallthrough, includes SCC_NOTHING.
      // ALERT_LOG(0,"Not sure what to connect to this port");
      scc_fn[port].write_serial_port = write_serial_port_nothing;
      scc_fn[port].read_port_if_ready = read_port_if_ready_nothing;
      break;
    }

  DEBUG_LOG(0, "r %p %p w %p %p", SCC_READ[0].buffer, &SCC_READ[1].buffer, SCC_WRITE[0].buffer, SCC_WRITE[1].buffer);
}

// No longer invoked (from irq.c) because it does nothing useful.
void scc_control_loop_unused(void)
{
  // If IRQ's are pending, this must be set before the IRQ gets issued.
  // after the IRQ is issued, they must be cleared?
  // if ( !port) scc_r[port].r[3]=0;
  // IRQ pending.  These must be set by loop IRQ routine!
  scc_running = 1;
  if (HAS_DATA(0) || HAS_DATA(1))
    scc_running = 2;
  if (fliflo_buff_is_full(&SCC_READ[0]) || fliflo_buff_is_full(&SCC_READ[1]))
    scc_running = 3;

  DEBUG_LOG(0, "r %p %p w %p %p", SCC_READ[0].buffer, &SCC_READ[1].buffer, SCC_WRITE[0].buffer, SCC_WRITE[1].buffer);
  // need to insert code in here that allows other fn's to handle their respective devices - i.e. read from ports, and fill buffers, etc.
}

#ifdef DEBUG
void dump_scc(void)
{
  int i;

  if (!debug_log_enabled)
    return;
  if (!buglog)
    buglog = stdout;

  fprintf(buglog, "\n\nSRC: scc read b: ");
  for (i = 0; i < 16; i++)
    fprintf(buglog, "%d:%02x ", i, scc_r[0].r[i]);
  fprintf(buglog, "SCR: scc write b:");
  for (i = 0; i < 16; i++)
    fprintf(buglog, "%d:%02x ", i, scc_w[0].w[i]);
  fprintf(buglog, "\n");
  fprintf(buglog, "SRC: scc read a: ");
  for (i = 0; i < 16; i++)
    fprintf(buglog, "%d:%02x ", i, scc_r[1].r[i]);
  fprintf(buglog, "SRC: scc write a:");
  for (i = 0; i < 16; i++)
    fprintf(buglog, "%d:%02x ", i, scc_w[1].w[i]);
  fprintf(buglog, "\n");
  fprintf(buglog, "SRC: size of port b rx queue:%d, port a:%d\n", fliflo_buff_size(&SCC_READ[0]), fliflo_buff_size(&SCC_READ[1]));
  fprintf(buglog, "SRC: size of port b tx queue:%d, port a:%d\n", fliflo_buff_size(&SCC_WRITE[0]), fliflo_buff_size(&SCC_WRITE[1]));
  fprintf(buglog, "SRC: port b rx data available:%d , port a:%d\n", scc_r[0].s.rr0.r.rx_char_available, scc_r[1].s.rr0.r.rx_char_available);
  fprintf(buglog, "SRC: internalloopback port b:%d port a:%d\n", scc_w[0].s.wr14.r.localloopback, scc_w[1].s.wr14.r.localloopback);
  fprintf(buglog, "SRC: autoecho port b:%d port a:%d\n", scc_w[0].s.wr14.r.auto_echo, scc_w[1].s.wr14.r.auto_echo);

  DEBUG_LOG(0, "r %p %p w %p %p", SCC_READ[0].buffer, &SCC_READ[1].buffer, SCC_WRITE[0].buffer, SCC_WRITE[1].buffer);

  DEBUG_LOG(0, "RR0[%d] 0:rx_char_available:%d,  2:tx_buffer_empty:%d, 3:dcd:%d, 5:cts:%d, 7:break_abort:%d, 4:sync_hunt:%d, 6:tx_underrun_eom:%d, 1:zero_count:%d xonenabled:%d xoffflag:%d fliflo_hasdata:%d",
            0,
            scc_r[0].s.rr0.r.rx_char_available,
            scc_r[0].s.rr0.r.tx_buffer_empty,
            scc_r[0].s.rr0.r.dcd,
            scc_r[0].s.rr0.r.cts,
            scc_r[0].s.rr0.r.break_abort,
            scc_r[0].s.rr0.r.sync_hunt,
            scc_r[0].s.rr0.r.tx_underrun_eom,
            scc_r[0].s.rr0.r.zero_count,
            xonenabled[0], xoffflag[0], fliflo_buff_has_data(&SCC_READ[0]));

  DEBUG_LOG(0, "RR0[%d] 0:rx_char_available:%d,  2:tx_buffer_empty:%d, 3:dcd:%d, 5:cts:%d, 7:break_abort:%d, 4:sync_hunt:%d, 6:tx_underrun_eom:%d, 1:zero_count:%d  xonenabled:%d xoffflag:%d fliflo_hasdata:%d\n\n",
            1,
            scc_r[1].s.rr0.r.rx_char_available,
            scc_r[1].s.rr0.r.tx_buffer_empty,
            scc_r[1].s.rr0.r.dcd,
            scc_r[1].s.rr0.r.cts,
            scc_r[1].s.rr0.r.break_abort,
            scc_r[1].s.rr0.r.sync_hunt,
            scc_r[1].s.rr0.r.tx_underrun_eom,
            scc_r[1].s.rr0.r.zero_count,
            xonenabled[1], xoffflag[1], fliflo_buff_has_data(&SCC_READ[1]));
}
#else
void dump_scc(void) {}
#endif

// this calculates the baud rate, but it also sets it if the port connection supports the set_baud_rate method.
// so the name isn't what it seems.
uint32 get_baud_rate(unsigned int port)
{
  static uint32 baud = 0, lastbaud[2];
  uint32 tc = 0, Clock_Freq;

  // SERB port=0,  SERA Port=1

  // Clock_Freq=port ? 3686400:4000000;
  Clock_Freq = port ? 125000 : 115200;

  tc = scc_w[port].w[12] + ((scc_w[port].w[13] << 8));

  DEBUG_LOG(0, "Freq:%ld TimeConst:%d (%02x.%02x) for port:%d", Clock_Freq, tc, scc_w[port].w[13], scc_w[port].w[12], port);

  switch (scc_w[port].s.wr4.r.clockmultipliermode)
  // =INT(3686400/(2*(tc)*16+2))
  {
  case 0:
    baud = Clock_Freq / (tc * (1) + 2);
    DEBUG_LOG(0, "clock multiplier=1  baud-with-x1  %d baud withx1:%d", baud, Clock_Freq / (tc + 2));
    break;
  case 1:
    baud = Clock_Freq / (tc * (16) + 2);
    DEBUG_LOG(0, "clock multiplier=16 baud-with-x16 %d baud withx1:%d", baud, Clock_Freq / (tc + 2));
    break;
  case 2:
    baud = Clock_Freq / (tc * (32) + 2);
    DEBUG_LOG(0, "clock multiplier=32 baud-with-x32 %d baud withx1:%d", baud, Clock_Freq / (tc + 2));
    break;
  case 3:
    baud = Clock_Freq / (tc * (64) + 2);
    DEBUG_LOG(0, "clock multiplier=64 baud-with-x64 %d baud withx1:%d", baud, Clock_Freq / (tc + 2));
    break;
  } // Baud           =K/(2*(TC(port)+2))

  if (!scc_w[port].s.wr14.r.br_generator_enable || !scc_w[port].s.wr14.r.br_generator_source)
  {
    DEBUG_LOG(0, "BAUD RATE GENERATOR DISABLED! PORT:%d w[12]=%02x w[13]=%02x clock multiplier=%02x (wr[4]=%02x) detected:%d",
              port,
              scc_w[port].w[12],
              scc_w[port].w[13],
              scc_w[port].s.wr4.r.clockmultipliermode,
              scc_w[port].w[4],
              baud);

    return lastbaud[port];
  }

  // correct weird differences between the formula and the table
  if (baud > 57600 - 9999)
    baud = 57600;
  else if (baud > 38400 - 5000)
    baud = 38400;
  else if (baud > 19200 - 2000)
    baud = 19200;
  else if (baud > 9600 - 800)
    baud = 9600;
  else if (baud > 4800 - 500)
    baud = 4800;
  else if (baud > 2400 - 400)
    baud = 2400;
  else if (baud > 1200 - 200)
    baud = 1200;
  else if (baud > 300 - 50)
    baud = 300;
  else if (baud > 110 - 30)
    baud = 110;
  else if (baud > 50 - 10)
    baud = 50;
  DEBUG_LOG(0, "Normalized Baud:%d", baud);

  switch (baud) // make sure we don't set it to some oddball value
  {
  case 110: // not always supported
  case 300: // not always supported
  case 1200:
  case 2400:
  case 4800:
  case 9600:
  case 19200:
  case 34800:
  case 57600:
  case 224000: // only Macs with serial ports will handle this one

    DEBUG_LOG(0, "Baud Rate:%d", baud);

    if (baud != lastbaud[port]) // was there a baud rate change?
    {
      if (scc_fn[port].set_baud_rate) // is there a handler to change bps on the port?
        scc_fn[port].set_baud_rate(port, baud);
    } // yup, use it's method

    lastbaud[port] = baud;

    break;
  default:
    DEBUG_LOG(0, "Weird Baud Rate:%d requested by Lisa or buggy code in emulation", baud);
  }

  DEBUG_LOG(0, "BAUD RATE PORT:%d w[12]=%02x w[13]=%02x clock multiplier=%02x (wr[4]=%02x) detected:%d",
            port,
            scc_w[port].w[12],
            scc_w[port].w[13],
            scc_w[port].s.wr4.r.clockmultipliermode,
            scc_w[port].w[4],
            baud);

  // debug_on("scc snapshot");
  // dump_scc();
  // debug_off();

  return baud;
}

// as above, incase it's useful later - the logarithm (given a value, the bit # of the highest 1 bit )
//
// uint8 bitlog[64]={0,0,1,1,2,2,2,2,3,3,3,3,3,3,3,3,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,
//                   5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5}

static inline uint8 z8530_find_highest_ius(uint8 value, int clear_value)
{
  // uint8 bit=0;                                   // this is much faster with a simple lookup
  // if      (value & BIT5) bit=BIT5;               // I'm leaving this dead code here as an explanation of
  // else if (value & BIT4) bit=BIT4;               // how the lookup highest_bit[] and inverse were created.
  // else if (value & BIT3) bit=BIT3;               //
  // else if (value & BIT2) bit=BIT2;               // swap'em around if your architecture is faster w/o memory lookups
  // else if (value & BIT1) bit=BIT1;               // i.e. comment out the last return, then uncomment this block
  // else if (value & BIT0) bit=BIT0;               //
  //                                                //
  // return (clear_value ? (value & (~bit)) : bit); //
  /////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

  // is clear_value turned on?
  return (clear_value ? (value & (highest_bit_val_inv[value & 63])) : // yes - return value with the highest 1 bit cleared.
              highest_bit_val[value & 63]);                           // no  - just return highest 1 bit from value, don't clear it
}

static inline void on_read_irq_handle(int port)
{
  // if Master IRQ Enable is off, nothing to do
  if (!scc_w[0].s.wr9.r.MIE)
    return;

  switch (scc_w[port].s.wr1.r.rxintmode)
  {
  case 1:
    scc_w[port].s.wr1.r.rxintmode = 0; // clear mode, then
                                       /* FALLTHRU */
  case 2:
    if (!port)
      scc_r[1].s.rr3.r.ch_b_rx_irq_pending = 1; // RR3A
    else
      scc_r[1].s.rr3.r.ch_a_rx_irq_pending = 1; /* FALLTHRU */
  default:
    return; // case 0,3 - just return, not applicable
  }
}

static inline void on_special_irq_handle(int port)
{
  // if Master IRQ Enable is off, or the mode is off, skip the rest
  if (!scc_w[port].s.wr9.r.MIE)
    return;

  switch (scc_w[port].s.wr1.r.rxintmode)
  {
  case 1:
    scc_w[port].s.wr1.r.rxintmode = 0; /* FALLTHROUGH */
  case 2:                              /* FALLTHROUGH */
  case 3:
    if (!port)
      scc_r[1].s.rr3.r.ch_b_ext_status_irq_pending = 1; // set IRQ for the port
    else
      scc_r[1].s.rr3.r.ch_a_ext_status_irq_pending = 1;
  }

  scc_r[1].s.rr0.r.rx_char_available = HAS_DATA(1);
  scc_r[0].s.rr0.r.rx_char_available = HAS_DATA(0);
}

extern void connect_serial_devices(void);

static int lastpc24test = -1;
static inline void avoid_rom_scc_tests(void)
{
  int test = ((pc24 & 0x00ff0000) == 0x00fe0000) && context == 1;

  scc_r[1].s.rr0.r.rx_char_available = HAS_DATA(1);
  scc_r[0].s.rr0.r.rx_char_available = HAS_DATA(0);

  if (test != lastpc24test)
    ALERT_LOG(0, "test:%d last:%d", test, lastpc24test);

  if (lastpc24test != test)
  {
    if ((pc24 & 0x00ff0000) == 0x00fe0000)
    {
      ALERT_LOG(0, "disconnecting for ROM test");
      initialize_scc(0);
    } // reconnect fn's to nothing
    else
    {
      ALERT_LOG(0, "Connecting to backend port");
      connect_serial_devices();
      initialize_scc(1);
    } // reconnect to actual ports
  }

  lastpc24test = test;
}

// want to set scc_r[port].s.rr0.r.rx_char_available=HAS_DATA, scc_r[port].s.rr0.r.tx_buffer_empty=1, scc_r[port].s.rr0.r.dcd=1, scc_r[port].s.rr0.r.cts=1

// The transmit delay (z8530_event, set when a byte is sent) has run out:
// the transmit buffer is empty, which interrupts only a channel whose
// transmit interrupts are on (WR1), with the master enable (WR9) set, as
// TX_BUFF_EMPTY does when a byte is written. It used to flag channel B's
// transmit interrupt (128) whatever the enables: a guest that sends with
// transmit interrupts off never cleared it, and the CPU went round the
// guest's SCC interrupt handler for good.
// The transmit delay (z8530_event, set when a byte is written) has run
// out: every port that was sending now has an empty transmit buffer.
void z8530_tx_done(void)
{
  for (int p = 0; p < 2; p++)
    if (scc_tx_busy[p])
    {
      scc_tx_busy[p] = 0;
      scc_tx_ip[p] = 1;
    }
}

// Receive interrupt pending on port P: bytes are waiting, the receiver is
// on, and WR1's receive interrupt mode asks for it.  Mode 2 interrupts for
// every character.  Mode 1 interrupts for the first character only: selecting
// it arms the interrupt (irq_on_next_rx_char), reading a character disarms
// it, and WR0 command 4 (Enable Int on Next Rx Character) arms it again.
// Mode 0 is off, and mode 3 (special condition only) does not interrupt for
// ordinary characters.
static int scc_rx_ip(int p)
{
  return HAS_DATA(p) && scc_w[p].s.wr3.r.rxenable &&
         (scc_w[p].s.wr1.r.rxintmode == 2 ||
          (scc_w[p].s.wr1.r.rxintmode == 1 && irq_on_next_rx_char[p]));
}

// RR3: the pending interrupts that are enabled, in the Zilog bit layout:
// B ext 0x01, B tx 0x02, B rx 0x04, A ext 0x08, A tx 0x10, A rx 0x20.
static uint8 scc_rr3(void)
{
  uint8 v = 0;
  if (scc_ext_ip[0] && scc_w[0].s.wr1.r.extintenable) v |= 0x01;
  if (scc_tx_ip[0] && scc_w[0].s.wr1.r.txintenable)   v |= 0x02;
  if (scc_rx_ip(0))                                    v |= 0x04;
  if (scc_ext_ip[1] && scc_w[1].s.wr1.r.extintenable) v |= 0x08;
  if (scc_tx_ip[1] && scc_w[1].s.wr1.r.txintenable)   v |= 0x10;
  if (scc_rx_ip(1))                                    v |= 0x20;
  return v;
}

// The 3-bit interrupt status for the RR2 vector (V3 V2 V1), of the
// highest-priority pending source -- channel A before B, and within a
// channel receive, then transmit, then external/status:
//   B tx 000, B ext 001, B rx 010, A tx 100, A ext 101, A rx 110.
// With nothing pending the chip reports 011; this returns 000 (B transmit)
// instead: the Lisa OS handler for that only finds nothing to do, and its
// exit path still picks up a received byte.
static int scc_rr2_status(void)
{
  uint8 v = scc_rr3();
  if (v & 0x20) return 6; // A rx
  if (v & 0x10) return 4; // A tx
  if (v & 0x08) return 5; // A ext
  if (v & 0x04) return 2; // B rx
  if (v & 0x02) return 0; // B tx
  if (v & 0x01) return 1; // B ext
  return 0;
}

int get_scc_pending_irq(void)
{
  if (!scc_w[0].s.wr9.r.MIE)
  {
    DEBUG_LOG(0, "MIE is off");
    return 0;
  } // Master IRQ Enable bit - if not set, no IRQ's to return.
  scc_fn[0].read_port_if_ready(0); // take in the next received byte, if any
  scc_fn[1].read_port_if_ready(1);
  return scc_rr3() != 0;
}

// Optional, off unless LISAEM_SCC_EXT=1.
static int ext_enabled = -1;
static uint16 ext_code = 0x000a;
static char ext_file[1024];
static uint16 ext_mem[128];
static uint8 scc_ptr[2];
static uint8 scc_wr9 = 0;
static uint8 ext_wr7 = 0;
static int ext_index = 0;
static int ext_dcd = 0;

static int ext_s_state = 0;
static int ext_s_bits = 0;
static uint32 ext_s_shift = 0;
static int ext_s_do = 1;
static int ext_s_wen = 0;
static int ext_s_addr = 0;
static uint32 ext_s_out = 0;
static int ext_s_out_bits = 0;

static void ext_init(void)
{
  const char *e = getenv("LISAEM_SCC_EXT");
  ext_enabled = (e && *e && *e != '0');
  if (!ext_enabled)
    return;
  const char *k = getenv("LISAEM_SCC_EXT_CODE");
  if (k && *k)
    ext_code = (uint16)strtol(k, NULL, 16);
  for (int i = 0; i < 128; i++)
    ext_mem[i] = 0xffff;
  const char *f = getenv("LISAEM_SCC_EXT_FILE");
  if (f && *f)
  {
    snprintf(ext_file, sizeof(ext_file), "%s", f);
    FILE *fp = fopen(ext_file, "rb");
    if (fp)
    {
      uint8 b[256];
      size_t n = fread(b, 1, 256, fp);
      fclose(fp);
      for (size_t i = 0; i + 1 < n; i += 2)
        ext_mem[i / 2] = (uint16)((b[i] << 8) | b[i + 1]);
    }
  }
}

static void ext_save(void)
{
  if (!ext_file[0])
    return;
  FILE *fp = fopen(ext_file, "wb");
  if (!fp)
    return;
  for (int i = 0; i < 128; i++)
  {
    fputc(ext_mem[i] >> 8, fp);
    fputc(ext_mem[i] & 0xff, fp);
  }
  fclose(fp);
}

static void ext_s_clock(int di)
{
  switch (ext_s_state)
  {
  case 0:
    if (di)
    {
      ext_s_state = 1;
      ext_s_bits = 0;
      ext_s_shift = 0;
    }
    return;
  case 1:
    ext_s_shift = (ext_s_shift << 1) | di;
    if (++ext_s_bits < 9)
      return;
    {
      int op = (ext_s_shift >> 7) & 3, adr = ext_s_shift & 0x7f;
      ext_s_addr = adr;
      switch (op)
      {
      case 2:
        ext_s_out = ext_mem[ext_s_addr];
        ext_s_out_bits = 16;
        ext_s_do = 0;
        ext_s_state = 2;
        return;
      case 1:
        ext_s_state = 3;
        ext_s_bits = 0;
        ext_s_shift = 0;
        return;
      case 3:
        if (ext_s_wen)
        {
          ext_mem[ext_s_addr] = 0xffff;
          ext_save();
        }
        ext_s_do = 1;
        ext_s_state = 0;
        return;
      default:
        switch ((adr >> 5) & 3)
        {
        case 3: ext_s_wen = 1; break;
        case 0: ext_s_wen = 0; break;
        case 2:
          if (ext_s_wen)
          {
            for (int i = 0; i < 128; i++) ext_mem[i] = 0xffff;
            ext_save();
          }
          break;
        case 1:
          ext_s_state = 4;
          ext_s_bits = 0;
          ext_s_shift = 0;
          return;
        }
        ext_s_do = 1;
        ext_s_state = 0;
        return;
      }
    }
  case 2:
    if (ext_s_out_bits > 0)
    {
      ext_s_do = (ext_s_out >> 15) & 1;
      ext_s_out = (ext_s_out << 1) & 0xffff;
      ext_s_out_bits--;
      if (ext_s_out_bits == 0)
      {
        ext_s_addr = (ext_s_addr + 1) & 0x7f;
        ext_s_out = ext_mem[ext_s_addr];
        ext_s_out_bits = 16;
      }
    }
    return;
  case 3:
  case 4:
    ext_s_shift = (ext_s_shift << 1) | di;
    if (++ext_s_bits == 16)
    {
      if (ext_s_wen)
      {
        if (ext_s_state == 4)
          for (int i = 0; i < 128; i++) ext_mem[i] = (uint16)ext_s_shift;
        else
          ext_mem[ext_s_addr] = (uint16)ext_s_shift;
        ext_save();
      }
      ext_s_do = 1;
      ext_s_state = 0;
    }
    return;
  }
}

static void ext_write(uint8 v)
{
  #define EXT_SEL(x) (((x) & 0x14) == 0x04)
  uint8 old = ext_wr7;
  ext_wr7 = v;
  if (EXT_SEL(v))
  {
    if (!EXT_SEL(old))
    {
      ext_s_state = 0;
      ext_s_do = 1;
    }
    if ((v & 0x08) && !(old & 0x08))
      ext_s_clock((v & 0x02) ? 1 : 0);
    ext_dcd = ext_s_do ? 0 : 1;
    return;
  }
  if (EXT_SEL(old))
  {
    ext_s_state = 0;
    ext_s_do = 1;
  }
  if (v & 0x10)
    ext_index = (v >> 1) & 7;
  {
    int phase = (!(v & 0x10) && (v & 0x08)) ? 1 : 0;
    int bit = 15 - 2 * ext_index - phase;
    ext_dcd = (ext_code >> bit) & 1;
  }
}

// Power-on.
void scc_ext_reset(void)
{
  if (ext_enabled < 0)
    ext_init();
  scc_ptr[0] = scc_ptr[1] = 0;
  scc_wr9 = 0;
  ext_wr7 = 0;
  ext_index = 0;
  ext_dcd = 0;
  ext_s_state = 0;
  ext_s_do = 1;
  ext_s_wen = 0;
}

// Used by floppy.c; 0 when off.
int scc_ext_polls(void)
{
  if (ext_enabled < 0)
    ext_init();
  if (!ext_enabled)
    return 0;
  if ((ext_wr7 & 0x10) && (ext_wr7 & 0x40) == 0)
    return 160;
  return 90;
}

void lisa_wb_Oxd200_sccz8530(uint32 address, uint8 data)
{
  uint8 access, port = 0; // d,

  if (ext_enabled < 0)
    ext_init();
  if (ext_enabled && ((address & 7) == 1 || (address & 7) == 3))
  {
    int ch = ((address & 7) == 3) ? 1 : 0;
    if (scc_ptr[ch] == 0)
    {
      scc_ptr[ch] = data & 7;
      if (((data >> 3) & 7) == 1) // "point high"
        scc_ptr[ch] |= 8;
    }
    else
    {
      if (scc_ptr[ch] == 9)
        scc_wr9 = data;
      else if (scc_ptr[ch] == 7 && ch == 1 && (scc_wr9 & 0x04))
        ext_write(data);
      scc_ptr[ch] = 0;
    }
  }
  avoid_rom_scc_tests();

  DEBUG_LOG(0, "write %02x to %08x", data, address);
  switch ((address & 0x000007) | 0x00FCD240)
  {
  case SERIAL_PORT_B_CONTROL:
    access = 0;
    port = 0;
    DEBUG_LOG(0, "SCC PORT B CONTROL");
    break;
  case SERIAL_PORT_B_DATA:
    access = 1;
    port = 0;
    DEBUG_LOG(0, "SCC PORT B DATA");
    break;
  case SERIAL_PORT_A_CONTROL:
    access = 0;
    port = 1;
    DEBUG_LOG(0, "SCC PORT A CONTROL");
    break;
  case SERIAL_PORT_A_DATA:
    access = 1;
    port = 1;
    DEBUG_LOG(0, "SCC PORT A DATA");
    break;
  default:
    ALERT_LOG(0, "Warning invalid access! %08x", address);
    return; // invalid address, just ignore it.
  }

#ifdef DEBUG
  char *multiplier;
  DEBUG_LOG(0, "---------------------------------------------------------------------------------------------------------------------");
  dump_scc();

  switch (scc_w[port].s.wr4.r.clockmultipliermode)
  {
  case 0:
    multiplier = "1";
    break;
  case 1:
    multiplier = "16";
    break;
  case 2:
    multiplier = "32";
    break;
  case 3:
    multiplier = "64";
    break;
  default:
    multiplier = "unknown";
  }
  DEBUG_LOG(0, "TC:%d, Baud:%ld %d bps %s parity Clock Multiplier:%s", (scc_w[port].w[12] + (scc_w[port].w[13] << 8)), get_baud_rate(port),
            (5 + scc_w[port].s.wr3.r.rxbitsperchar),
            ((scc_w[port].s.wr4.r.parityenable) ? ((scc_w[port].s.wr4.r.evenparity) ? "Even" : "Odd") : "No"),
            multiplier);
  DEBUG_LOG(0, "---------------------------------------------------------------------------------------------------------------------");
#endif

  if (access) // Write to data port.
  {
    DEBUG_LOG(0, "SRC:SCC: access:%d port %d", access, port);
    if (!scc_w[port].s.wr5.r.txenable)
    {
      DEBUG_LOG(0, "TX not enabled!");
      return;
    } // can't send until tx is enabled.

    if (scc_w[port].s.wr14.r.localloopback)
    {
      DEBUG_LOG(0, "loopback data: %02x", data & scc_bits_per_char_mask[port]);
      DEBUG_LOG(0, "SCC_READ[port] is %p", &SCC_READ[port]);
      DEBUG_LOG(0, "scc_bits_char_mask is:%02x", scc_bits_per_char_mask[port]);
      // if loopback is true, add the data to port's own receive buffer instead.
      fliflo_buff_add(&SCC_READ[port], data & scc_bits_per_char_mask[port]);
    }
    else // real writes - with option auto_echo
    {
      // The byte is on its way: the transmit buffer is full until
      // z8530_tx_done (Z8530_XMIT_DELAY cycles), which sets scc_tx_ip.
      scc_tx_ip[port] = 0;
      scc_tx_busy[port] = 1;

      if (z8530_event == -1)
        z8530_event = cpu68k_clocks + Z8530_XMIT_DELAY;

      // if we received XON/XOFF, flag it for future use, but fall through to send the handshake char to the other end of the prot as well
      if (xonenabled[port] && data == 19)
      {
        ALERT_LOG(0, "XOFF ^S  received port %d (pause) \n", port);
        xoffflag[port] = 1;
      }
      if (xonenabled[port] && data == 17)
      {
        ALERT_LOG(0, "XON  ^Q  received port %d (resume)\n", port);
        xoffflag[port] = 0; // HAS_DATA now true again: receive pending follows
      }

      if (scc_w[port].s.wr14.r.auto_echo)
      {
        DEBUG_LOG(0, "autoecho is on");
        fliflo_buff_add(&SCC_READ[port], data & scc_bits_per_char_mask[port]);
      } // copy to receive buffer too, as in loopback

      // if there's an attach function/method, call it.
      if (scc_fn[port].write_serial_port)
      {
        ALERT_LOG(0, "write to write_serial_port_method byte:0x%02x (%d) XON-enabled?:%d xoff:%d", data, data, xonenabled[port], xoffflag[port]);
        scc_fn[port].write_serial_port(port, data);

#ifdef DEBUG
        if (scc_fn[port].write_serial_port == write_serial_port_shell)
          ALERT_LOG(0, "sent to shell");
        if (scc_fn[port].write_serial_port == write_serial_port_pty)
          ALERT_LOG(0, "sent to pty");
        if (scc_fn[port].write_serial_port == write_serial_port_nothing)
          ALERT_LOG(0, "sent to NOTHING!");
#endif
      }
      else
      {
        ALERT_LOG(0, "write method is null, calling generic handler to write %02x", data);
        write_serial_port(port, data);
      }
    }

#ifdef DEBUG
    DEBUG_LOG(0, "SRC:SCC Write to port %d data %02x adjusted for bits/char:%02x", port, data, data & scc_bits_per_char_mask[port]);
    dump_scc();
#endif

    return;
  }

  uint8 odata = data;
  uint8 regnum = scc_w[port].s.wr0.r.reg;
  if (scc_w[port].s.wr0.r.cmd == 1)
  {
    regnum |= 8;
    scc_w[port].s.wr0.r.cmd = 0;
  }
  DEBUG_LOG(0, "Register for SCC access is %02x - register 0 is: %02x, writing %02x to reg %d", regnum, scc_w[port].w[0],
            odata, regnum);

  // "the pointer bits may be written in either channel because only one set exists", hence we reset it in both channels.
  scc_w[0].s.wr0.r.reg = 0; // reset register pointer back to zero for next round.
  scc_w[1].s.wr0.r.reg = 0; // reset register pointer back to zero for next round.

  switch (regnum)
  {
  case 0:
    DEBUG_LOG(0, "Write to 0 odata=%02x data=%02x", odata, data);
    scc_w[port].w[0] = data;
    // scc_w[port].w[regnum]=data & (0xff-7);

    if (scc_w[port].s.wr0.r.reset == 1)
    {
      scc_r[port].s.rr1.r.crc_framing_error = 0;
      DEBUG_LOG(0, "reset rx crc checker");
    }
    else if (scc_w[port].s.wr0.r.reset == 2)
    {
      scc_r[port].s.rr1.r.crc_framing_error = 0;
      DEBUG_LOG(0, "reset tx crc checker");
    }
    else if (scc_w[port].s.wr0.r.reset == 3)
    {
      scc_r[port].s.rr0.r.tx_underrun_eom = 0;
      DEBUG_LOG(0, "reset xmit_underrun_eom");
    }

    switch (scc_w[port].s.wr0.r.cmd)
    {

    case 0:
      break; // NULL Command

    case 2:
      DEBUG_LOG(0, "WR0:CMD=2  Reset Ext/Status Interrupts %02x", data); // cmd=2
      scc_ext_ip[port] = 0;
      break;
    case 3:
      DEBUG_LOG(0, "WR0:CMD=send sdlc abort");
      // send_sdlc_abort(port);                                   // send sdlc abort
      scc_r[port].s.rr0.r.tx_underrun_eom = 1;
      scc_w[port].s.wr0.r.cmd = 0; // clear command for next cycle (except for previous highpoint)
      break;
    case 4:
      DEBUG_LOG(0, "WR0:irq on next rx char");
      irq_on_next_rx_char[port] = 1; // arms mode 1 again; WR1's mode does not change

      scc_w[port].s.wr0.r.cmd = 0; // clear command for next cycle (except for previous highpoint)
      break;
    case 5:
      // DEBUG_LOG(0, "WR0:Reset Tx Int Pending");
      scc_tx_ip[port] = 0;
      scc_w[port].s.wr0.r.cmd = 0; // clear command for next cycle (except for previous highpoint)
      break;
    case 6:
      DEBUG_LOG(0, "WR0:Reset Error bits");
      scc_r[port].s.rr1.r.all_sent = 0; // reset error bits
      scc_r[port].s.rr1.r.parity_error = 0;
      scc_r[port].s.rr1.r.rx_overrun_error = 0;
      scc_r[port].s.rr1.r.crc_framing_error = 0;
      scc_r[port].s.rr1.r.sdlc_end_of_frame = 0;
      scc_w[port].s.wr0.r.cmd = 0; // clear command for next cycle (except for previous highpoint)
      break;

    case 7:

      // Interrupts Under Service are not modelled, and on the real chip
      // this command does not clear pending interrupts: nothing to do.
      DEBUG_LOG(0, "WR0:Reset highest irq under service");
      scc_w[port].s.wr0.r.cmd = 0; // clear command for next cycle (except for previous highpoint)
      break;
    }

    DEBUG_LOG(0, "SRC:SCC port:%d set regnum %02x to data/bitrevdata:%02x/%02x", port, regnum, odata, data);
    dump_scc();
    return;

  case 1:
    scc_w[port].w[1] = data;
    if (scc_w[port].s.wr1.r.rxintmode == 1)
      irq_on_next_rx_char[port] = 1; // first character only: armed for the first one
    DEBUG_LOG(0, "Write to 1 odata=%02x data=%02x", odata, data);

    DEBUG_LOG(0, "wr1:irq: extintenable:%d, txintenable:%d, parityspecial:%d, rxintmode:%d, waitdmareqon:%d, waitdmareqfn:%d, waitdmareqenable:%d",
              scc_w[port].s.wr1.r.extintenable,
              scc_w[port].s.wr1.r.txintenable,
              scc_w[port].s.wr1.r.parityspecial,
              scc_w[port].s.wr1.r.rxintmode,
              scc_w[port].s.wr1.r.waitdmareqon,
              scc_w[port].s.wr1.r.waitdmareqfn,
              scc_w[port].s.wr1.r.waitdmareqenable);

    if (scc_w[port].s.wr1.v && scc_w[0].s.wr9.r.MIE)
      scc_interrupts_enabled = 1;
    else
      scc_interrupts_enabled = 0;
    DEBUG_LOG(0, "IRQ enabled is:%d", scc_interrupts_enabled);
    break;

  case 2:
    DEBUG_LOG(0, "Storing %02x (irq vector bits) in register w2 %02x=odata", data, odata); // there is only one wr2 so shadow it

    scc_w[0].w[2] = data; // interrupt vector bits  - there is only one port 2
    scc_w[1].w[2] = data; // what does this actually do? enable the IRQ's????????????? is it an AND mask?
    DEBUG_LOG(0, "IRQ vector bits:%d,%d,%d,%d,%d,%d,%d,%d",
              scc_w[0].s.wr2.r.v0, scc_w[0].s.wr2.r.v1, scc_w[0].s.wr2.r.v2, scc_w[0].s.wr2.r.v3,
              scc_w[0].s.wr2.r.v4, scc_w[0].s.wr2.r.v5, scc_w[0].s.wr2.r.v6, scc_w[0].s.wr2.r.v7);
    break;

  case 3:
    scc_w[port].w[3] = data;
    DEBUG_LOG(0, "Write to 3 data=%02x,odata=%02x", data, odata);

    set_bits_per_char(port, 5 + scc_w[port].s.wr3.r.rxbitsperchar);
    DEBUG_LOG(0, "RX Bits per char is %d for port %d", (5 + scc_w[port].s.wr3.r.rxbitsperchar), port);

    break;

  case 4:
    scc_w[port].w[4] = data;
    DEBUG_LOG(0, "Write to 4 data=%02x odata=%02x", data, odata);

    if (scc_w[port].s.wr4.r.parityenable)
    {
      DEBUG_LOG(0, "Parity Enabled");
      if (scc_w[port].s.wr4.r.evenparity)
      {
        DEBUG_LOG(0, "Even parity");
        set_even_parity(port);
      }
      else
      {
        DEBUG_LOG(0, "Odd parity");
        set_odd_parity(port);
      }
    }
    else
      set_no_parity(port);

    set_stop_bits(port, scc_w[port].s.wr4.r.stopbits);
    DEBUG_LOG(0, "port:%d Stop bits set to:%d", port, scc_w[port].s.wr4.r.stopbits);

#ifdef DEBUG
    switch (scc_w[port].s.wr4.r.clockmultipliermode)
    {
    case 0:
      DEBUG_LOG(0, "clock multiplier X1  mode:%d", scc_w[port].s.wr4.r.clockmultipliermode);
      break;
    case 1:
      DEBUG_LOG(0, "clock multiplier X16 mode:%d", scc_w[port].s.wr4.r.clockmultipliermode);
      break;
    case 2:
      DEBUG_LOG(0, "clock multiplier X32 mode:%d", scc_w[port].s.wr4.r.clockmultipliermode);
      break;
    case 3:
      DEBUG_LOG(0, "clock multiplier X64 mode:%d", scc_w[port].s.wr4.r.clockmultipliermode);
      break;
    }
#endif

    get_baud_rate(port);

    break;

  case 5:
    scc_w[port].w[5] = data;
    DEBUG_LOG(0, "Write to 5 data=%02x odata=%02x", data, odata);

    DEBUG_LOG(0, "RTS:%d, DTR:%d, break:%d", scc_w[port].s.wr5.r.RTS, scc_w[port].s.wr5.r.DTR, scc_w[port].s.wr5.r.sendbreak);
    if (scc_fn[port].set_rts)
      scc_fn[port].set_rts(port, scc_w[port].s.wr5.r.RTS);
    if (scc_fn[port].set_dtr)
      scc_fn[port].set_dtr(port, scc_w[port].s.wr5.r.DTR);
    if (scc_w[port].s.wr5.r.sendbreak)
    {
      if (scc_fn[port].send_break)
        scc_fn[port].send_break(port);
    }

    switch (scc_w[port].s.wr5.r.txbitsperchar)
    {
    case 0:
      set_bits_per_char(port, 5);
      break;
    case 1:
      set_bits_per_char(port, 7);
      break;
    case 2:
      set_bits_per_char(port, 6);
      break;
    case 3:
      set_bits_per_char(port, 8);
      break;
    }
    break;

  case 6:
    scc_w[port].w[6] = data;
    DEBUG_LOG(0, "Unsupported - Write to 6 syncbits data=%02x, %02x=odata", data, odata);
    break; // sync bits
  case 7:
    scc_w[port].w[7] = data;
    DEBUG_LOG(0, "Unsupported - Write to 7 data=%02x odata=%02x", data, odata);

#ifdef ESCC
    if (scc_w[port].s.wr15.r.wr7prime)
    { // 7PRIME
      scc_w[port].w.w7prime = data;
      // whatever needs to be added

      DEBUG_LOG(0, "auto_tx_flag:%d", scc_w[port].s.wr7prime.r.autotx);
      DEBUG_LOG(0, "auto_EOM_reset:%d", scc_w[port].s.wr7prime.r.autoeomreset);
      DEBUG_LOG(0, "auto_RTS_deactivation:%d", scc_w[port].s.wr7prime.r.autortsdeactivation);
      DEBUG_LOG(0, "rx_FIFO_half_full:%d", scc_w[port].s.wr7prime.r.rxfifohalffull);
      DEBUG_LOG(0, "DTRREQ_timing_mode:%d", scc_w[port].s.wr7prime.r.dtr_req_timing_mode);
      DEBUG_LOG(0, "tx_FIFO_Empty:%d", scc_w[port].s.wr7prime.r.txfifoempty);
      DEBUG_LOG(0, "ext_read_enable:%d", scc_w[port].s.wr7prime.r.extendedreadenable);

      dump_scc();
      return;
    }
#endif
    break;

  case 8:
    scc_w[port].w[8] = data;
    DEBUG_LOG(0, "Write to 8 (XMIT REGISTER DATA - Unsuppported!) data=%02x odata=%02x", data, odata);

    break;

  case 9:
    DEBUG_LOG(0, "Write to 9 MIE data=%02x odata=%02x", data, odata); // there is only one port 9
    scc_w[0].w[9] = scc_w[1].w[9] = data;
    if (data & 1)
    {
      scc_channel_reset_port(0);
      DEBUG_LOG(0, "resetting port 0 (B)");
    }
    if (data & 12)
    {
      scc_channel_reset_port(1);
      DEBUG_LOG(0, "resetting port 1 (A)");
    }

    // possible bug in the docs MIE goes to 0 on a hw reset, but looks like it should not!

    DEBUG_LOG(0, "wr9 MIE VIS:%d", scc_w[0].s.wr9.r.VIS);
    DEBUG_LOG(0, "wr9 MIE NV:%d", scc_w[0].s.wr9.r.NV);
    DEBUG_LOG(0, "wr9 MIE DLC:%d", scc_w[0].s.wr9.r.DLC);
    DEBUG_LOG(0, "wr9 MIE MIE:%d", scc_w[0].s.wr9.r.MIE);
    DEBUG_LOG(0, "wr9 MIE status_hi_lo:%d", scc_w[0].s.wr9.r.status_hi_lo);
    DEBUG_LOG(0, "wr9 MIE soft_int_ack:%d", scc_w[0].s.wr9.r.soft_int_ack);
    DEBUG_LOG(0, "wr9 MIE reset:%d", scc_w[0].s.wr9.r.reset);

    scc_interrupts_enabled = (scc_w[port].w[1] && scc_w[0].s.wr9.r.MIE);

    scc_w[0].w[9] = data;
    scc_w[1].w[9] = data;

    break;

  case 10:
    scc_w[port].w[10] = data;
    ALERT_LOG(0, "Unsupported Write to WR10[%d] data=%02x odata=%02x", port, data, odata);
    break;
    // d0= 6/8 bit sync, d1=loop mode, d2=abort/flag on underrun, d3=mark/flag idle, d4=go active on poll, d6-5=NRZ/NRZI/FM1/FM0, d7=CRC-preset io

  case 11:
    scc_w[port].w[11] = data;
    DEBUG_LOG(0, "Write to 11 data=%02x odata=%02x", data, odata);

    DEBUG_LOG(0, "reg11: CLOCK Control!  xmit_extern_control:%d,trxc_pin_is_output:%d, xmit_clock_src:%d, rx_clock_src:%d, rtxc_xtal:%d",
              scc_w[port].s.wr11.r.xmit_extern_control,
              scc_w[port].s.wr11.r.trxc_pin_is_output,
              scc_w[port].s.wr11.r.xmit_clock_src,
              scc_w[port].s.wr11.r.rx_clock_src,
              scc_w[port].s.wr11.r.rtxc_xtal);
    break;

  case 12:
    scc_w[port].w[12] = data;
    DEBUG_LOG(0, "Write to 12 TimeConstant Low data=%02x odata=%02x::TimeConst:%d: Baud Rate:%ld", data, odata,
              (scc_w[port].w[12] + (scc_w[port].w[13] << 8)), get_baud_rate(port));
    break;

  case 13:
    scc_w[port].w[13] = data;
    DEBUG_LOG(0, "Write to 13 TimeConstant Low data=%02x odata=%02x::TimeConst:%d: Baud Rate:%ld", data, odata,
              (scc_w[port].w[12] + (scc_w[port].w[13] << 8)), get_baud_rate(port));
    break;

  case 14:
    scc_w[port].w[14] = data; // write of 0x13 should be baud rate generator + loopback: 00010011

    DEBUG_LOG(0, "autoecho: %d", scc_w[port].s.wr14.r.auto_echo);
    DEBUG_LOG(0, "loopback: %d", scc_w[port].s.wr14.r.localloopback);

    DEBUG_LOG(0, "baud rate generator enable: %d", scc_w[port].s.wr14.r.br_generator_enable);
    DEBUG_LOG(0, "baud rate generator source %d", scc_w[port].s.wr14.r.br_generator_source);

    scc_r[port].s.rr0.r.zero_count = 1;

    DEBUG_LOG(0, "extintenable:%d", scc_w[port].s.wr1.r.extintenable);
    DEBUG_LOG(0, "zc_irq_en:%d", scc_w[port].s.wr15.r.zero_count_interrupt_enable);
    DEBUG_LOG(0, "scc_w[port].s.wr1.r.rxintmode:%d", scc_w[port].s.wr1.r.rxintmode);


    DEBUG_LOG(0, "chb irq ext pending:%d", scc_r[1].s.rr3.r.ch_b_ext_status_irq_pending);
    DEBUG_LOG(0, "cha irq ext pending:%d", scc_r[1].s.rr3.r.ch_a_ext_status_irq_pending);
    DEBUG_LOG(0, "dtr req: %d", scc_w[port].s.wr14.r.dtr_req_fn);
    DEBUG_LOG(0, "autoecho: %d", scc_w[port].s.wr14.r.auto_echo);
    DEBUG_LOG(0, "loopback: %d", scc_w[port].s.wr14.r.localloopback);
    DEBUG_LOG(0, "dpll command: %d", scc_w[port].s.wr14.r.dpll_cmd);
    DEBUG_LOG(0, "Write to 14 data=%02x odata=%02x wr14.v=%02x", data, odata, scc_w[port].s.wr14.v);
    DEBUG_LOG(0, "w[14]=%p wr14]%p", &scc_w[port].w[14], &scc_w[port].s.wr14.v);
    DEBUG_LOG(0, "sizeof w14 is %d", sizeof(wr14_t));
    if (data & 16)
    {
      DEBUG_LOG(0, "loopback SHOULD be on.");
    }

    break;

  case 15:
    scc_w[port].w[15] = data;
    DEBUG_LOG(0, "Write to 15 data=%02x odata=%02x", data, odata);

    DEBUG_LOG(0, "wr7prime:%d", scc_w[port].s.wr15.r.wr7prime);
    DEBUG_LOG(0, "zero_count_interrupt_enable:%d", scc_w[port].s.wr15.r.zero_count_interrupt_enable);
    DEBUG_LOG(0, "sldc_fifo_enable:%d", scc_w[port].s.wr15.r.sldc_fifo_enable);
    DEBUG_LOG(0, "dcd_interrupt_enable:%d", scc_w[port].s.wr15.r.dcd_interrupt_enable);
    DEBUG_LOG(0, "sync_hunt_interrupt_enable:%d", scc_w[port].s.wr15.r.sync_hunt_interrupt_enable);
    DEBUG_LOG(0, "cts_interrupt_enable:%d", scc_w[port].s.wr15.r.cts_interrupt_enable);
    DEBUG_LOG(0, "tx_underrun_eom_interrupt_enable:%d", scc_w[port].s.wr15.r.tx_underrun_eom_interrupt_enable);
    DEBUG_LOG(0, "break_abort_interrupt_enable:%d", scc_w[port].s.wr15.r.break_abort_interrupt_enable);
    break;
  }
  dump_scc();
} // end of function

static uint8 lisa_rb_Oxd200_sccz8530_real(uint32 address);

uint8 lisa_rb_Oxd200_sccz8530(uint32 address)
{
  uint8 data = lisa_rb_Oxd200_sccz8530_real(address);
  if (ext_enabled < 0)
    ext_init();
  if (ext_enabled && ((address & 7) == 1 || (address & 7) == 3))
  {
    int ch = ((address & 7) == 3) ? 1 : 0;
    if (ch == 0 && scc_ptr[0] == 0)
      data = (data & ~0x08) | (ext_dcd ? 0x08 : 0);
    scc_ptr[ch] = 0;
  }
  return data;
}

static uint8 lisa_rb_Oxd200_sccz8530_real(uint32 address)
{
  uint8 access, port, regnum = 0; // d

  // note if  scc_w[port].w14.localloopback external data should be ignored!

  DEBUG_LOG(0, "read byte from %08x", address);

  DEBUG_LOG(0, "---------------------------------------------------------------------------------------------------------------------");
  dump_scc();

  avoid_rom_scc_tests();

  /* fcd241 = control-b   FCD243 = control-a
     FCD245 = data-b      fcd247 = data-a
  #define SERIAL_PORT_A_DATA    0xFCD247
  #define SERIAL_PORT_A_CONTROL 0xFCD243
  #define SERIAL_PORT_B_DATA    0xFCD245
  #define SERIAL_PORT_B_CONTROL 0xFCD241
  */

  switch ((address & 0x000007) | 0x00FCD240)
  {
  case SERIAL_PORT_B_CONTROL:
    access = 0;
    port = 0;
    DEBUG_LOG(0, "SCC PORT B CONTROL");
    break;
  case SERIAL_PORT_B_DATA:
    access = 1;
    port = 0;
    DEBUG_LOG(0, "SCC PORT B DATA");
    break;

  case SERIAL_PORT_A_CONTROL:
    access = 0;
    port = 1;
    DEBUG_LOG(0, "SCC PORT A CONTROL");
    break;
  case SERIAL_PORT_A_DATA:
    access = 1;
    port = 1;
    DEBUG_LOG(0, "SCC PORT A DATA");
    break;

  default:
    ALERT_LOG(0, "Warning invalid access! %08x", address);
    return 0; // invalid address, just ignore it.
  }
  DEBUG_LOG(0, "SRC:SCC: access:%d port %d", access, port);
  DEBUG_LOG(0, "---------------------------------------------------------------------------------------------------------------------");

  if (access) //--------------- Data Port ---------------------------------------------------------------------------------
  {


    if (!scc_w[port].s.wr3.r.rxenable)
    {
      DEBUG_LOG(0, "read failed rx disabled on port %d", port);
      return 0;
    } // can't read anything unless this is on.
    else
    {
      uint8 character_read;

      if (HAS_DATA(port))
      {
        /// ALERT_LOG(0,"------------------------------ reading from fliflo for port %d---------------",port);
        // fliflo_dump(stderr,&SCC_READ[0],"BEFORE get from queue");

        // This is the only place where we consume (remove) data from the receive/read/rx fliflo buffer.
        character_read = fliflo_buff_get(&SCC_READ[port]) & scc_bits_per_char_mask[port];
        irq_on_next_rx_char[port] = 0; // WR0 command 4 asks for the next character only
        total_scc_received_chars++;
        if (total_scc_received_chars % 1000 == 0)
        {
          ALERT_LOG(0, "Lisa consumed %d chars so-far from the 'recieve' SCC ports.", total_scc_received_chars);
        }
        if (port == 0)
        {
          waiting_for_lisa_to_read_port_b = 0; // reset this flag, since Lisa just read a char from the fliflo buffer.
          port_b_last_lisa_read_clock_timestamp = cpu68k_clocks;
        }
      }
      else
      {
        // This should never happen if the SCC emulation is working correctly.
        char message[] = "Lisa tried to read a byte from serial port X, but there is no incoming data.\n"
                         "This is an emulator error. We recommend restarting the emulator.\n";
        message[43] = (port == 0) ? 'B' : 'A';
        messagebox(message, "Emulator error!");
        character_read = 'X';
        ALERT_LOG(0, "Warning: flifo RX buffer for port %d is empty, but Lisa is trying to read from it! Returning the character %c", port, character_read);
      }
      ALERT_LOG(0, "read char %02x %c from flifo on port:%d fliflo size is:%d pc:%08x",
                character_read, (character_read > 31 ? character_read : '.'),
                port, fliflo_buff_size(&SCC_READ[port]), pc24);

      return character_read;
    }
  }

  // Below is the control (not data) port access.

  regnum = scc_w[port].s.wr0.r.reg;
  if (scc_w[port].s.wr0.r.cmd == 1)
  {
    regnum |= 8;
    scc_w[port].s.wr0.r.cmd = 0;
  }
  DEBUG_LOG(0, "SRC:SCC: access:%d port %d regnum:%d  wr0 is %02x", access, port, regnum, scc_w[port].w[0]);

  // "the pointer bits may be written in either channel because only one set exists", hence we reset it in both channels.
  scc_w[0].s.wr0.r.reg = 0; // reset register pointer back to zero for next round.
  scc_w[1].s.wr0.r.reg = 0; // reset register pointer back to zero for next round.

  if (scc_w[port].s.wr0.r.cmd == 1)
    scc_w[port].s.wr0.r.cmd = 0; // reset highpoint for next command

#ifdef ENHANCED_Z85C30
  if ((scc_r[port].w[15] & 4) == 0) // WR15 D2=0
#endif
    switch (regnum)
    {
    case 4:
      DEBUG_LOG(0, "Read from register 4");
#ifdef ENHANCED_Z85C30
      if (scc_r[port].w[15] & 4)
        return (scc_w[port].w[4]);
#endif
      // to return rr0
      /* FALLTHRU */

    case 0:
      DEBUG_LOG(0, "Read from register 0");

    // need to insert other pollers here for polled I/O
    // poll_telnet_serial_read(port);
      if (serial_b == SCC_TELNETD)
        read_port_if_ready_telnetd(0);
      if (serial_a == SCC_TELNETD)
        read_port_if_ready_telnetd(1);
#ifndef __MSVCRT__
      if (serial_b == SCC_SHELL)
        read_port_if_ready_shell(0);
      if (serial_a == SCC_SHELL)
        read_port_if_ready_shell(1);
      if (serial_b == SCC_PTY)
        read_port_if_ready_pty(0);
      if (serial_a == SCC_PTY)
        read_port_if_ready_pty(1);
      if (serial_b == SCC_TTY)
        read_port_if_ready_tty(0);
      if (serial_a == SCC_TTY)
        read_port_if_ready_tty(1);

      if (serial_b == SCC_PIPE)
        read_port_if_ready_pipe(0);
      if (serial_a == SCC_PIPE)
        read_port_if_ready_pipe(1);
#endif
      if (serial_b == SCC_TERMINAL)
        read_port_if_ready_terminal(0);
      if (serial_a == SCC_TERMINAL)
        read_port_if_ready_terminal(1);

      scc_r[port].s.rr0.r.rx_char_available = HAS_DATA(port);
      scc_r[port].s.rr0.r.tx_buffer_empty = fliflo_buff_is_empty(&SCC_WRITE[port]);
      scc_r[port].s.rr0.r.dcd = get_dcd(port);
      scc_r[port].s.rr0.r.cts = get_cts(port);
      scc_r[port].s.rr0.r.break_abort = get_break(port);
      scc_r[port].s.rr0.r.sync_hunt = 0;
      // Tx Underrun/EOM is a latch: "Reset Tx Underrun/EOM" (WR0 $C0) clears it
      // and the chip sets it when the transmitter runs out of data. Bytes here
      // leave at once, so an empty buffer is an underrun. MacWorks Plus II's
      // LocalTalk send resets it after a frame and spins at IPL 6 until it sets.
      if (!scc_w[port].s.wr5.r.txenable || fliflo_buff_is_empty(&SCC_WRITE[port]))
        scc_r[port].s.rr0.r.tx_underrun_eom = 1;
      scc_r[port].s.rr0.r.zero_count = 0;
      
      // sync hunt fakeout
      scc_r[port].s.rr0.r.sync_hunt = (scc_r[port].s.rr0.r.cts && scc_r[port].s.rr0.r.dcd);
      DEBUG_LOG(0, "RR0[%d] 0:rx_char_available:%d,  2:tx_buffer_empty:%d, 3:dcd:%d, 5:cts:%d, 7:break_abort:%d, 4:sync_hunt:%d, 6:tx_underrun_eom:%d, 1:zero_count:%d xonenable:%d xoffflag:%d fliflo_has_data:%d",
                port,
                scc_r[port].s.rr0.r.rx_char_available,
                scc_r[port].s.rr0.r.tx_buffer_empty,
                scc_r[port].s.rr0.r.dcd,
                scc_r[port].s.rr0.r.cts,
                scc_r[port].s.rr0.r.break_abort,
                scc_r[port].s.rr0.r.sync_hunt,
                scc_r[port].s.rr0.r.tx_underrun_eom,
                scc_r[port].s.rr0.r.zero_count,
                xonenabled[port], xoffflag[port], fliflo_buff_has_data(&SCC_READ[port]));

      if (scc_r[port].s.rr0.r.rx_char_available)
      {
        DEBUG_LOG(0, "RR0[%d] rcv buffer size is:%d  bit0:rx_char_available:%d,  2:tx_buffer_empty:%d, 3:dcd:%d, 5:cts:%d, 7:break_abort:%d, 4:sync_hunt:%d, 6:tx_underrun_eom:%d, 1:zero_count:%d xonenable:%d xoffflag:%d fliflo_has_data:%d",
                  port, fliflo_buff_size(&SCC_READ[port]),
                  scc_r[port].s.rr0.r.rx_char_available,
                  scc_r[port].s.rr0.r.tx_buffer_empty,
                  scc_r[port].s.rr0.r.dcd,
                  scc_r[port].s.rr0.r.cts,
                  scc_r[port].s.rr0.r.break_abort,
                  scc_r[port].s.rr0.r.sync_hunt,
                  scc_r[port].s.rr0.r.tx_underrun_eom,
                  scc_r[port].s.rr0.r.zero_count,
                  xonenabled[port], xoffflag[port], fliflo_buff_has_data(&SCC_READ[port]));
      }

      return scc_r[port].r[0];

    case 5:
      DEBUG_LOG(0, "Read from register 5");
#ifdef ENHANCED_Z85C30
      if (scc_r[port].w[15] & 4)
        return (scc_w[port].w[5]);
#endif
      // fall through to return rr1
      /* FALLTHROUGH */
    case 1:
      DEBUG_LOG(0, "Read from register 1");

      scc_r[port].s.rr1.r.rx_overrun_error = fliflo_buff_is_full(&SCC_READ[port]);
      scc_r[port].s.rr1.r.parity_error = 0;      // should we check for this?  We can check this one
      scc_r[port].s.rr1.r.crc_framing_error = 0; // only for sdlc?

      scc_r[port].s.rr1.r.all_sent = fliflo_buff_is_empty(&SCC_WRITE[port]);

      scc_r[port].s.rr1.r.residue_code_2 = 0; // for sdlc only, not implemented here.
      scc_r[port].s.rr1.r.residue_code_1 = 1;
      scc_r[port].s.rr1.r.residue_code_0 = 1;

      DEBUG_LOG(0, "RR1: all_sent:%d, residue_code_2:%d, residue_code_1:%d, residue_code_0:%d, parity_error:%d, rx_overrun_error:%d, crc_framing_error:%d, sdlc_end_of_frame:%d",
                scc_r[port].s.rr1.r.all_sent,
                scc_r[port].s.rr1.r.residue_code_2,
                scc_r[port].s.rr1.r.residue_code_1,
                scc_r[port].s.rr1.r.residue_code_0,
                scc_r[port].s.rr1.r.parity_error,
                scc_r[port].s.rr1.r.rx_overrun_error,
                scc_r[port].s.rr1.r.crc_framing_error,
                scc_r[port].s.rr1.r.sdlc_end_of_frame);

      return scc_r[port].r[1];

    case 6:
      DEBUG_LOG(0, "Read from register 6");
#ifdef ENHANCED_Z85C30
      if (scc_r[port].w[15] & 4)
        return (scc_r[port].r[6]);
#endif
      // fall through to rr2
      /* FALLTHROUGH */
    case 2:
      DEBUG_LOG(0, "Read from register 2");

      // scc_r[port].r[2]=scc_w[0].w[2];  // there is only one port 2!
      DEBUG_LOG(0, "IRQ vector bits:%d,%d,%d,%d,%d,%d,%d,%d",
                scc_w[0].s.wr2.r.v0, scc_w[0].s.wr2.r.v1, scc_w[0].s.wr2.r.v2, scc_w[0].s.wr2.r.v3,
                scc_w[0].s.wr2.r.v4, scc_w[0].s.wr2.r.v5, scc_w[0].s.wr2.r.v6, scc_w[0].s.wr2.r.v7);

      /*-----------------3/31/2005 2:24PM-----------------
       *  Unimplemented code
       * --------------------------------------------------
       if (scc_w[0].s.wr9.r.soft_int_ack)    scc_r[port].r[3]=0;  ???????????
       *
       *     ***************
             *** Bit 5: Software Interrupt Acknowledge control bit
             *** If bit D5 is set, reading Read Register 2 (RR2) results in an
             *** interrupt acknowledge cycle to be executed internally. Like
             *** a hardware INTACK cycle, a software acknowledge caus-
             *** es the INT pin to return High, the IEO pin to go Low, and
             *** sets the IUS latch for the highest priority interrupt pending.
       */
      // V3|V2|V1 Status High/Status Low =0
      // V4|V5|V6 Status High/Status Low =1
      DEBUG_LOG(0, "About to read register 2 which contains %02x on port %d - z8530_last_irq_status_bits is:%02x",
                scc_r[port].r[2],
                port, z8530_last_irq_status_bits);

      if (port)
        return scc_w[0].s.wr2.v; // channel A: the vector as written to WR2
      else
      {
        // Channel B: the vector with the status of the highest-priority
        // pending interrupt -- in V3..V1, or in V4..V6 (reversed) with
        // WR9 "status high".  It used to return the status of the
        // PREVIOUS interrupt (stale), so the Lisa OS now and then ran the
        // wrong handler.
        uint8 v = scc_w[0].s.wr2.v;
        int st = scc_rr2_status();
        int b1 = st & 1, b2 = (st >> 1) & 1, b3 = (st >> 2) & 1;
        if (scc_w[0].s.wr9.r.status_hi_lo)
          v = (v & ~0x70) | (b3 << 4) | (b2 << 5) | (b1 << 6);
        else
          v = (v & ~0x0e) | (b1 << 1) | (b2 << 2) | (b3 << 3);
        // DEBUG_LOG(0, "RR2B: status %d, returning %02x", st, v);
        return v;
      }

    case 7:
      DEBUG_LOG(0, "Read from register 7");
#ifdef ENHANCED_Z85C30
      if (scc_r[port].w[15] & 4)
        return (scc_r[port].r[7]);
#endif
      // fall through to rr3
      /* FALLTHROUGH */
    case 3:
      DEBUG_LOG(0, "Read from register 3 irq pending");
      // the pending (and enabled) interrupts; RR3 exists in channel A only
      return port ? scc_rr3() : 0;

    case 8:
      DEBUG_LOG(0, "Read from register 8");
      // TO DO: This needs some investigation.
      // We are in the "control registers read" access path, but we are returning the data from the read buffer.
      // In addition, we are not removing from the read buffer (only peeking), which seems wrong.
      scc_r[port].r[8] = fliflo_buff_peek(&SCC_READ[port]);
      return scc_r[port].r[8];

    case 14:
      DEBUG_LOG(0, "Read from register 14");
#ifdef ENHANCED_Z85C30
      if (scc_r[port].w[15] & 4)
        return (scc_w[port].w.w7prime);
#endif
      /* FALLTHROUGH */
    case 10:
      DEBUG_LOG(0, "Read from register 10 - returning 0 - sdlc not implemented");
      return 0;
      // return  scc_r[port].r[10];             // sdlc not implemented

    case 12:
      DEBUG_LOG(0, "Read from register 12");
      return scc_w[port].w[12]; // return wr12

    case 9:
      DEBUG_LOG(0, "Read from register 9");
#ifdef ENHANCED_Z85C30
      if (scc_r[port].w[15] & 4)
        return (scc_w[port].w[3]);
#endif
      /* FALLTHROUGH */
    case 13:
      DEBUG_LOG(0, "Read from register 13"); // return wr13
      return scc_w[port].w[13];

    case 11:
      DEBUG_LOG(0, "Read from register 11");
#ifdef ENHANCED_Z85C30
      if (scc_r[port].w[15] & 4)
        return (scc_w[port].w[10]);
#endif
      /* FALLTHROUGH */
    case 15:
      DEBUG_LOG(0, "Read from register 15");
      return scc_w[port].w[15]; // return wr15
    }

#ifdef ENHANCED_Z85C30
  // This is not needed for the Lisa, but it's here for future reuse of this code.
  if ((scc_w[port].w[15] & 4) == 4 && (scc[port].w[17] & 32) == 0) // WR15 D2=1
    switch (regnum)
    {
    case 0:
      return (scc_r[port].r[0]);
    case 1:
      return (scc_r[port].r[1]);
    case 2:
      return (scc_r[port].r[2]);
    case 3:
      return (scc_r[port].r[3]);
    case 4:
      return (scc_r[port].r[0]);
    case 5:
      return (scc_r[port].r[1]);
    case 6:
      return (scc_r[port].r[6]);
    case 7:
      return (scc_r[port].r[7]);
    case 8:
      return (scc_r[port].r[8]);
    case 9:
      return (scc_r[port].r[13]);
    case 10:
      return (scc_r[port].r[10]);
    case 11:
      return (scc_r[port].r[15]);
    case 12:
      return (scc_r[port].r[12]);
    case 13:
      return (scc_r[port].r[13]);
    case 14:
      return (scc_r[port].r[14]);
    case 15:
      return (scc_r[port].r[15]);
    }

  if ((scc_w[port].w[15] & 4) == 4 && (scc_w[port].w[17] & 32) == 32) // WR15 D2=1, WR7' D6=1
    switch (regnum)
    {
    case 0:
      return (scc_r[port].r[0]);
    case 1:
      return (scc_r[port].r[1]);
    case 2:
      return (scc_r[port].r[2]);
    case 3:
      return (scc_r[port].r[3]);
    case 4:
      return (scc_w[port].w[4]);
    case 5:
      return (scc_w[port].w[5]);
    case 6:
      return (scc_r[port].r[6]);
    case 7:
      return (scc_r[port].r[7]);
    case 8:
      return (scc_r[port].r[8]);
    case 9:
      return (scc_w[port].w[3]);
    case 10:
      return (scc_r[port].r[10]);
    case 11:
      return (scc_w[port].w[10]);
    case 12:
      return (scc_r[port].r[12]);
    case 13:
      return (scc_r[port].r[13]);
    case 14:
      return (scc_w[port].w[17]);
    case 15:
      return (scc_r[port].r[15]);
    }

} // end of read fn
#endif
DEBUG_LOG(0, "Oops! There's a bug somewhere! cases failed!");
return 0;
}

/*
  rs232 loopback plug emulation
  TX->RX
  RTS->CTS
  DTR->CD+DSR+RI
 */

// interface functions to host machine -- need to fill these in!

void send_break(unsigned int port)
{
  DEBUG_LOG(0, "generic Send Break on port %d", port);
  UNUSED(port);
  return;
}
void set_dtr(unsigned int port, uint8 value)
{
  DEBUG_LOG(0, "generic Set DTR on port %d to %d", port, value);
  UNUSED(port);
  UNUSED(value);
  return;
}
void set_rts(unsigned int port, uint8 value)
{
  DEBUG_LOG(0, "generic Set RTS on port %d to %d", port, value);
  UNUSED(port);
  UNUSED(value);
  return;
}

int get_dcd(unsigned int port)
{
  DEBUG_LOG(0, "generic Get Carrier Detect on port %d is %d", port, scc_r[port].s.rr0.r.dcd);
  scc_r[port].s.rr0.r.dcd = 1;
  if ((port && scc_a_IW != -1) || (!port && scc_b_IW != -1))
    return 1; // 0,0  1,1 no good
  return scc_r[port].s.rr0.r.dcd;
}

int get_cts(unsigned int port)
{
  DEBUG_LOG(0, "generic Get Clear to send on port %d is %d", port, scc_r[port].s.rr0.r.cts);
  if ((port && scc_a_IW != -1) || (!port && scc_b_IW != -1))
    return 0;
  // return scc_r[port].s.rr0.r.cts;
  return 1; /*2006.07.11*/
}

int get_break(unsigned int port)
{
  UNUSED(port);
  DEBUG_LOG(0, "generic Get brk status on port %d", port);
  // if break - also set this::: use this code when enabling break support
  // if (scc_w[port].wr15.s.break_abort_interrupt_enable) scc_r[1].s.rr3.ch_b_ext_status_irq_pending=1;
  return 0;
}

void signal_parity_error(unsigned int port)
{
  DEBUG_LOG(0, "generic Signal parity error port %d", port);
  UNUSED(port);
  return;
}
void signal_crc_error(unsigned int port)
{
  DEBUG_LOG(0, "generic Signal CRC error on port %d", port);
  UNUSED(port);
  return;
}

void set_even_parity(unsigned int port)
{
  DEBUG_LOG(0, "generic Set even parity  on port %d", port);
  UNUSED(port);
  return;
}
void set_odd_parity(unsigned int port)
{
  DEBUG_LOG(0, "generic Set  odd parity  on port %d", port);
  UNUSED(port);
  return;
}
void set_no_parity(unsigned int port)
{
  DEBUG_LOG(0, "generic Set   no parity  on port %d", port);
  UNUSED(port);
  return;
}

void set_dtr_loopbackplug(unsigned int port, uint8 value)
{
  scc_r[port].s.rr0.r.dcd = value;
  DEBUG_LOG(0, "Set loopback DTR on port %d to %d", port, value);
  return;
}

void set_rts_loopbackplug(unsigned int port, uint8 value)
{
  scc_r[port].s.rr0.r.cts = value;
  // weird loopback test cable
  if (0 == port && value == 0)
    scc_r[port].s.rr0.r.cts = 1;
  if (0 == port && 0 == scc_w[port].s.wr5.r.RTS && 0 != scc_w[port].s.wr5.r.DTR)
    scc_r[port].s.rr0.r.cts = 0;
  DEBUG_LOG(0, "Set loopback RTS on port %d to %d", port, value);
  return;
}

void set_baud_rate(int port, uint32 baud)
{
  UNUSED(port);
  UNUSED(baud);
} // dummy function

void set_bits_per_char(unsigned int port, uint8 bitsperchar)
{
  DEBUG_LOG(0, "Set bits/char on port %d to %d", port, bitsperchar);
  switch (bitsperchar)
  {
  case 5:
    scc_bits_per_char_mask[port] = 31;
    return;
  case 6:
    scc_bits_per_char_mask[port] = 63;
    return;
  case 7:
    scc_bits_per_char_mask[port] = 127;
    return;
  case 8:
    scc_bits_per_char_mask[port] = 255;
    return;
  default:
    DEBUG_LOG(0, "*BUG* bits/char was set to %d", bitsperchar);
    scc_bits_per_char_mask[port] = 255;
    return;
  }
}

void set_stop_bits(unsigned int port, uint8 stopbits)
{
  UNUSED(port);
  UNUSED(stopbits);
  return;
} // 0=0 no stop bits,1=1 stop bit,2=1.5 stop bits,3=2 stop bits

void disconnect_serial(int port)
{
  if (port != 0 && port != 1)
  {
    DEBUG_LOG(0, "Warning Serial port is not A/B: %d", port);
    return;
  }

  switch (port)
  {
  case 0:
    serial_b = SCC_NOTHING;
    break;
  case 1:
    serial_a = SCC_NOTHING;
    break;
    break;
  }

  scc_fn[port].write_serial_port = NULL;
  scc_fn[port].read_port_if_ready = NULL;

  return;
}

void write_serial_port_nothing(unsigned int port, char data)
{
  UNUSED(port);
  UNUSED(data);
  DEBUG_LOG(0, "wrote %02x to port %d", data, port);
  return;
}
void write_serial_port_loopbackplug(unsigned int port, char data)
{
  DEBUG_LOG(0, "wrote %02x to port %d", data, port);
  fliflo_buff_add(&SCC_READ[(!port) & 1], data & scc_bits_per_char_mask[(!port) & 1]);
}

XTIMER scc_iw_last[2] = {-1, -1}; // when each port's ImageWriter last got a byte

void write_serial_port_imagewriter(unsigned int port, char data)
{
  scc_iw_last[port & 1] = cpu68k_clocks;
  if (port)
  {
    DEBUG_LOG(0, "wrote %02x to port %d", data, port);
    if (scc_a_IW != -1)
    {
      DEBUG_LOG(0, "Write %02x to imagewriter", data);
      ImageWriterLoop(scc_a_IW, data);
    }
  }
  else
  {
    DEBUG_LOG(0, "wrote %02x to port %d", data, port);
    if (scc_b_IW != -1)
    {
      DEBUG_LOG(0, "Write %02x to imagewriter", data);
      ImageWriterLoop(scc_b_IW, data);
    }
  }
}

#ifndef __MSVCRT__

void write_serial_port_pipe(unsigned int port, char data)
{
  FILE *f = port ? scc_a_port_F : scc_b_port_F;
  unsigned char out = (unsigned char)data;
  int fd;

  if (!f)
    return;

  fd = fileno(f);

  if (fd < 0)
    return;

  // The pipe doesn't block and doesn't raise SIGPIPE: see open_serial_pipe in
  // lisaem_wx.cpp.  A byte that doesn't fit because the command isn't reading
  // is lost, as on a serial line without handshaking.
  int flags = 0;
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL; // where there is no SO_NOSIGPIPE
#endif
  if (send(fd, &out, 1, flags) != 1)
    DEBUG_LOG(0, "Could not write byte to pipe on scc port:%d", port);
}

#endif


void write_serial_port_localport(unsigned int port, char data)
{
  if (port)
  {
    DEBUG_LOG(0, "wrote %02x to port %d", data, port);
    if (serial_a == SCC_LOCALPORT)
    {
      if (scc_a_port_F)
        fputc(data, scc_a_port_F);
    }
  }
  else
  {
    DEBUG_LOG(0, "wrote %02x to port %d", data, port);
    if (serial_b == SCC_LOCALPORT)
    {
      if (scc_b_port_F)
        fputc(data, scc_b_port_F);
    }
  }
}

void write_serial_port(unsigned port, char data)
{
  DEBUG_LOG(0, "r %p %p w %p %p", SCC_READ[0].buffer, &SCC_READ[1].buffer, SCC_WRITE[0].buffer, SCC_WRITE[1].buffer);
  DEBUG_LOG(0, "SRC:port:%d", port);
  if (port)
  {
    if (serial_a == SCC_NOTHING)
      return;
    if (serial_a == SCC_LOOPBACKPLUG)
    {
      fliflo_buff_add(&SCC_READ[!port & 1], data & scc_bits_per_char_mask[port]);
      return;
    }
    if (serial_a == SCC_IMAGEWRITER)
    {
      if (scc_a_IW != -1)
        ImageWriterLoop(scc_a_IW, data);
      return;
    }

    if (serial_a == SCC_LOCALPORT)
    {
      if (scc_a_port_F)
        fputc(data, scc_a_port_F);
    }
    return;
  }
  else
  {

    if (serial_b == SCC_NOTHING)
      return;
    if (serial_b == SCC_LOOPBACKPLUG)
    {
      fliflo_buff_add(&SCC_READ[!port & 1], data & scc_bits_per_char_mask[port]);
      return;
    }
    if (serial_b == SCC_IMAGEWRITER)
    {
      if (scc_b_IW != -1)
        ImageWriterLoop(scc_b_IW, data);
      return;
    }
    if (serial_b == SCC_LOCALPORT)
    {
      if (scc_b_port_F)
        fputc(data, scc_b_port_F);
    }
  }

  return;
}

// 30157-/usr/bin/x86_64-w64-mingw32-ld: obj/z8530.o:z8530.c:(.text+0x8e9): undefined reference to `poll_telnet_serial_read'

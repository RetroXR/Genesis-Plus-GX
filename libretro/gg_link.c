/*
 * Gear-to-Gear cable carried by the frontend's link bus.
 *
 * The Game Gear's EXT connector is seven general-purpose pins (PC0-PC6), two of
 * which double as a UART. The Gear-to-Gear cable crosses them, so that what one
 * machine drives the other reads:
 *
 *    PC0 <-> PC2    PC1 <-> PC3    PC4 (TXD) <-> PC5 (RXD)    PC6 <-> PC6
 *
 * Nearly every link game uses the UART. Port $05 bits 4-5 switch it on, $03
 * takes a byte to send and $04 holds the one received; bit 0 of $05 says the
 * send buffer is full, bit 1 that a byte has arrived, bit 2 that the other
 * machine is not there, and bit 3 asks for an NMI whenever a byte arrives or the
 * far end is missing -- which is how games find out, since they poll nothing.
 * The parallel mode (Jon's Squinky Tennis) is polled and has no handshake; it is
 * carried by publishing the pins a machine drives whenever they change.
 *
 * WHAT CROSSES. Three messages. GL_PINS says which EXT pins a machine drives and
 * to what; GL_BYTE is a byte it has sent; GL_ACK says its receive buffer was
 * read, which is what empties the sender's send buffer. That last is BizHawk's
 * reading of the hardware, whose GGHawkLink runs the commercial link games: a
 * byte's send-buffer-full bit stays up until the far end has taken the byte.
 *
 * WHAT DOES NOT. A PC6 edge raising an NMI in parallel mode. A byte lands ten
 * bit times after it was written, at the rate $05 selects.
 *
 * Time is Genesis Plus GX's own master clock (15 per Z80 cycle), counted from
 * attach, so nothing needs converting. Each retro_run spans one frame, 262 (313
 * on PAL) lines of 3420 ticks, whatever the VDP does, and the Z80 stops at every
 * grant and at every message's landing tick.
 */

#include <string.h>

#include "shared.h"
#include "gg_link.h"
#include <libretro.h>

extern retro_log_printf_t log_cb;

/* At WARN, because RetroXR drops everything below it and these are the lines
 * that say whether a cable is doing anything. */
#define GL_LOG(...) do { if (log_cb) log_cb(RETRO_LOG_WARN, __VA_ARGS__); } while (0)

/* Promise four scanlines ahead.
 *
 * A byte at the fastest rate the UART offers, 4800 bps, is ten bit times: 2 ms,
 * or about 33 lines. Four lines is an eighth of that, so a byte arriving a
 * horizon late is still well inside the time it would have taken on the wire. */
#define GL_LINES 4
#define GL_HORIZON_SERIAL ((uint64_t)(GL_LINES * MCYCLES_PER_LINE))

/* ...and one line while a machine drives any EXT pin itself. Mortal Kombat
 * and Mortal Kombat II bit-bang the parallel pins -- PC0 a clock the far end
 * answers -- and give up with LINK ERROR when an answer takes four lines to come
 * back. */
#define GL_HORIZON_PINS ((uint64_t)MCYCLES_PER_LINE)

enum { GL_PINS = 1, GL_BYTE, GL_ACK };

#define GL_MSG_SIZE 8
#define GL_PENDING_MAX 32

/* Version of the link part of a state */
#define GL_STATE_VERSION 1

/* $05 */
#define SC_TXFL 0x01
#define SC_RXRD 0x02
#define SC_FRER 0x04
#define SC_INT  0x08
#define SC_ON   0x30

typedef struct
{
  uint64_t tick;
  uint8 type, data, mask;
} gl_pending_t;

static retro_environment_t environ_;
static struct retro_link_interface link_;
static int have_link_;
static retro_link_port_t *handle_;
static int attached_;

static struct retro_link_port_info port_info_;
static const struct retro_link_port_info *port_list_[2];

/* Saved with the state */
static uint64_t base_;      /* link tick at Z80 cycle 0 of this frame */
static uint64_t local_;     /* the local tick last published */
static uint64_t safe_;      /* the promise, which is never lowered */
static unsigned peers_;
static uint8 peer_out_, peer_driven_;
static uint8 last_out_, last_driven_;
static uint8 pins_published_;
static uint8 nmi_due_;
static gl_pending_t pending_[GL_PENDING_MAX];
static unsigned pending_count_;

/* Set again by every frame's first advance */
static uint64_t grant_;
static uint64_t frame_end_;

/* Which of the peer's pins each of this machine's pins is wired to. */
static const uint8 cross_[7] = { 2, 3, 0, 1, 5, 4, 6 };

static uint64_t horizon(void)
{
  return (~io_reg[2] & 0x7F) ? GL_HORIZON_PINS : GL_HORIZON_SERIAL;
}

/* The earliest tick a message sent now may be stamped at, which is also the
 * promise published at now. */
static uint64_t safe_at(uint64_t now)
{
  uint64_t t = now + horizon();
  if (t < safe_)
    t = safe_;
  safe_ = t;
  return t;
}

static uint64_t now_at(unsigned int cycles)
{
  return base_ + cycles;
}

static void wire_at(uint64_t stamp, uint8 type, uint8 data, uint8 mask)
{
  uint8 msg[GL_MSG_SIZE];

  memset(msg, 0, sizeof(msg));
  msg[0] = type;
  msg[2] = data;
  msg[3] = mask;
  link_.send_msg(handle_, stamp, RETRO_LINK_BROADCAST, msg, sizeof(msg));
}

static void wire(uint64_t now, uint8 type, uint8 data, uint8 mask)
{
  wire_at(safe_at(now), type, data, mask);
}

/* How long a byte takes down the wire: a start bit, eight data bits and a stop
 * bit at the rate $05 bits 6-7 select (4800, 2400, 1200 or 300 bps).
 *
 * This is not decoration. Faceball 2000 answers every byte from inside the NMI
 * that received it, so the two machines play ping-pong for as long as the link
 * is up; delivered a horizon after being written -- an eighth of a real byte
 * time -- the rally ran eight times too fast, and the machine that booted first
 * spent every cycle in its NMI and never drew another frame. */
static uint64_t byte_ticks(void)
{
  static const unsigned bps[4] = { 4800, 2400, 1200, 300 };
  return (uint64_t)system_clock * 10 / bps[io_reg[5] >> 6];
}

static int serial_on(void)
{
  return (io_reg[5] & SC_ON) == SC_ON;
}

static void publish_pins(uint64_t now)
{
  uint8 driven = (uint8)(~io_reg[2] & 0x7F);
  uint8 out = io_reg[1] & driven;

  if (peers_ < 2)
    return;
  if (pins_published_ && out == last_out_ && driven == last_driven_)
    return;

  last_out_ = out;
  last_driven_ = driven;
  pins_published_ = 1;
  wire(now, GL_PINS, out, driven);
}

static void apply(const gl_pending_t *msg)
{
  switch (msg->type)
  {
    case GL_PINS:
      peer_out_ = msg->data;
      peer_driven_ = msg->mask;
      break;

    case GL_BYTE:
      /* A receiver with its UART off hears nothing, as on the hardware. */
      if (serial_on())
      {
        io_reg[4] = msg->data;
        io_reg[5] |= SC_RXRD;
        if (io_reg[5] & SC_INT)
          nmi_due_ = 1;
      }
      break;

    case GL_ACK:
      io_reg[5] &= ~SC_TXFL;
      break;

    default:
      break;
  }
}

/* Applies every message that has landed by now, each at its landing tick. */
static void apply_due(uint64_t now)
{
  unsigned i = 0;

  while (i < pending_count_ && pending_[i].tick <= now)
    apply(&pending_[i++]);

  if (i)
  {
    memmove(&pending_[0], &pending_[i], sizeof(gl_pending_t) * (pending_count_ - i));
    pending_count_ -= i;
  }
}

/* Takes every message the last grant made receivable. */
static void drain(void)
{
  uint8 buf[GL_MSG_SIZE];
  uint64_t tick;

  for (;;)
  {
    size_t len = sizeof(buf);
    if (!link_.recv_msg(handle_, &tick, NULL, buf, &len))
    {
      if (!len)
        break;
      /* Too long for this cable, which never sends one */
      link_.recv_msg(handle_, NULL, NULL, NULL, NULL);
      continue;
    }
    if (len != GL_MSG_SIZE)
      continue;
    if (pending_count_ < GL_PENDING_MAX)
    {
      /* Kept in tick order: a byte is stamped a byte time out, so a pin
       * change sent after it can land before it. */
      unsigned at = pending_count_++;
      gl_pending_t *p;
      while (at > 0 && pending_[at - 1].tick > tick)
      {
        pending_[at] = pending_[at - 1];
        at--;
      }
      p = &pending_[at];
      p->tick = tick;
      p->type = buf[0];
      p->data = buf[2];
      p->mask = buf[3];
    }
    else
      GL_LOG("Gear-to-Gear: inbox full, dropping a message\n");
  }
}

static void refresh_peers(void)
{
  unsigned was = peers_;
  unsigned count = 0;
  int id = link_.peers(handle_, &count);

  if (id < 0)
    peers_ = 0;
  else if (count > 2)
  {
    /* A Gear-to-Gear cable joins two machines and nothing more. */
    GL_LOG("Gear-to-Gear: %u machines on one wire; the cable carries 2\n", count);
    peers_ = 0;
  }
  else
    peers_ = count;

  if (peers_ != was)
  {
    /* Forget the far end and say everything again. A byte in the old cable
     * will never be taken, so the send buffer it filled is emptied rather
     * than left full for ever. */
    peer_out_ = 0;
    peer_driven_ = 0;
    pins_published_ = 0;
    io_reg[5] &= ~SC_TXFL;
    if (peers_ < 2)
      pending_count_ = 0;
    GL_LOG("Gear-to-Gear: %u machine(s) on the wire, this one is %d\n", peers_, id);
  }
}

/* Publishes local and asks for as far as the promise and the frame allow. */
static void advance(uint64_t local, uint32_t *wake)
{
  uint64_t safe, request;

  if (local < local_)
    local = local_;
  local_ = local;
  safe = safe_at(local);
  request = safe < frame_end_ ? safe : frame_end_;
  if (request < local)
    request = local;
  grant_ = link_.advance(handle_, local, safe, request, wake);
  drain();
}

/* Between instructions: the messages landed by now, and the NMI they raise. */
static void service(uint64_t now)
{
  apply_due(now);
  if (nmi_due_)
  {
    nmi_due_ = 0;
    z80_set_nmi_line(ASSERT_LINE);
    z80_set_nmi_line(CLEAR_LINE);
  }
}

/* ---- hooks the core calls -------------------------------------------------- */

static void begin_hook(unsigned int span)
{
  uint32_t wake = RETRO_LINK_WAKE_MESSAGE;

  /* The frame-start advance, from the frame edge the port stands at */
  frame_end_ = base_ + span;
  local_ = base_;
  advance(base_, &wake);
  if (wake & RETRO_LINK_WAKE_TOPOLOGY)
    refresh_peers();

  /* What landed inside the last instruction of the frame before */
  service(now_at(Z80.cycles));
  publish_pins(now_at(Z80.cycles));
}

static void run_hook(unsigned int cycles)
{
  while (Z80.cycles < cycles)
  {
    uint64_t now = now_at(Z80.cycles);
    unsigned int limit = cycles;

    service(now);
    if (Z80.cycles >= cycles)
      break;

    /* Never past a grant: at one, publish it as where this machine stands
     * (an instruction finished past it counts as stopped there). */
    if (grant_ != RETRO_LINK_UNBOUNDED && now >= grant_)
      advance(grant_, NULL);

    if (grant_ != RETRO_LINK_UNBOUNDED && grant_ > now && grant_ - base_ < limit)
      limit = (unsigned int)(grant_ - base_);

    /* ...and stop where the next message lands */
    if (pending_count_ && pending_[0].tick > now && pending_[0].tick - base_ < limit)
      limit = (unsigned int)(pending_[0].tick - base_);

    z80_run(limit);
  }
  service(now_at(Z80.cycles));
}

static void frame_hook(unsigned int cycles)
{
  /* Bit 2 is NOT raised with nothing on the wire. It is a framing error: SMS
   * Power measured it "raised repeatedly" with the cable in and the far Game Gear
   * switched OFF, which pulls the receive line low. With no cable the line idles
   * high and nothing fires, which is what the stock core gives -- and raising it
   * anyway (BizHawk's reading) hangs Streets of Rage at boot, whose NMI handler
   * never expected a storm with no lead in. The bus cannot tell "no cable" from
   * "far end off", so both read as no cable. */
  io_reg[5] &= ~SC_FRER;

  /* The frame-end publish, at the frame-end tick even when the last
   * instruction ran past it */
  frame_end_ = base_ + cycles;
  local_ = frame_end_;
  if (safe_ < frame_end_)
    safe_ = frame_end_;
  grant_ = link_.advance(handle_, frame_end_, safe_, frame_end_, NULL);
  drain();
  base_ = frame_end_;
}

static void write_hook(unsigned int offset, unsigned int data)
{
  uint64_t now = now_at(Z80.cycles);
  (void)data;

  switch (offset)
  {
    case 1:
    case 2:
      publish_pins(now);
      break;

    case 3:
      if (serial_on() && peers_ >= 2)
      {
        uint64_t lands = now + byte_ticks();
        uint64_t safe = safe_at(now);
        io_reg[5] |= SC_TXFL;
        wire_at(lands > safe ? lands : safe, GL_BYTE, io_reg[3], 0);
      }
      break;

    default:
      break;
  }
}

static unsigned int read_hook(unsigned int offset, unsigned int value)
{
  uint64_t now = now_at(Z80.cycles);
  uint8 in = 0;
  int p;

  apply_due(now);

  switch (offset)
  {
    case 1:
      /* Inputs read the far end through the crossed wiring; a pin nobody
       * drives floats high, which is what the port read already gave. */
      for (p = 0; p < 7; p++)
      {
        uint8 q = cross_[p];
        if (!(peer_driven_ & (1 << q)) || (peer_out_ & (1 << q)))
          in |= (uint8)(1 << p);
      }
      /* Bit 7 is no pin at all and reads high. Pete Sampras Tennis finds its
       * partner by waiting for $01 to read exactly CF (and the answer F0), bit 7
       * included; the core returns the latch there, 0 after a reset, so the two
       * could never match. Only while cabled, so a machine with no lead in reads
       * exactly what the stock core gives. */
      value = (value & ~(io_reg[2] & 0x7F)) | (in & io_reg[2] & 0x7F);
      return peers_ >= 2 ? (value | 0x80) : value;

    case 4:
      if (serial_on() && (io_reg[5] & SC_RXRD))
      {
        io_reg[5] &= ~SC_RXRD;
        if (peers_ >= 2)
          wire(now, GL_ACK, 0, 0);
      }
      return io_reg[4];

    case 5:
      return io_reg[5];

    default:
      return value;
  }
}

/* ---- state ------------------------------------------------------------------ */

static void put8(unsigned char **s, uint8 v) { *(*s)++ = v; }
static void put64(unsigned char **s, uint64_t v)
{
  int i;
  for (i = 0; i < 8; i++)
    *(*s)++ = (unsigned char)(v >> (8 * i));
}
static uint8 get8(unsigned char **s) { return *(*s)++; }
static uint64_t get64(unsigned char **s)
{
  uint64_t v = 0;
  int i;
  for (i = 0; i < 8; i++)
    v |= (uint64_t)*(*s)++ << (8 * i);
  return v;
}

static int save_hook(unsigned char *state)
{
  unsigned char *s = state;
  unsigned i;

  put8(&s, GL_STATE_VERSION);
  put64(&s, base_);
  put64(&s, local_);
  put64(&s, safe_);
  put8(&s, (uint8)peers_);
  put8(&s, peer_out_);
  put8(&s, peer_driven_);
  put8(&s, last_out_);
  put8(&s, last_driven_);
  put8(&s, pins_published_);
  put8(&s, nmi_due_);
  put8(&s, (uint8)pending_count_);
  for (i = 0; i < GL_PENDING_MAX; i++)
  {
    /* only the messages still to land, zeros after them */
    gl_pending_t none = { 0, 0, 0, 0 };
    const gl_pending_t *p = i < pending_count_ ? &pending_[i] : &none;
    put64(&s, p->tick);
    put8(&s, p->type);
    put8(&s, p->data);
    put8(&s, p->mask);
  }
  return (int)(s - state);
}

static int load_hook(unsigned char *state)
{
  unsigned char *s = state;
  unsigned i;

  if (get8(&s) != GL_STATE_VERSION)
    return 1;
  base_ = get64(&s);
  local_ = get64(&s);
  safe_ = get64(&s);
  peers_ = get8(&s);
  peer_out_ = get8(&s);
  peer_driven_ = get8(&s);
  last_out_ = get8(&s);
  last_driven_ = get8(&s);
  pins_published_ = get8(&s);
  nmi_due_ = get8(&s);
  pending_count_ = get8(&s);
  if (pending_count_ > GL_PENDING_MAX)
    pending_count_ = GL_PENDING_MAX;
  for (i = 0; i < GL_PENDING_MAX; i++)
  {
    pending_[i].tick = get64(&s);
    pending_[i].type = get8(&s);
    pending_[i].data = get8(&s);
    pending_[i].mask = get8(&s);
  }
  return (int)(s - state);
}

/* ---- libretro side ---------------------------------------------------------- */

void gg_link_init(retro_environment_t environ_cb)
{
  environ_ = environ_cb;
  have_link_ = 0;
  memset(&link_, 0, sizeof(link_));
}

void gg_link_start(void)
{
  if (attached_ || !environ_)
    return;
  if (system_hw != SYSTEM_GG && system_hw != SYSTEM_GGMS)
    return;

  /* The port list, at this game's master clock */
  memset(&port_info_, 0, sizeof(port_info_));
  port_info_.port = 0;
  port_info_.protocol_id = RETRO_LINK_PROTOCOL_GG_EXT;
  port_info_.desc = "Gear-to-Gear cable";
  port_info_.clock_rate = (uint64_t)system_clock;
  port_info_.max_ports = 2;
  port_list_[0] = &port_info_;
  port_list_[1] = NULL;

  memset(&link_, 0, sizeof(link_));
  link_.interface_version = RETRO_LINK_INTERFACE_VERSION;
  link_.ports = port_list_;
  link_.flags = 0;
  have_link_ = environ_(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &link_)
      && link_.interface_version >= 1;
  if (!have_link_)
    return;

  handle_ = link_.attach(0, RETRO_LINK_PROTOCOL_GG_EXT, (uint64_t)system_clock);
  if (!handle_)
  {
    GL_LOG("Gear-to-Gear: the frontend refused the EXT port\n");
    return;
  }

  attached_ = 1;
  base_ = local_ = safe_ = frame_end_ = 0;
  grant_ = RETRO_LINK_UNBOUNDED;
  peers_ = 0;
  peer_out_ = peer_driven_ = 0;
  last_out_ = last_driven_ = 0;
  pins_published_ = 0;
  nmi_due_ = 0;
  pending_count_ = 0;
  memset(pending_, 0, sizeof(pending_));
  refresh_peers();

  gg_link_begin = begin_hook;
  gg_link_run = run_hook;
  gg_link_frame = frame_hook;
  gg_link_write = write_hook;
  gg_link_read = read_hook;
  gg_link_save = save_hook;
  gg_link_load = load_hook;
  GL_LOG("Gear-to-Gear: attached, %u machine(s) on the wire\n", peers_);
}

void gg_link_stop(void)
{
  gg_link_begin = NULL;
  gg_link_run = NULL;
  gg_link_frame = NULL;
  gg_link_write = NULL;
  gg_link_read = NULL;
  gg_link_save = NULL;
  gg_link_load = NULL;

  if (!attached_)
    return;
  link_.detach(handle_);
  handle_ = NULL;
  attached_ = 0;
  peers_ = 0;
}

void gg_link_reset(void)
{
  /* The reset button: the ticks carry on, messages for this machine still
   * land, and its pins are said again once the reset has cleared them. */
  pins_published_ = 0;
  nmi_due_ = 0;
}

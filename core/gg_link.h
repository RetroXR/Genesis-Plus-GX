/*
 * Hooks through which a frontend carries the Game Gear's EXT port (the
 * Gear-to-Gear cable). All NULL unless a frontend installs them, so a build
 * without a link driver runs exactly as before.
 */
#ifndef _GG_LINK_H_
#define _GG_LINK_H_

/* Start of a Master System / Game Gear frame, with the master cycles it spans. */
extern void (*gg_link_begin)(unsigned int span);

/* Runs the Z80 to the given master cycle of the frame, as z80_run does,
 * stopping wherever the link needs it to. */
extern void (*gg_link_run)(unsigned int cycles);

/* End of the frame, with the master cycles it ran. */
extern void (*gg_link_frame)(unsigned int cycles);

/* After a write to Game Gear port $00-$06 has landed in io_reg. */
extern void (*gg_link_write)(unsigned int offset, unsigned int data);

/* A read of Game Gear port $00-$06: given what the core would return, returns
 * what the far end makes of it. */
extern unsigned int (*gg_link_read)(unsigned int offset, unsigned int value);

/* The link driver's part of a state: bytes written or read, 0 for none. */
extern int (*gg_link_save)(unsigned char *state);
extern int (*gg_link_load)(unsigned char *state);

#define gg_z80_run(c) do { if (gg_link_run) gg_link_run(c); else z80_run(c); } while (0)

#endif

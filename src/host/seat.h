#ifndef HOST_SEAT_H
#define HOST_SEAT_H
/*
 * host/seat.h — §multi on bare metal: one screen, one keyboard and one mouse for all the programs that run
 * (docs/host/DESIGN-MULTI-MACHINE.md §5.3).  Each machine and the Manager is a process; exactly one has «the seat».
 *
 * · appliance-init starts one program.  seat_supervise() makes that process the parent of everything (a child subreaper) and
 *   carries on in a child: it learns of every end from waitpid, decides who has the screen next (§2 of the design) and ends
 *   when nothing runs any more — appliance-init then turns the computer off, as it always did.
 * · The seat goes from hand to hand on the presenter threads: the one that has it lets go of the display and the input, then
 *   names the next one in the table (runreg); that one lights its own picture.  Nobody else touches either.
 * · A window on a desktop has none of this: seat_on() is FALSE and seat_mine() always TRUE.
 */
#include <efi.h>

void    seat_supervise(void);               /* main(), before anything else.  Returns in the program; the supervisor never does */
void    seat_start(void);                   /* main(), after runreg_enter */
BOOLEAN seat_on(void);                      /* this run shares the computer with others that way */
BOOLEAN seat_mine(void);                    /* the screen and the input are this program's */
BOOLEAN seat_others(void);                  /* some other program runs */

void    seat_tick(void);                    /* the presenter, every poke */
void    seat_go(UINT32 pid);                /* give the seat to that program (any thread; done on the next tick) */
void    seat_quit(void);                    /* this program is about to end: the next one lights up first */

/* A new program gets the seat from its first moment (the presenter only): _before lets go of the display, _child runs in the
 * new process before its exec, _failed takes everything back. */
void    seat_spawn_before(void);
void    seat_spawn_child(void);
void    seat_spawn_failed(void);
int     seat_supervisor_pid(void);          /* its CPU set is the one a fresh program starts with */

void    seat_note_button(void);             /* tells the others whether this machine's OS knows its power button (each tick) */
void    seat_power_button(void);            /* press this machine's own (RUN_REQ_BUTTON; a desktop window too) */

void    seat_thumb(BOOLEAN now);            /* keep this program's small picture fresh while a switcher is open */

/* the backends' part (host/drm.c · host/evdev.c; weak no-ops elsewhere) */
void    host_seat_release(void);
BOOLEAN host_seat_acquire(void);            /* FALSE = not yet */
BOOLEAN host_seat_stale(void);              /* its display device is gone: the program starts again on the new one */
void    host_input_seat(BOOLEAN on);
#endif

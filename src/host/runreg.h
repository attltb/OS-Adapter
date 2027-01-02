#ifndef HOST_RUNREG_H
#define HOST_RUNREG_H
/*
 * host/runreg.h — §multi: which machines run on this computer right now (docs/host/DESIGN-MULTI-MACHINE.md).
 *
 * A machine is a process, and a machine that resets swaps its process image — so «is it running» is a small table every one
 * of our programs of this user maps: one slot per machine folder, live while its process is.  On Linux the pid and its start
 * time survive the execv of a reset; on Windows the new process takes the slot over from the one it replaces.
 * The Manager asks a machine through its slot too (come to the front · turn off): no signal, no socket, the same on both.
 * No table (no runtime folder) = nothing runs and nothing can be asked: each machine works as if it were alone.
 *
 * (no efi.h types: host/win/cpu_pin_win.c includes it next to <windows.h>)
 */
#include <stdint.h>

typedef enum { RUN_NOT = 0, RUN_ON, RUN_ENDED, RUN_DIED } run_state_t;   /* ENDED = turned off · DIED = gone without that */
enum { RUN_REQ_NONE = 0, RUN_REQ_SHOW, RUN_REQ_OFF, RUN_REQ_BUTTON };   /* BUTTON = the power button: the guest's OS turns itself off */

/* the machine's side */
void     runreg_enter(const char *dir);              /* this process runs the machine in `dir` */
void     runreg_resetting(void);                     /* about to swap the image (it lets go of its disks for a moment) */
void     runreg_leave(void);                         /* turned off — not a crash */
int      runreg_take_request(void);                  /* RUN_REQ_* asked since the last call */
void     runreg_set_core(int core);                  /* the core its virtual CPU has (-1 = none) */
void     runreg_set_wheel(int core);                 /* Windows: the timer wheel's core (cpu_pin_win.c) */
uint64_t runreg_other_wheels(void);
/* §multi-cores — whose machine the user works with (bare metal: the one that has the screen · a desktop: the window with the
 * focus).  EQUAL = nobody's: alone, the Manager's or another program's.  Used by the core pinning (cpu_pin.c). */
enum { RUN_ROLE_EQUAL = 0, RUN_ROLE_FRONT, RUN_ROLE_BACK };
int      runreg_role(void);
void     runreg_focus(int on);                       /* a desktop: this machine's window got (lost) the focus */
int      runreg_machines(void);                      /* the machines that run, this one too */
void     runreg_set_load(uint32_t percent, int lends);   /* what its threads but the virtual CPU use (100 = one core) · it lends its core */
uint64_t runreg_lent_cores(void);                    /* bit n = core n, the virtual CPU's of a machine that lends it */
uint32_t runreg_front_load(void);                    /* the front machine's */
uint64_t runreg_front_core(void);                    /* its virtual CPU's core as a bit (0 = none) */
uint64_t runreg_other_cores(void);                   /* bit n = another running machine's virtual CPU has core n */
int      runreg_claim_mac(const uint8_t mac[6]);     /* 1 = ours · 0 = another running machine has it */

/* the Manager's side */
void        runreg_add(const char *dir, uint32_t pid);   /* a machine just started: its slot from the first moment */
run_state_t runreg_state(const char *dir, uint32_t *pid);
int         runreg_any(int resetting);               /* a machine runs (resetting = 1: one is in the middle of a reset) */
int         runreg_request(const char *dir, int req);
/* the running machine that has this disk of the computer («/dev/sdb» · «\\.\PhysicalDrive2»): 1 + its folder's name */
int         runreg_disk_user(const char *disk, char *who, int cap);

/* §multi, stage 2 — bare metal: the programs share one screen (host/seat.c).  Here is what they know of each other. */
#define RUN_THUMB_W 640
#define RUN_THUMB_H 480
typedef struct {
    uint32_t pid, mru, button;                       /* button: 1 = pressed · 2 = its OS does not know it (DOS) */
    int      knows;                                  /* its OS turns itself off at the power button (runreg_knows_button) */
    int      manager;
    int      busy;                                   /* the Manager: RUN_BUSY_* — not to be closed over its head */
    char     name[64];                               /* the machine folder's name */
} run_prog_t;
enum { RUN_BUSY_NO = 0, RUN_BUSY_WORK, RUN_BUSY_SETUP };        /* it writes something (a new machine, a copy …) · it has a Setup open */
enum { RUN_OFF_NO = 0, RUN_OFF_WAIT, RUN_OFF_ASK, RUN_OFF_LAST };  /* «Power Off Computer»: buttons pressed, waiting · some did not end: ask · told to end */

void     runreg_enter_manager(const char *dir);      /* this process is the Manager (or a Setup it opened) */
int      runreg_manager_there(const char *dir, uint32_t *pid);   /* another process is that Manager (one on its way out is waited for) */
void     runreg_note_setup(const char *dir);         /* … and it has this machine's Setup open (NULL = none) */
void     runreg_busy(int on);                        /* … it writes something */
int      runreg_in_setup(const char *dir);           /* the Manager has that machine's Setup open */
int      runreg_programs(run_prog_t *out, int cap);  /* everything that runs, the most recently used first */
uint32_t runreg_front(void);                         /* the program that has the screen (its pid) */
void     runreg_set_front(uint32_t pid);
int      runreg_alive(uint32_t pid);                 /* runs and is not on its way out */
int      runreg_running(void);                       /* how many still exist (the ones on their way out too) */
void     runreg_reset(void);                         /* the supervisor's start: an empty table */
void     runreg_set_lit(uint32_t pid);               /* its picture is on the screen now */
uint32_t runreg_lit(void);
void     runreg_tell(uint32_t pid, const char *say, int bad, int open_switcher);  /* shown when it has the screen */
int      runreg_told(char *say, int cap, int *bad, int *open_switcher);           /* this program's, once */
int      runreg_ended(uint32_t pid, char *name, int cap, int *manager);           /* 1 = turned off · 0 = died · -1 = not one of ours */
int      runreg_button(uint32_t pid);                /* press its power button */
void     runreg_knows_button(int on);                /* this machine's OS took over the power button (ACPI's SCI_EN) — kept up to date */
int      runreg_button_known(uint32_t pid);
void     runreg_button_state(int st);                /* this machine's answer */
int      runreg_ask_off(uint32_t pid);               /* RUN_REQ_OFF by pid */
int      runreg_off_stage(uint64_t *t0_ms);
void     runreg_set_off_stage(int st, uint64_t t0_ms);
void     runreg_peek(uint64_t now_ms);               /* somebody looks at the small pictures: keep them fresh */
uint64_t runreg_peeked(void);
uint32_t *runreg_thumb(uint32_t pid);                /* RUN_THUMB_W x RUN_THUMB_H · NULL = there is none */
uint32_t runreg_thumb_gen(uint32_t pid);
void     runreg_thumb_done(void);                    /* this program's picture is new */
void     runreg_drop_disk(const char *path);         /* … not any more */
int      runreg_claim_disk(const char *path);        /* a physical disk for this machine: 1 = ours · 0 = another machine has it */

/* §multi-usb — who gets a USB device: every machine says for each one that is here what it wants (guest/usb/usb_auto.c), and a
 * machine in the back takes one only when all that were used after it do not want it.  Nobody takes what another one has. */
typedef struct { uint64_t key; uint32_t st; } run_usb_t;
enum { RUN_USB_NO = 1, RUN_USB_WANT, RUN_USB_KEEP, RUN_USB_HAS };  /* KEEP = not in its guest, but it uses a file on it */
enum { RUN_USB_UP = 1, RUN_USB_LISTS, RUN_USB_COM };               /* started: no USB ports · says it of every device · no USB ports, but takes serial adapters */
enum { RUN_TURN_YES = 0, RUN_TURN_WAIT, RUN_TURN_HELD };
#define RUN_USB_MAX 64
void     runreg_usb_say(int up, const run_usb_t *v, int n);
int      runreg_usb_turn(uint64_t key, uint64_t com, char *who, int cap);   /* com: the same device as a serial adapter (0 = it is none) · who has it */
uint32_t runreg_usb_gen(void);                       /* changes when an answer, the front or who runs did */
void     runreg_usb_wake(void);
uint32_t runreg_prefs(int saved);                    /* the user's settings (pref_cfg.h): saved = 1: they changed · how often that happened */
int      runreg_volume(int set);                     /* the computer's volume, shared: percent | 256 = muted · set < 0 = only read · -1 = nobody set it */
#endif

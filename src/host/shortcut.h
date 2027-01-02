#ifndef HOST_SHORTCUT_H
#define HOST_SHORTCUT_H
/*
 * host/shortcut.h — §shortcut (2027-01-02 user): a machine's own entry on the desktop OS, made from its page in the remote
 * Manager.  It runs the Manager's launcher with --start <machine> (ui_manager.c §mgr-start): the machine's window, no Manager.
 *   Windows  = a shortcut on the desktop (host/win/shortcut_win.c)
 *   Linux    = an entry in the applications list, ~/.local/share/applications (host/shortcut.c)
 * The Manager changes the ones it made when it renames a machine and takes them away when it removes one.  One the user
 * moved or copied elsewhere is the user's: it says «There is no machine named …» when its machine is gone.
 */
int  shortcut_make(const char *install, const char *machine, char *err, int cap);          /* 1 = made (or made again) · 0 = err says why */
void shortcut_rename(const char *install, const char *from, const char *to);
void shortcut_drop(const char *install, const char *machine);
#endif

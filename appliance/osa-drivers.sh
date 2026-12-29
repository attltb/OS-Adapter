#!/bin/busybox sh
# osa-drivers — §host-drivers: the user's own host drivers, kept in the install folder (2026-12-25 user).
#
#   <install folder>/drivers/          *.ko, in any sub-folder — built for our kernel
#   <install folder>/drivers/firmware/ what those (or our own drivers) ask for, laid out as in /lib/firmware
#
#   osa-drivers         (the Manager's terminal, Ctrl+T) load now what is not loaded yet
#   osa-drivers boot    appliance-init, on every boot that has the folder
#
# The files are put there once; a boot only loads them.  What went wrong is said on the Manager's list ($NOTE — ui_manager.c);
# all of it is in $LOG until the power goes.
# A driver that takes the computer down must not do it on every boot: <x>.ko.loading stands next to the module while it goes
# in, and a boot that finds one skips that module — until the .ko is replaced, the mark is deleted, or osa-drivers is run by hand.
BB=/bin/busybox
D="$OSA_INSTALL/drivers"
LOG=/run/osa-drivers.log
NOTE=/run/osa-drivers.note
[ -n "$OSA_INSTALL" ] && [ -d "$D" ] || { [ "$1" = boot ] || echo "There is no $D folder."; exit 0; }
$BB mkdir -p /run /lib/firmware
KREL=$($BB uname -r)
bad=
say()  { echo "$*"; echo "$*" >> "$LOG"; [ -z "$BOOT" ] || echo "osa-drivers: $*" > /dev/kmsg; }
fail() { say "$1: $2"; bad="$bad${bad:+; }$1: $2"; }
BOOT=; [ "$1" = boot ] && BOOT=1

# the kernel looks in /lib/firmware/updates before /lib/firmware by itself
[ -d "$D/firmware" ] && [ ! -e /lib/firmware/updates ] && $BB ln -s "$D/firmware" /lib/firmware/updates

loaded() { $BB grep -q "^$(echo "$1" | $BB tr - _) " /proc/modules; }

LIST=/run/osa-drivers.$$ ; : > "$LIST"
$BB find "$D" -type f -name '*.ko.[gxz]*' | while IFS= read -r f; do echo "${f##*/}"; done > "$LIST.z"
while IFS= read -r n; do fail "$n" "compressed - unpack it to a .ko"; done < "$LIST.z"
$BB find "$D" -type f -name '*.ko' | $BB sort > "$LIST.all"
while IFS= read -r f; do
    n=${f##*/}
    loaded "${n%.ko}" && { [ -n "$BOOT" ] || say "$n: already loaded"; continue; }
    if [ -n "$BOOT" ] && [ -e "$f.loading" ] && [ ! "$f" -nt "$f.loading" ]; then
        fail "$n" "skipped, the computer stopped while loading it last time"; continue
    fi
    v=$($BB modinfo -F vermagic "$f" 2>/dev/null); v=${v%% *}
    if [ -z "$v" ]; then fail "$n" "not a kernel module"; continue; fi
    if [ "$v" != "$KREL" ]; then fail "$n" "built for kernel $v, this one is $KREL"; continue; fi
    # what it needs of ours; one of its own neighbours comes by the passes below
    for m in $($BB modinfo -F depends "$f" 2>/dev/null | $BB tr ',' ' '); do $BB modprobe "$m" 2>/dev/null; done
    echo "$f" >> "$LIST"
done < "$LIST.all"

# passes over what is left, as long as one goes in: a module may need another one of these
while [ -s "$LIST" ]; do
    more=; : > "$LIST.left"; : > "$LIST.err"
    while IFS= read -r f; do
        n=${f##*/}
        echo x | $BB dd of="$f.loading" conv=fsync 2>/dev/null      # (a read-only volume: no mark)
        if e=$($BB insmod "$f" 2>&1); then say "$n: loaded"; more=1
        else echo "$f" >> "$LIST.left"; echo "$n|${e##*\': }" >> "$LIST.err"; fi
        $BB rm -f "$f.loading" 2>/dev/null
    done < "$LIST"
    $BB mv "$LIST.left" "$LIST"
    [ -n "$more" ] || break
done
[ -s "$LIST" ] && while IFS='|' read -r n e; do fail "$n" "$e"; done < "$LIST.err"
$BB rm -f "$LIST" "$LIST".*
if [ -n "$BOOT" ] && [ -n "$bad" ]; then echo "Drivers folder - $bad." > "$NOTE.new"; $BB mv "$NOTE.new" "$NOTE"; fi
$BB sync &      # the marks' removal, on the disk too
[ -z "$bad" ]

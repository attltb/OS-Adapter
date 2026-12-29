# tools/repro-ini.awk — turn a base experiment .ini into a repro .ini.
#
# Shared by tools/make-repro.sh (our-app snapshots), tools/make-repro-86box.sh (86Box snapshots),
# tools/import-86box-disk.sh and tools/promote-master.sh.  They differ in where the state comes from, but the
# .ini surgery is the same (docs/oracle/DESIGN-EXPERIMENT-INI.md for the form):
#
#   [experiment]  name/description  -> the repro's
#   [<cdisk>]     the guest's C: image: image=/size_mb=/blank_style= collapse into image=<master>
#   [machine]     gains initial_state=, and what A: holds when given
#
# Everything else — the drive slots, ram, cpu_model, the devices — is carried through verbatim, which is the point:
# the repro must run the SAME machine the state was captured on.
#
# Variables (all required unless noted):
#   header  literal text emitted before the first section (the ORIGIN block).
#           Newlines must already be embedded; nothing is added.
#   name    [experiment] name=
#   desc    [experiment] description=
#   cdisk   the C: image section (disk.c)
#   img     master image path for image=
#   snap    initial_state= value (ini-dir-relative) ("" = omit: a cold-boot repro built from a disk alone;
#           an empty initial_state would fail make-machine-dir's path lookup)
#   floppy  optional: what is in A: — `<asset>:/<file>` ("" = A: starts empty)
#   promote optional, 1 = tools/promote-master.sh: a cold-boot disk, no
#           snapshot.  What the ini has in A: is the machine's own (kept as is),
#           only initial_state= is dropped (a snapshot of the install run would
#           not match the promoted disk).
#
# ★Why the C: rule collapses THREE keys rather than replacing image=:
#   a base .ini may describe its C: either as an existing file (image) or as a
#   blank one (size_mb/blank_style).  Matching only image= left `size_mb`
#   standing when fed an install .ini, and emitted a repro that boots a BLANK
#   disk with the snapshot laid over it — the install-in-progress silently gone.

function flush_main() {
    if (in_main && !done_main) {
        if (floppy != "" && !done_floppy) print "floppy_a = 3.5_hd " floppy
        if (snap != "") print "initial_state = " snap
        done_main = 1
    }
}

# Drop the base .ini's header comment block; emit the caller's instead.
!started && /^\[/ { started = 1; printf "%s", header }
!started { next }

/^\[/ {
    flush_main()
    sec = $0; gsub(/[][]/, "", sec)
    in_exp  = (sec == "experiment")
    in_c    = (sec == cdisk)
    in_main = (sec == "machine")
    print; next
}

# Place the [machine] additions right after its last key, before the blank line that ends the section.
in_main && main_key && !done_main && /^[[:space:]]*$/ { flush_main() }
in_main && /=/ && !/^[[:space:]]*;/ { main_key = 1 }

in_exp && /^[[:space:]]*name[[:space:]]*=/        { print "name        = " name; next }
in_exp && /^[[:space:]]*description[[:space:]]*=/ { print "description = " desc; next }

in_c && /^[[:space:]]*(image|size_mb|blank_style)[[:space:]]*=/ {
    if (!done_c) { print "image = " img; done_c = 1 }
    next
}

in_main && /^[[:space:]]*initial_state[[:space:]]*=/ { next }
in_main && !promote && /^[[:space:]]*floppy_a[[:space:]]*=/ {
    # `floppy_a = <kind> <what is in it>` — the kind is the machine's, the contents the repro's
    match($0, /=[[:space:]]*/); head = substr($0, 1, RSTART + RLENGTH - 1)
    split(substr($0, RSTART + RLENGTH), w, /[[:space:]]+/)
    print head w[1] (floppy != "" ? " " floppy : ""); done_floppy = 1
    next
}

{ print }
END { flush_main() }

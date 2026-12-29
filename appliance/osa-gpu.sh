#!/bin/sh
# appliance/osa-gpu.sh — bring the real-HW GPU drivers up (installed as /etc/osa-gpu.sh).
#
# Sourced by /init (appliance-init), which runs both phases at boot — and run by the
# VMM when a machine starts from the OS Adapter Manager (§mgr-no-gpu, 2026-11-24): the
# Manager boot leaves the GPU alone and draws on the firmware's screen (the monitor the
# firmware and GRUB were on, no blank while a driver takes the screen over), so the
# first machine it starts has to load the drivers itself:
#     BOOTD=<install>/boot GPU_PENDING=/run/osa-gpu-probed /bin/busybox sh -c '. /etc/osa-gpu.sh; osa_gpu_all'
# The phases are moved here unchanged from appliance-init (their notes are below).
BB=${BB:-/bin/busybox}
GPU_PENDING=${GPU_PENDING:-/run/osa-gpu-probed}
type stamp >/dev/null 2>&1 || stamp() {
    read _up _ < /proc/uptime 2>/dev/null
    echo "osa-init t=${_up}s $*" > /dev/kmsg 2>/dev/null
    echo "[init] t=${_up}s $*"
}

# ---- phase A: i915 (no firmware from the disk) — see appliance-init's phase A note ----
osa_gpu_phase_a() {
    (
        if $BB modprobe i915 2>/dev/null; then _r="loaded"; else _r="absent/failed"; fi
        read _up _ < /proc/uptime 2>/dev/null
        echo "osa-init t=${_up}s gpu(early): i915 $_r" > /dev/kmsg 2>/dev/null
        echo "[init] t=${_up}s gpu(early): i915 $_r"
    ) &
    stamp "gpu phase A started (i915, in parallel with the disk poll)"
}

# ---- phase B: the drivers whose firmware is on the install volume (OSAGPU.SQF) ----
gpu_probed_done() { : > "$GPU_PENDING" 2>/dev/null; }

gpu_bringup() {
    case "${OSA_NO_GPU:-}" in
        1|y|Y|yes|true)
            echo "[init] OSA_NO_GPU set — skipping real-HW GPU drivers (firmware framebuffer only)"
            gpu_probed_done
            return 0
            ;;
    esac
    [ -f "$BOOTD/OSAGPU.SQF" ] || {
        echo "[init] no $BOOTD/OSAGPU.SQF — firmware-backed GPU drivers unavailable"
        gpu_probed_done
        return 0
    }
    $BB mkdir -p /gpu
    if ! $BB mount -t squashfs -o ro,loop "$BOOTD/OSAGPU.SQF" /gpu 2>/dev/null; then
        echo "[init] WARN: OSAGPU.SQF mount failed — no firmware for amdgpu/nouveau/radeon"
        gpu_probed_done
        return 0
    fi

    # Point the firmware loader at the image BEFORE any driver probes.
    # firmware_class.path is a search path the loader consults ahead of
    # the built-in /lib/firmware, and it is writable at runtime — which
    # is what lets the blobs live off-initramfs at all.  Setting it after
    # a modprobe would be too late: the driver requests its firmware
    # during probe, and a miss there is fatal to that driver for good.
    if [ -w /sys/module/firmware_class/parameters/path ]; then
        echo -n /gpu/lib/firmware > /sys/module/firmware_class/parameters/path
    else
        echo "[init] WARN: firmware_class.path not writable — amdgpu/nouveau will not init"
    fi

    # The modules are in the initramfs (phase A needs them before any disk
    # is up), so /lib/modules/$(uname -r) is already the real tree and
    # modprobe resolves amdgpu's helper chain from its modules.dep directly.
    # Only the firmware had to wait for META.

    # Probe the three in PARALLEL, and let the ones with no matching PCI
    # device do nothing.  Sequentially, an Intel machine spent 0.46 s
    # loading amdgpu before i915 was even attempted — measured on hardware,
    # and pure waste on every machine that is not AMD.  Running them at once
    # costs nothing and removes the ordering question entirely, which is
    # better than answering it with a vendor table of our own beside the one
    # every driver already has.
    #
    # Take the kernel console off the VT before any of them probes.
    #
    # fbcon is useful exactly once: it shows the boot log on the firmware
    # framebuffer from ~270 ms until amdgpu tears that framebuffer down.
    # What happens after is the problem — fbcon re-binds to the GPU's new
    # fbdev and then paints, or does not, unpredictably from one boot to
    # the next.  Chased at length: every test the kernel applies before
    # drawing (fb0.state, KDGETMODE, the VT binding) reads identical in
    # boots that paint and boots that never do, so nothing here can make
    # it reliable.
    #
    # An appliance that shows a kernel log on some boots and not others is
    # worse than one that never does — you cannot trust a diagnostic that
    # might simply be absent.  So end it deterministically: unbind, and no
    # console output reaches any screen from here on, on every boot alike.
    # Our own display takes over shortly afterwards regardless.
    #
    # Costs ~200 ms of boot log at the tail: it now stops here rather than
    # when amdgpu removes the framebuffer.  Unbinding after the probe
    # instead would recover that, and reintroduce the race it exists to
    # remove.
    for _vt in /sys/class/vtconsole/vtcon*; do
        [ -r "$_vt/name" ] || continue
        case "$($BB cat "$_vt/name" 2>/dev/null)" in
            *"frame buffer"*)
                # Report through stamp(), i.e. via /dev/kmsg as well as the
                # console.  A plain echo would go to the console ALONE — and
                # the console is precisely what this unbind takes away, so
                # the result would be written to the channel it destroys and
                # never reach the exportable Host Log.  That already happened
                # once: the hardware logs carried no trace of this step and
                # its outcome had to be guessed at.
                #
                # And read the value back rather than trusting the write.
                # A successful write is not a successful unbind; the kernel
                # can refuse, and "bind=1" afterwards is the only honest way
                # to find out.
                echo 0 > "$_vt/bind" 2>/dev/null
                _b=$($BB cat "$_vt/bind" 2>/dev/null)
                stamp "gpu: fbcon ${_vt##*/} bind=${_b:-?} after unbind"
                ;;
        esac
    done
    unset _vt _b

    # In the background, so /init can exec the VMM rather than holding the
    # boot behind a probe.  The subshell outlives the exec — it is a separate
    # process and the VMM simply becomes its parent.
    #
    # Reports go to BOTH the console and kmsg, the way stamp() does: the VMM
    # dumps kmsg at its first display acquire, and on a machine where these
    # land after that, a kmsg-only line is invisible in exactly the window it
    # describes.  On bare metal this is the diagnostic that says whether the
    # driver bound at all, and missing it costs a USB-write-and-walk.
    (
        for drv in amdgpu nouveau radeon; do
            (
                if $BB modprobe "$drv" 2>/dev/null; then _r="loaded"; else _r="absent/failed"; fi
                read _up _ < /proc/uptime 2>/dev/null
                echo "osa-init t=${_up}s gpu: $drv $_r" > /dev/kmsg 2>/dev/null
                echo "[init] t=${_up}s gpu: $drv $_r"
            ) &
        done
        wait
        # Release the VMM's wait BEFORE the closing stamp: if nothing bound,
        # it should fall back to the firmware framebuffer now rather than
        # after the logging.
        gpu_probed_done
        read _up _ < /proc/uptime 2>/dev/null
        echo "osa-init t=${_up}s gpu drivers probed" > /dev/kmsg 2>/dev/null
        echo "[init] t=${_up}s gpu drivers probed"
    ) &
    echo "[init] gpu: probing amdgpu/nouveau/radeon in background (i915 went in phase A)"
}

# Both phases — the Manager's deferred bring-up (a machine it started).
osa_gpu_all() {
    $BB mkdir -p /run
    $BB rm -f "$GPU_PENDING"
    osa_gpu_phase_a
    gpu_bringup
}

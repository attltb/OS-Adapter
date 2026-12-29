# Contributing

Set up and build as in the [README](README.md), then come back here. Most design documents and many code comments are in Korean; issues and pull
requests are welcome in English or Korean.

## Run a machine

An *experiment* is one small `.ini` file that describes a guest PC. Every runner reads the same file.

```bash
make new CONFIG=experiments/ini/usb/auto-cd.ini         # in a window
tools/prun.sh start experiments/ini/freedos/default.ini # without a window, for scripts
tools/prun.sh shot screen.png                           # what the guest shows now
tools/prun.sh key enter                                 # press a key
tools/prun.sh stop
```

- Every run starts from the disks the ini names. What the guest wrote is dropped at the next start, unless you add `KEEP=1` (for `prun.sh`: `OSA_KEEP=1` in the environment).
- Many experiments need an OS or a program you must own. `tools/config.py check <ini>` says what is missing and how to get it.
- The format: [experiments/README.md](experiments/README.md) (short), [docs/oracle/DESIGN-EXPERIMENT-INI.md](docs/oracle/DESIGN-EXPERIMENT-INI.md) (all of it).

## Find your way

| Where | What |
|---|---|
| `src/guest/` | the emulated PC: CPU (`cpu/`), video (`vga/`), sound, disks, USB, network … |
| `src/kvm.c` | running guest code with KVM |
| `src/host/` | what we use from Linux; `src/host/win/` is the Windows side |
| `src/ui/` · `src/render/` | the Manager and Setup screens · drawing the guest's picture |
| `src/config/` · `src/fs/` | settings of a machine · reading volumes and image files |
| `appliance/` | the Linux kernel and start-up image for booting without another OS |
| `installer/` · `src/install/` | the Linux and Windows installers |
| `experiments/ini/` | the experiments |
| `tools/` | every script; [tools/INDEX.md](tools/INDEX.md) says which one for what |
| `docs/` | design documents by area; [docs/README.md](docs/README.md) is the map |

[DEBUG-INFRA.md](DEBUG-INFRA.md) is the guide to debugging: snapshots, traces, the in-app console. Look there before writing a new tool.
[CLAUDE.md](CLAUDE.md) holds the project's goals and rules. It is written for the coding agent that does much of the work here, and it holds for people too.

## Rules for a change

1. **The real hardware is the reference.** A device behaves as the original did, not as one guest happens to need. Never add a special case for one OS or game.
2. **Know the cause before you fix it.** "It works now" is not an explanation; the commit message should say what was wrong.
3. **Compare when unsure.** The same ini runs on 86Box (`make new-86box`), QEMU (`make new-dos`) and Bochs (`make new-bochs`). 86Box is usually the closest to
   real hardware. `tools/osa-tool.sh` shows which of them you have and how to get the rest.
4. **Test what you changed.**

   | You changed | Run |
   |---|---|
   | CPU or JIT | `tools/gate-quick.sh <folder for the results>` |
   | video | `make vga-reg` |
   | the ini reader | `tools/ini-v3-selftest.py` |
   | a script added or removed | `make tools-check` (and add its line to `tools/INDEX.md`) |
   | anything else | an experiment that uses it, from `experiments/ini/` |

   Some of these need OpenWatcom (`tools/setup-watcom.sh`) or an installed guest. If you cannot run one, say so in the pull request.
5. **One subject per commit**, and nothing copyrighted: no OS files, games or ROM images.

Contributions are under the project's license, GPL version 2. If you bring in code from elsewhere, say where it is from and keep its notice.

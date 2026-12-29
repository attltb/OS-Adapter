#!/usr/bin/env python3
"""tools/guestdrv/glide-pt/mesa/fork.py <qemu-3dfx>/wrappers/mesa/src/wrapgl32.c > wrapgl32.c

X2 Mesa GL PT — makes our OPENGL32.DLL source from qemu-3dfx's (4776869 · GPL-2.0-or-later) by fixed rewrites, so a
newer qemu-3dfx can be taken the same way.  docs/device/SPEC-GLIDE-PT.md §8 (Mesa).  The rewrites:
  · the fixed-address mapping (InitMesaPTMMBase · FiniMesaPTMMBase) → the IVSHMEM device OSAPT finds (osa_mesa.h);
  · MMIO: `*pt0 = F` → pt_wr(F) · `x = *pt0` → pt_rd() · `ptm[R >> 2] = v` → pt_reg_wr(R, v) · a read of ptm[R] →
    pt_reg_rd(0xFB8) for the window-ready register, else the value the last pt_reg_wr returned (the host's read
    after the write — what QEMU's MMIO read gave);
  · one OpenGL program at a time: InitMesaPTMMBase claims the channel (osaClaim · refused while another live process has
    it) and the detach releases it (osaRelease);
  · §win: wglSwapBuffers · glFlush · glFinish say which window (osaWinPre) and draw the frame the host hands back (osaWinPost);
  · §vbl: wglSwapIntervalEXT keeps the interval and wglSwapBuffers waits for the display's retraces (osaVblWait);
  · DllMain: OSAPT (osaDrvInit) instead of FXMEMMAP.VXD / the NT mapmem driver · no commit stamp in the shared memory, the reason a load failed goes to GLIDEPT.LOG.
Anything the rewrites do not account for stops the script (a new kind of register access must be looked at).
"""
import re, sys

src = open(sys.argv[1], encoding='latin-1').read()
out = src

def must_sub(pat, rep, s, count=1, flags=0):
    n = len(re.findall(pat, s, flags))
    if count and n != count:
        sys.exit(f"fork.py: pattern {pat!r} matched {n} times, want {count}")
    return re.sub(pat, rep, s, flags=flags)

# 1. the mapping block: from MESAVER's neighbour MESAPT_MM_BASE to the end of InitMesaPTMMBase
out = must_sub(r'#define MESAPT_MM_BASE 0xefffe000\n', '', out)
out = must_sub(r'static void FiniMesaPTMMBase\(PDRVFUNC pDrv\)\n\{.*?\n\}\nstatic int InitMesaPTMMBase\(PDRVFUNC pDrv\)\n\{.*?\n    return 0;\n\}\n',
               '#include "osa_mesa.h"   /* OSA — the device, its mailbox and the mapping (replaces the fixed addresses) */\n',
               out, flags=re.S)

# 2. the call register
out = must_sub(r'\*pt0 = ([A-Za-z_0-9]+);', r'pt_wr(\1);', out, count=0)
out = must_sub(r'else \*pt0 = _func \\', r'else pt_wr(_func) \\', out)
out = must_sub(r'= \*pt0;', '= pt_rd();', out, count=0)

# 3. the other registers
REG = r'ptm\[\(?(0x[0-9A-Fa-f]+)U?\s*>>\s*2\)?\]'
out = must_sub(REG + r' = ([^;\n]+?)(;|\n)', lambda m: f'pt_reg_wr({m.group(1)}, {m.group(2)}){m.group(3)}', out, count=0)
out = re.sub(REG, lambda m: 'pt_reg_rd(0xFB8)' if int(m.group(1), 16) == 0xFB8 else f'pt_reg_ret({m.group(1)})', out)

# 3b. §win — a program in a window: say which window before the swap / glFlush / glFinish, draw what the host hands back
out = must_sub(r'(    swapRet\[0\] = swapFps;\n)(    pt_reg_wr\(0xFF0, MESAGL_MAGIC\);\n)',
               r'\1    osaWinPre(hdc);                        /* OSA §win */\n\2    osaWinPost(hdc);\n', out)
for fn in ('glFlush', 'glFinish'):
    out = must_sub(r'(void PT_CALL ' + fn + r'\(void\) \{\n    \n)    pt0 = \(uint32_t \*\)pt\[0\]; pt_wr\(FEnum_' + fn + r'\);\n',
                   r'\1    osaWinPre((HDC)currDC);                /* OSA §win — a front-buffer program in a window */\n'
                   r'    pt0 = (uint32_t *)pt[0]; pt_wr(FEnum_' + fn + r');\n    osaWinPost((HDC)currDC);\n', out)

# 3c. §vbl — the swap interval waits for the guest display's retrace (osaVblWait), not for GetTickCount
out = must_sub(r'    swapFps = \(argsp\[0\] == 0\)\? swapFps:0xFEU;\n',
               '    osaSwapInt = (int)argsp[0];            /* OSA §vbl */\n'
               '    if (!osaVblOn())\n        swapFps = (argsp[0] == 0)? swapFps:0xFEU;\n', out)
out = must_sub(r'(    WGL_FUNCP\("wglGetSwapIntervalEXT"\);\n    pt_reg_wr\(0xFDC, MESAGL_MAGIC\);\n    WGL_FUNCP_RET\(ret\);\n)',
               r'\1    if (osaVblOn())                        /* OSA §vbl */\n        ret = (uint32_t)osaSwapInt;\n', out)
out = must_sub(r'(    osaWinPre\(hdc\);                        /\* OSA §win \*/\n    pt_reg_wr\(0xFF0, MESAGL_MAGIC\);\n)',
               r'    osaVblWait();                          /* OSA §vbl */\n\1', out)

# 4. DllMain
out = must_sub(r'            memcpy\(&fbtm\[\(MGLFBT_SIZE - ALIGNBO\(1\)\) >> 2\], rev_, ALIGNED\(1\)\);\n', '', out)
out = must_sub(r'            memset\(&fbtm\[\(MGLFBT_SIZE - ALIGNBO\(1\)\) >> 2\], 0, ALIGNED\(1\)\);\n', '', out)
out = must_sub(r'(        case DLL_PROCESS_DETACH:\n            if \(--\(\*refcnt\)\)\n                break;\n)',
               r'\1            if (!osaHdr)                       /* OSA — never mapped (attach failed) */\n                break;\n', out)
out = must_sub(r'(            else \{\n)(                refcnt = &cbref;\n                \(\*refcnt\)\+\+;\n                return FALSE;)',
               r'\1                osaLog("cannot open %s (error %lu)", osaIsNT() ? "\\\\\\\\.\\\\OSAPT (osapt.sys)" : "OSAPT.VXD", GetLastError());   /* OSA */\n\2', out)
out = must_sub(r'(            mfifo\[1\] = 0;\n)', r'\1            osaRelease();                      /* OSA — one OpenGL program at a time */\n', out)
out = must_sub(r'(\t\tDPRINTF\("Error - MesaGL init failed 0x%08x", HostRet\);\n)',
               r'\1\t\tosaLog("the host refused OpenGL (0x%08x)", HostRet);   /* OSA */\n', out)

out = must_sub(r'(        mglSetAffinity\(\);\n)        kmdDrvInit\(&drv\);\n    \}\n    else\n        vxdDrvInit\(&drv\);\n',
               r'\1    }\n    osaDrvInit(&drv);                      /* OSA — OSAPT.VXD (9x) or osapt.sys (NT) */\n', out)

# what must be gone
for bad in (r'\*pt0\b(?! =)', r'ptm\[', r'MAPMEM\(', r'MESAPT_MM_BASE'):
    left = [l for l in out.split('\n') if re.search(bad, l) and not l.lstrip().startswith(('/*', '//'))
            and 'pt0 = (uint32_t *)pt[0];' not in l.replace(' ', ' ')]
    left = [l for l in left if l != 'static volatile uint32_t *pt0;']
    left = [l for l in left if not re.fullmatch(r'\s*pt0 = \(uint32_t \*\)pt\[0\]; (/\*.*\*/)?\s*', l)]
    if left:
        sys.exit(f"fork.py: {bad!r} left:\n" + '\n'.join(left[:10]))

hdr = ('/*\n * OS Adapter fork (X2 Mesa GL PT · docs/device/SPEC-GLIDE-PT.md §8) of kjliew/qemu-3dfx 4776869\n'
       ' * wrappers/mesa/src/wrapgl32.c (GPL-2.0-or-later) — GENERATED by tools/guestdrv/glide-pt/mesa/fork.py: the device\n'
       ' * mapping and the MMIO registers are the IVSHMEM mailbox (osa_mesa.h); the GL functions are unchanged.\n */\n')
sys.stdout.write(hdr + out)

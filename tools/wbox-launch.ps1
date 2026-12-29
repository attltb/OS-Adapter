# tools/wbox-launch.ps1 — start a program the way the «OS Adapter» shortcut starts the Manager (src/install/osa_manager_win.c):
# CreateProcess with CREATE_NO_WINDOW (no console window — and the VMM's re-execs see «no console» and keep it so,
# compat.c osa_execv) · standard output and error to files.  Prints the new pid.  (Start-Process always makes a console.)
param([string]$Exe, [string]$Dir, [string]$Out, [string]$Err)
Add-Type @'
using System; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles; using System.IO;
public static class WboxLaunch {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  struct SI { public int cb; public string r, desk, title; public int x, y, w, h, cx, cy, fill, flags; public short show, r2;
              public IntPtr r3, hin, hout, herr; }
  [StructLayout(LayoutKind.Sequential)] struct PI { public IntPtr hp, ht; public int pid, tid; }
  [StructLayout(LayoutKind.Sequential)] struct SA { public int n; public IntPtr sd; public bool inherit; }
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern bool CreateProcessW(string app, string cmd, IntPtr pa, IntPtr ta, bool inherit, uint fl, IntPtr env, string dir, ref SI si, out PI pi);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern IntPtr CreateFileW(string f, uint acc, uint share, ref SA sa, uint disp, uint fl, IntPtr t);
  [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
  [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(int pid);
  static IntPtr Open(string f) { SA sa = new SA(); sa.n = Marshal.SizeOf(sa); sa.inherit = true;
    return CreateFileW(f, 0x40000000, 7, ref sa, 2 /* CREATE_ALWAYS */, 0x80, IntPtr.Zero); }
  public static int Start(string exe, string dir, string o, string e) {
    SI si = new SI(); si.cb = Marshal.SizeOf(si); si.flags = 0x100; /* STARTF_USESTDHANDLES */
    si.hout = Open(o); si.herr = Open(e);
    PI pi;
    if (!CreateProcessW(exe, "\"" + exe + "\"", IntPtr.Zero, IntPtr.Zero, true, 0x08000000 /* CREATE_NO_WINDOW */, IntPtr.Zero, dir, ref si, out pi))
      throw new Exception("CreateProcess failed: " + Marshal.GetLastWin32Error());
    AllowSetForegroundWindow(pi.pid);
    CloseHandle(pi.hp); CloseHandle(pi.ht); CloseHandle(si.hout); CloseHandle(si.herr);
    return pi.pid;
  }
}
'@
[WboxLaunch]::Start($Exe, $Dir, $Out, $Err)

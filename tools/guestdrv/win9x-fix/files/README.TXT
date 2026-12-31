OS Adapter - Windows 95 / 98 / Me fix disk

Start the machine from this disk and press a key. It fixes two bugs of
Windows itself on fast processors:
  - Windows 95, 98: the processor speed test divides by zero
  - Windows 98, 98 SE, Me: old memory mappings stay in the processor
Run it again after an update that replaces Windows' own system files.
To undo it:  patch9x -reverse C:\WINDOWS\SYSTEM

What is on this disk
  PATCH9X.EXE   patcher9x 0.9.91, (c) JHRobotics, MIT (PATCH9X.LIC)
                https://github.com/JHRobotics/patcher9x
  CWSDPMI.EXE   (c) Charles W Sandmann (CWSDPMI.TXT). You have the right
                to receive its source code and updates:
                http://sandmann.dotster.com/cwsdpmi/
  KERNEL.SYS, COMMAND.COM   FreeDOS 1.4 (kernel 2043, FreeCOM 0.86a),
                GNU GPL version 2 (COPYING.TXT). Source: beside this disk
                on the page it came from, and https://www.freedos.org

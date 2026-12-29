/*
 * host/win/shmem_win.c — §v4 IVSHMEM plain on Windows (host/shmem.c's host_shmem_open · DESIGN-WINDOWS-PORT 할 일 13 ·
 * 사용자 결정 12-06: plain 은 짝을 만든다 · doorbell 은 윈도우에서 없음).
 *
 * Linux: POSIX shm /dev/shm/<name> — another process (or box) opens the same name.  Windows: a named, pagefile-backed
 * section «Local\<name>» (this session's namespace) — a host program opens it with OpenFileMapping (or .NET
 * MemoryMappedFile.OpenExisting("Local\<name>")).  Unlike /dev/shm it lives while someone holds it: the handle is
 * kept for the VMM's life.  The view is 64 KB aligned — the BAR2 region maps it as it is (HV slot · JIT himap).
 * The doorbell (an ivshmem-server Unix socket handing out eventfds) stays unported: host_ivsh_* in unported.c.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
void serial_printf(const char *fmt, ...);   /* tools/serial.h — not included: efi.h types clash with <windows.h> */

void *host_shmem_open(const char *name, unsigned long long size)
{
    char sec[160];
    if (!name || !*name || strchr(name, '/') || strchr(name, '\\') || strlen(name) > 100) {
        serial_printf("[ivshmem] ★bad shared-memory name '%a' (one word, no '/' or '\\')\n", name ? name : "");
        return NULL;
    }
    snprintf(sec, sizeof sec, "Local\\%s", name);
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, sec);
    if (!h) { serial_printf("[ivshmem] ★CreateFileMapping(%a): %u\n", sec, (unsigned long long)GetLastError()); return NULL; }
    /* an existing section smaller than asked stays its size — the view would fault past it */
    BOOL existed = GetLastError() == ERROR_ALREADY_EXISTS;
    void *p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)size);
    if (!p) {
        serial_printf("[ivshmem] ★MapViewOfFile(%a, %u MB): %u%a\n", sec, size >> 20, (unsigned long long)GetLastError(),
                      existed ? " — it exists already, smaller?" : "");
        CloseHandle(h);
        return NULL;
    }
    serial_printf("[ivshmem] Windows section %a (%a · %u MB) — a host program opens it by that name\n", sec,
                  existed ? "opened" : "created", size >> 20);
    return p;                                                   /* the handle stays open: the section lives with us */
}

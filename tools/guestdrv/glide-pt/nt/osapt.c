/*
 * osapt.c — osapt.sys: the NT-family (2000 · XP · 2003) half of the OS Adapter Glide pass-through
 * (X2 G6 · docs/device/SPEC-GLIDE-PT.md §6).  The counterpart of OSAPT.VXD (tools/guestdrv/glide-pt/vxd/osapt.c).
 *
 * A WDM function driver OSAPT.INF binds to the IVSHMEM function (PCI 1AF4:1110 · subsystem 1AF4:4750).  At
 * IRP_MN_START_DEVICE it takes the two memory resources the PnP manager gave the function — BAR0 (256 B registers)
 * and BAR2 (the shared memory) — and offers the wrapper (GLIDE2X.DLL) on \\.\OSAPT:
 *   IOCTL_OSAPT_VER   → u32 version
 *   IOCTL_OSAPT_FIND  → { u32 bar0, bar2, bar2_size, bus<<8 | dev<<3 | fn }
 *   IOCTL_OSAPT_MAP   { u32 phys, len } → { u32 linear } in the CALLING process (a view of \Device\PhysicalMemory:
 *                     the process's exit takes it down, nothing to leak).  Only inside the BAR0 page or BAR2 — the
 *                     driver opens no other physical memory to user mode.
 *   IOCTL_OSAPT_UNMAP { u32 linear } — the view out of the calling process.
 * Unlike 9x the address differs per process (the wrapper's «already open» check uses the owner's process id on NT).
 *
 * Ours (DESIGN-PARAVIRT-DEVICES §8.7.3 의 2).  Build: tools/guestdrv/glide-pt/build.sh (llvm-mingw · ntoskrnl).
 */
#include <ntddk.h>

#define OSAPT_VERSION 1
#define IOCTL_OSAPT_VER   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_OSAPT_FIND  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_OSAPT_MAP   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_OSAPT_UNMAP CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct {
    PDEVICE_OBJECT lower;
    ULONG bar0, bar0_len, bar2, bar2_len, bdf;
    BOOLEAN started, link;
} OSAPT_EXT;

static UNICODE_STRING devname, linkname;

static NTSTATUS complete(PIRP irp, NTSTATUS st, ULONG_PTR info)
{
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

/* ---- PnP ------------------------------------------------------------------------------------------------------ */

static NTSTATUS NTAPI start_done(PDEVICE_OBJECT d, PIRP irp, PVOID ev)
{
    (void)d; (void)irp;
    KeSetEvent((PKEVENT)ev, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS forward_sync(OSAPT_EXT *x, PIRP irp)
{
    KEVENT ev;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, start_done, &ev, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(x->lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = irp->IoStatus.Status;
    }
    return st;
}

static void take_resources(OSAPT_EXT *x, PCM_RESOURCE_LIST rl)
{
    x->bar0 = x->bar0_len = x->bar2 = x->bar2_len = 0;
    if (!rl) return;
    PCM_FULL_RESOURCE_DESCRIPTOR f = rl->List;
    for (ULONG k = 0; k < rl->Count; k++) {
        PCM_PARTIAL_RESOURCE_LIST pl = &f->PartialResourceList;
        for (ULONG i = 0; i < pl->Count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR p = &pl->PartialDescriptors[i];
            if (p->Type != CmResourceTypeMemory) continue;
            /* BAR0 = the register window (256 B) · BAR2 = the shared memory (≥ 48 MB) */
            if (p->u.Memory.Length <= 0x1000) {
                if (!x->bar0) { x->bar0 = p->u.Memory.Start.LowPart; x->bar0_len = p->u.Memory.Length; }
            } else if (p->u.Memory.Length > x->bar2_len) {
                x->bar2 = p->u.Memory.Start.LowPart; x->bar2_len = p->u.Memory.Length;
            }
        }
        f = (PCM_FULL_RESOURCE_DESCRIPTOR)&pl->PartialDescriptors[pl->Count];
    }
}

static NTSTATUS NTAPI dispatch_pnp(PDEVICE_OBJECT d, PIRP irp)
{
    OSAPT_EXT *x = d->DeviceExtension;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st;
    switch (s->MinorFunction) {
    case IRP_MN_START_DEVICE:
        st = forward_sync(x, irp);
        if (NT_SUCCESS(st)) {
            take_resources(x, s->Parameters.StartDevice.AllocatedResourcesTranslated);
            ULONG bus = 0, addr = 0, len;
            IoGetDeviceProperty(x->lower, DevicePropertyBusNumber, sizeof bus, &bus, &len);
            IoGetDeviceProperty(x->lower, DevicePropertyAddress, sizeof addr, &addr, &len);
            x->bdf = (bus << 8) | ((addr >> 16) << 3) | (addr & 7);
            x->started = (x->bar0 && x->bar2);
            DbgPrint("osapt: BAR0 %08lx (%lu) BAR2 %08lx (%lu)\n", x->bar0, x->bar0_len, x->bar2, x->bar2_len);
        }
        return complete(irp, st, 0);
    case IRP_MN_STOP_DEVICE:
        x->started = FALSE;
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_SURPRISE_REMOVAL:
    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_REMOVE_DEVICE: {
        x->started = FALSE;
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        st = IoCallDriver(x->lower, irp);
        if (x->link) IoDeleteSymbolicLink(&linkname);
        IoDetachDevice(x->lower);
        IoDeleteDevice(d);
        return st;
    }
    }
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(x->lower, irp);
}

static NTSTATUS NTAPI dispatch_power(PDEVICE_OBJECT d, PIRP irp)
{
    OSAPT_EXT *x = d->DeviceExtension;
    PoStartNextPowerIrp(irp);
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(x->lower, irp);
}

static NTSTATUS NTAPI dispatch_pass(PDEVICE_OBJECT d, PIRP irp)
{
    OSAPT_EXT *x = d->DeviceExtension;
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(x->lower, irp);
}

static NTSTATUS NTAPI add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT d;
    NTSTATUS st = IoCreateDevice(drv, sizeof(OSAPT_EXT), &devname, FILE_DEVICE_UNKNOWN, 0, FALSE, &d);
    if (!NT_SUCCESS(st)) return st;                 /* one function per machine (a second one gets no driver) */
    OSAPT_EXT *x = d->DeviceExtension;
    RtlZeroMemory(x, sizeof *x);
    x->lower = IoAttachDeviceToDeviceStack(d, pdo);
    if (!x->lower) { IoDeleteDevice(d); return STATUS_NO_SUCH_DEVICE; }
    x->link = NT_SUCCESS(IoCreateSymbolicLink(&linkname, &devname));
    d->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    d->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

/* ---- the wrapper's calls -------------------------------------------------------------------------------------- */

/* a view of physical [phys, phys+len) in the calling process — the section offset is rounded down by the memory
 * manager (allocation granularity), so the linear address is the view base plus what it rounded off */
static ULONG map_phys(ULONG phys, ULONG len, BOOLEAN nocache)
{
    UNICODE_STRING n;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    RtlInitUnicodeString(&n, L"\\Device\\PhysicalMemory");
    InitializeObjectAttributes(&oa, &n, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenSection(&h, SECTION_ALL_ACCESS, &oa))) return 0;
    PVOID base = NULL;
    PHYSICAL_ADDRESS off; off.QuadPart = phys;
    SIZE_T size = len;
    NTSTATUS st = ZwMapViewOfSection(h, NtCurrentProcess(), &base, 0, len, &off, &size, ViewUnmap, 0,
                                     PAGE_READWRITE | (nocache ? PAGE_NOCACHE : 0));
    ZwClose(h);
    if (!NT_SUCCESS(st)) { DbgPrint("osapt: map %08lx+%lx failed %08lx\n", phys, len, st); return 0; }
    return (ULONG)(ULONG_PTR)base + (phys - off.LowPart);
}

static NTSTATUS NTAPI dispatch_ioctl(PDEVICE_OBJECT d, PIRP irp)
{
    OSAPT_EXT *x = d->DeviceExtension;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    ULONG *buf = irp->AssociatedIrp.SystemBuffer;
    ULONG in = s->Parameters.DeviceIoControl.InputBufferLength, out = s->Parameters.DeviceIoControl.OutputBufferLength;
    switch (s->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_OSAPT_VER:
        if (out < 4) return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        buf[0] = OSAPT_VERSION;
        return complete(irp, STATUS_SUCCESS, 4);
    case IOCTL_OSAPT_FIND:
        if (out < 16) return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        if (!x->started) return complete(irp, STATUS_DEVICE_NOT_READY, 0);
        buf[0] = x->bar0; buf[1] = x->bar2; buf[2] = x->bar2_len; buf[3] = x->bdf;
        return complete(irp, STATUS_SUCCESS, 16);
    case IOCTL_OSAPT_MAP: {
        if (in < 8 || out < 4) return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        if (!x->started) return complete(irp, STATUS_DEVICE_NOT_READY, 0);
        ULONG phys = buf[0], len = buf[1], page0 = x->bar0 & ~0xFFFUL;
        BOOLEAN regs = (phys == page0 && len <= 0x1000);
        BOOLEAN shm  = (phys >= x->bar2 && len && len <= x->bar2_len && phys - x->bar2 <= x->bar2_len - len);
        if (!regs && !shm) return complete(irp, STATUS_ACCESS_DENIED, 0);
        buf[0] = map_phys(phys, regs ? 0x1000 : len, regs);
        return complete(irp, buf[0] ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL, buf[0] ? 4 : 0);
    }
    case IOCTL_OSAPT_UNMAP:
        if (in < 4) return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        return complete(irp, ZwUnmapViewOfSection(NtCurrentProcess(), (PVOID)(ULONG_PTR)buf[0]), 0);
    }
    return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static NTSTATUS NTAPI dispatch_open(PDEVICE_OBJECT d, PIRP irp) { (void)d; return complete(irp, STATUS_SUCCESS, 0); }

static void NTAPI unload(PDRIVER_OBJECT drv) { (void)drv; }

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    (void)reg;
    RtlInitUnicodeString(&devname, L"\\Device\\OSAPT");
    RtlInitUnicodeString(&linkname, L"\\DosDevices\\OSAPT");
    drv->MajorFunction[IRP_MJ_CREATE] = dispatch_open;
    drv->MajorFunction[IRP_MJ_CLOSE] = dispatch_open;
    drv->MajorFunction[IRP_MJ_CLEANUP] = dispatch_open;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch_ioctl;
    drv->MajorFunction[IRP_MJ_PNP] = dispatch_pnp;
    drv->MajorFunction[IRP_MJ_POWER] = dispatch_power;
    drv->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = dispatch_pass;
    drv->DriverExtension->AddDevice = add_device;
    drv->DriverUnload = unload;
    return STATUS_SUCCESS;
}

/*
 * CrossLink WaveRT — kernel side of the CrossLink bus.
 *
 * The kernel driver keeps the bus in non-paged memory with exactly the SHM v2 layout of
 * include/crosslink/cl_virtual_shm.h (ClShmHeader + rx / tx / sys_tx rings). The engine maps it into its process with
 * IOCTL_CROSSLINK_MAP_BUS on \\.\CrossLinkBus (read/write user mapping of the same pages), after which it is the very
 * same bus as the user-mode "Local\CrossLinkShmV2" one: CrossLinkEngine needs no kernel-specific code path beyond
 * opening the device instead of the named mapping.
 *
 * Kernel code cannot use std::atomic: the header is compiled with CL_SHM_KERNEL, which turns CL_ATOMIC(T) into
 * `volatile T` and the accessors below into Interlocked / ReadAcquire / WriteRelease operations (same memory order
 * contract as the C++ side: acquire on the other side's position, release on the own one).
 */
#pragma once

#include <ntddk.h>

#define CL_SHM_KERNEL 1
#include "../../include/crosslink/cl_virtual_shm.h"

#define CL_KBUS_DEVICE_NAME   L"\\Device\\CrossLinkBus"
#define CL_KBUS_SYMLINK_NAME  L"\\DosDevices\\CrossLinkBus"
/* METHOD_BUFFERED, FILE_ANY_ACCESS: output = user virtual address of the bus (UINT64) */
#define IOCTL_CROSSLINK_MAP_BUS   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8C1, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_CROSSLINK_UNMAP_BUS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8C2, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

typedef struct CL_KBUS {
    PVOID       base;          /* non-paged, cl_shm_total_bytes() */
    SIZE_T      bytes;
    PMDL        mdl;
    PDEVICE_OBJECT ctl;        /* control device \Device\CrossLinkBus */
    KSPIN_LOCK  map_lock;
    PVOID       user_va;       /* one engine process maps it at a time */
    PEPROCESS   user_proc;
} CL_KBUS;

NTSTATUS ClKbusCreate(_In_ PDRIVER_OBJECT drv, _Out_ CL_KBUS *bus);
VOID     ClKbusDestroy(_Inout_ CL_KBUS *bus);
NTSTATUS ClKbusDispatchIoctl(_In_ CL_KBUS *bus, _In_ PIRP irp);

/* rings: kernel-side producer / consumer (same semantics as ring_write / ring_read in cl_virtual_shm.h) */
VOID   ClKbusRingWriteInterleaved(_In_ CL_KBUS *bus, _Inout_ ClShmRing *r, _In_reads_bytes_(frames * channels * bytes_per_sample) const UCHAR *src,
                                  ULONG channels, ULONG frames, ULONG bytes_per_sample, BOOLEAN is_float);
ULONG  ClKbusRingReadInterleaved(_In_ CL_KBUS *bus, _Inout_ ClShmRing *r, _Out_writes_bytes_(frames * channels * bytes_per_sample) UCHAR *dst,
                                 ULONG channels, ULONG first_lane, ULONG frames, ULONG bytes_per_sample, BOOLEAN is_float);
VOID   ClKbusDriverBeat(_In_ CL_KBUS *bus, ULONG io_bit, ULONG io_frames, ULONGLONG sample_time, ULONG rate);
BOOLEAN ClKbusEngineAlive(_In_ CL_KBUS *bus);

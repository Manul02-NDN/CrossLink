/*
 * CrossLink WaveRT — kernel bus (non-paged SHM v2 layout) + control device \Device\CrossLinkBus.
 * Build: WDK (see README.md). Not built in CI: the build machine has no WDK.
 */
#include "cl_kbus.h"

extern "C" {

#define CL_POOL_TAG 'kbLC'

static LONG64 kbus_qpc_ns(void) {
    LARGE_INTEGER f;
    const LARGE_INTEGER c = KeQueryPerformanceCounter(&f);
    const LONG64 q = c.QuadPart / f.QuadPart, r = c.QuadPart % f.QuadPart;
    return q * 1000000000LL + (r * 1000000000LL) / f.QuadPart; /* same clock as the engine (QPC ns) */
}

static VOID kbus_format(PVOID base) {
    ClShmHeader *h = (ClShmHeader *)base;
    const ULONG64 hb = cl_shm_align64(sizeof(ClShmHeader));
    const ULONG64 big = cl_shm_align64((ULONG64)CL_SHM_MAX_CH * CL_SHM_RING_FRAMES * 4u);
    h->version = CL_SHM_VERSION;
    h->header_bytes = (uint32_t)sizeof(ClShmHeader);
    h->total_bytes = cl_shm_total_bytes();
    h->max_channels = CL_SHM_MAX_CH;
    h->ring_frames = CL_SHM_RING_FRAMES;
    h->sample_rate = 48000u;
    h->driver_channels = CL_SHM_MAX_CH;
    h->rx.channels = CL_SHM_MAX_CH; h->rx.frames = CL_SHM_RING_FRAMES; h->rx.lane_offset = hb;
    h->tx.channels = CL_SHM_MAX_CH; h->tx.frames = CL_SHM_RING_FRAMES; h->tx.lane_offset = hb + big;
    h->sys_tx.channels = CL_SHM_SYS_CH; h->sys_tx.frames = CL_SHM_RING_FRAMES; h->sys_tx.lane_offset = hb + 2u * big;
    KeMemoryBarrier();
    h->magic = CL_SHM_MAGIC; /* last: readers check magic + version */
}

NTSTATUS ClKbusCreate(_In_ PDRIVER_OBJECT drv, _Out_ CL_KBUS *bus) {
    RtlZeroMemory(bus, sizeof(*bus));
    KeInitializeSpinLock(&bus->map_lock);
    bus->bytes = (SIZE_T)cl_shm_total_bytes();
    bus->base = ExAllocatePool2(POOL_FLAG_NON_PAGED, bus->bytes, CL_POOL_TAG); /* zeroed */
    if (bus->base == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    kbus_format(bus->base);
    bus->mdl = IoAllocateMdl(bus->base, (ULONG)bus->bytes, FALSE, FALSE, NULL);
    if (bus->mdl == NULL) { ClKbusDestroy(bus); return STATUS_INSUFFICIENT_RESOURCES; }
    MmBuildMdlForNonPagedPool(bus->mdl);

    UNICODE_STRING name, link;
    RtlInitUnicodeString(&name, CL_KBUS_DEVICE_NAME);
    RtlInitUnicodeString(&link, CL_KBUS_SYMLINK_NAME);
    NTSTATUS st = IoCreateDevice(drv, 0, &name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &bus->ctl);
    if (!NT_SUCCESS(st)) { ClKbusDestroy(bus); return st; }
    st = IoCreateSymbolicLink(&link, &name);
    if (!NT_SUCCESS(st)) { ClKbusDestroy(bus); return st; }
    bus->ctl->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID kbus_unmap(CL_KBUS *bus) {
    /* must run in the context of the process that mapped it (IRP_MJ_CLEANUP / UNMAP) */
    if (bus->user_va != NULL && bus->user_proc == PsGetCurrentProcess()) {
        MmUnmapLockedPages(bus->user_va, bus->mdl);
        bus->user_va = NULL;
        bus->user_proc = NULL;
    }
}

VOID ClKbusDestroy(_Inout_ CL_KBUS *bus) {
    if (bus->ctl != NULL) {
        UNICODE_STRING link;
        RtlInitUnicodeString(&link, CL_KBUS_SYMLINK_NAME);
        IoDeleteSymbolicLink(&link);
        IoDeleteDevice(bus->ctl);
        bus->ctl = NULL;
    }
    if (bus->mdl != NULL) { IoFreeMdl(bus->mdl); bus->mdl = NULL; }
    if (bus->base != NULL) { ExFreePoolWithTag(bus->base, CL_POOL_TAG); bus->base = NULL; }
}

NTSTATUS ClKbusDispatchIoctl(_In_ CL_KBUS *bus, _In_ PIRP irp) {
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;
    if (s->MajorFunction == IRP_MJ_CREATE || s->MajorFunction == IRP_MJ_CLOSE) {
        st = STATUS_SUCCESS;
    } else if (s->MajorFunction == IRP_MJ_CLEANUP) {
        kbus_unmap(bus);
        st = STATUS_SUCCESS;
    } else if (s->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
        const ULONG code = s->Parameters.DeviceIoControl.IoControlCode;
        if (code == IOCTL_CROSSLINK_MAP_BUS) {
            if (s->Parameters.DeviceIoControl.OutputBufferLength < sizeof(ULONG64)) {
                st = STATUS_BUFFER_TOO_SMALL;
            } else if (bus->user_va != NULL) {
                st = STATUS_DEVICE_BUSY; /* one engine at a time */
            } else {
                PVOID va = NULL;
                __try {
                    va = MmMapLockedPagesSpecifyCache(bus->mdl, UserMode, MmCached, NULL, FALSE, NormalPagePriority | MdlMappingNoExecute);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    va = NULL;
                }
                if (va == NULL) {
                    st = STATUS_INSUFFICIENT_RESOURCES;
                } else {
                    bus->user_va = va;
                    bus->user_proc = PsGetCurrentProcess();
                    *(ULONG64 *)irp->AssociatedIrp.SystemBuffer = (ULONG64)(ULONG_PTR)va;
                    info = sizeof(ULONG64);
                    st = STATUS_SUCCESS;
                }
            }
        } else if (code == IOCTL_CROSSLINK_UNMAP_BUS) {
            kbus_unmap(bus);
            st = STATUS_SUCCESS;
        }
    }
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static __forceinline LONG32 to24_from(const UCHAR *p, ULONG bps, BOOLEAN is_float) {
    if (is_float) {
        /* float -> 24-bit without FPU state save: the WaveRT copy runs at DISPATCH_LEVEL, so KeSaveExtendedProcessorState
           is used by the caller around the whole block (see ClWaveRtStream::Copy) */
        const float f = *(const float *)p * 8388608.0f;
        return f >= 8388607.0f ? 8388607 : (f <= -8388608.0f ? -8388608 : (LONG32)f);
    }
    if (bps == 2) return (LONG32)(*(const SHORT *)p) * 256;
    if (bps == 3) return ((LONG32)((ULONG)p[0] << 8 | (ULONG)p[1] << 16 | (ULONG)p[2] << 24)) >> 8;
    return *(const LONG32 *)p >> 8;
}
static __forceinline VOID from24_to(UCHAR *p, LONG32 v, ULONG bps, BOOLEAN is_float) {
    if (is_float) { *(float *)p = (float)v * (1.0f / 8388608.0f); return; }
    if (bps == 2) { *(SHORT *)p = (SHORT)(v >> 8); return; }
    if (bps == 3) { p[0] = (UCHAR)v; p[1] = (UCHAR)(v >> 8); p[2] = (UCHAR)(v >> 16); return; }
    *(LONG32 *)p = v << 8;
}

VOID ClKbusRingWriteInterleaved(_In_ CL_KBUS *bus, _Inout_ ClShmRing *r, const UCHAR *src, ULONG channels, ULONG frames, ULONG bps, BOOLEAN is_float) {
    const ULONG64 w = r->write_pos;
    const ULONG64 rd = ReadAcquire64((volatile LONG64 *)&r->read_pos);
    const ULONG mask = r->frames - 1u;
    const ULONG ch = channels < r->channels ? channels : r->channels;
    for (ULONG c = 0; c < ch; ++c) {
        LONG32 *lane = (LONG32 *)((UCHAR *)bus->base + r->lane_offset) + (SIZE_T)c * r->frames;
        for (ULONG i = 0; i < frames; ++i) lane[(w + i) & mask] = to24_from(src + ((SIZE_T)i * channels + c) * bps, bps, is_float);
    }
    if (w + frames - rd > r->frames) { /* overrun: drop the oldest (the consumer resyncs to the larger position) */
        InterlockedExchange64((volatile LONG64 *)&r->read_pos, (LONG64)(w + frames - r->frames));
        InterlockedIncrement64((volatile LONG64 *)&r->overruns);
    }
    WriteRelease64((volatile LONG64 *)&r->write_pos, (LONG64)(w + frames));
}

ULONG ClKbusRingReadInterleaved(_In_ CL_KBUS *bus, _Inout_ ClShmRing *r, UCHAR *dst, ULONG channels, ULONG first_lane, ULONG frames, ULONG bps, BOOLEAN is_float) {
    const ULONG64 rd = r->read_pos;
    const ULONG64 w = ReadAcquire64((volatile LONG64 *)&r->write_pos);
    const ULONG got = (w - rd) >= frames ? frames : (ULONG)(w - rd);
    const ULONG mask = r->frames - 1u;
    for (ULONG c = 0; c < channels; ++c) {
        const ULONG lane_i = first_lane + c;
        const LONG32 *lane = lane_i < r->channels ? (const LONG32 *)((UCHAR *)bus->base + r->lane_offset) + (SIZE_T)lane_i * r->frames : NULL;
        for (ULONG i = 0; i < frames; ++i)
            from24_to(dst + ((SIZE_T)i * channels + c) * bps, (lane != NULL && i < got) ? lane[(rd + i) & mask] : 0, bps, is_float);
    }
    LONG64 cur = (LONG64)rd;
    while (cur < (LONG64)(rd + got)) {
        const LONG64 prev = InterlockedCompareExchange64((volatile LONG64 *)&r->read_pos, (LONG64)(rd + got), cur);
        if (prev == cur) break;
        cur = prev;
    }
    if (got < frames) InterlockedIncrement64((volatile LONG64 *)&r->underruns);
    return got;
}

VOID ClKbusDriverBeat(_In_ CL_KBUS *bus, ULONG io_bit, ULONG io_frames, ULONGLONG sample_time, ULONG rate) {
    ClShmHeader *h = (ClShmHeader *)bus->base;
    const LONG64 now = kbus_qpc_ns();
    InterlockedIncrement64((volatile LONG64 *)&h->driver_heartbeat);
    WriteRelease64((volatile LONG64 *)&h->driver_heartbeat_ns, now);
    InterlockedIncrement64((volatile LONG64 *)&h->driver_io_cycles);
    InterlockedOr((volatile LONG *)&h->driver_io_running, (LONG)io_bit);
    WriteNoFence((volatile LONG *)&h->driver_io_frames, (LONG)io_frames);
    /* clock anchor (seqlock): the WaveRT position is derived from QPC, so the period is nominal */
    const ULONG s = h->clock.seq;
    WriteNoFence((volatile LONG *)&h->clock.seq, (LONG)(s + 1u));
    KeMemoryBarrier();
    WriteNoFence64((volatile LONG64 *)&h->clock.sample_time, (LONG64)sample_time);
    WriteNoFence64((volatile LONG64 *)&h->clock.host_ns, now);
    WriteNoFence64((volatile LONG64 *)&h->clock.ns_per_frame_q32, (LONG64)((4294967296ULL * 1000000000ULL) / rate));
    KeMemoryBarrier();
    WriteRelease((volatile LONG *)&h->clock.seq, (LONG)(s + 2u));
}

BOOLEAN ClKbusEngineAlive(_In_ CL_KBUS *bus) {
    const ClShmHeader *h = (const ClShmHeader *)bus->base;
    const LONG64 t = ReadAcquire64((volatile LONG64 *)&h->engine_heartbeat_ns);
    return t != 0 && kbus_qpc_ns() - t < CL_SHM_STALE_NS;
}

} /* extern "C" */

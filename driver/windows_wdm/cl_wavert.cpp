/*
 * CrossLink WaveRT — PortCls adapter with two endpoint pairs, own code on the WDK (portcls / ks / ntoskrnl):
 *
 *   "CrossLink System (2 ch)"   render  -> bus sys_tx (engine sums it into source channels 1-2)
 *                               capture <- bus rx lanes [sys_in_first, +1]
 *   "CrossLink Multitrack"      render  -> bus tx   (CL_WDM_MULTI_CH channels, KSAUDIO_SPEAKER_DIRECTOUT)
 *                               capture <- bus rx
 *
 * Each stream is a WaveRT cyclic buffer (pages from MmAllocatePagesForMdlEx). The "hardware" position is QPC time since
 * RUN; a 1 ms high-resolution ExTimer copies the region between the last copied position and the current position
 * between the cyclic buffer and the bus (CL_KBUS, SHM v2 layout, mapped into CrossLinkEngine with
 * IOCTL_CROSSLINK_MAP_BUS). Without a live engine, capture renders silence and render data is discarded; the
 * endpoint keeps clocking so applications never stall.
 *
 * Status: source only. The development machines have no WDK, so this file has not been compiled; build and sign
 * instructions: README.md. Formats: 48 / 96 kHz, 16 / 24 / 32-bit PCM and 32-bit float.
 */
#include <initguid.h>
#include <portcls.h>
#include <stdunk.h>
#include <ksdebug.h>
#include <ksmedia.h>

#include "cl_kbus.h"

#define CL_WDM_MULTI_CH   64u       /* channels of the Multitrack endpoint (the bus carries up to 256) */
#define CL_WDM_TAG        'wrLC'
#define CL_MAX_SUBDEVICES 4

static CL_KBUS g_bus;
static PDRIVER_DISPATCH g_pc_dispatch[IRP_MJ_MAXIMUM_FUNCTION + 1];
static PDRIVER_UNLOAD g_pc_unload = nullptr;

/* ------------------------------------------------------------------------------------------------------------- */
/* data ranges                                                                                                    */

static KSDATARANGE_AUDIO g_ranges_pcm[2];
static PKSDATARANGE g_ranges_sys[] = { PKSDATARANGE(&g_ranges_pcm[0]) };
static PKSDATARANGE g_ranges_multi[] = { PKSDATARANGE(&g_ranges_pcm[1]) };

static VOID init_ranges() {
    for (int i = 0; i < 2; ++i) {
        KSDATARANGE_AUDIO &r = g_ranges_pcm[i];
        RtlZeroMemory(&r, sizeof(r));
        r.DataRange.FormatSize = sizeof(KSDATARANGE_AUDIO);
        r.DataRange.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
        r.DataRange.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        r.DataRange.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
        r.MaximumChannels = i == 0 ? 2u : CL_WDM_MULTI_CH;
        r.MinimumBitsPerSample = 16;
        r.MaximumBitsPerSample = 32;
        r.MinimumSampleFrequency = 48000;
        r.MaximumSampleFrequency = 96000;
    }
}

static KSDATAFORMAT_WAVEFORMATEXTENSIBLE g_pin_default[2];

/* ------------------------------------------------------------------------------------------------------------- */
/* stream                                                                                                          */

class ClWaveRt;

class ClWaveRtStream : public IMiniportWaveRTStream, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(ClWaveRtStream);
    ~ClWaveRtStream();
    IMP_IMiniportWaveRTStream;

    NTSTATUS Init(ClWaveRt *mp, PPORTWAVERTSTREAM port, ULONG pin, BOOLEAN capture, PKSDATAFORMAT fmt, BOOLEAN system);

private:
    static VOID TimerCb(PEX_TIMER timer, PVOID ctx);
    VOID Copy();
    ULONGLONG PositionBytes() const;

    ClWaveRt *mp_ = nullptr;
    PPORTWAVERTSTREAM port_ = nullptr;
    BOOLEAN capture_ = FALSE, system_ = FALSE, is_float_ = FALSE;
    ULONG channels_ = 2, bps_ = 4, rate_ = 48000, block_ = 8;
    PMDL mdl_ = nullptr;
    PUCHAR buf_ = nullptr;
    ULONG buf_bytes_ = 0;
    KSSTATE state_ = KSSTATE_STOP;
    PEX_TIMER timer_ = nullptr;
    LONGLONG run_qpc_ = 0, freq_ = 1;
    ULONGLONG paused_bytes_ = 0;      /* position accumulated before the last RUN */
    ULONGLONG copied_bytes_ = 0;      /* absolute bytes moved between the buffer and the bus */
    ULONGLONG sample_time_ = 0;
    KSPIN_LOCK lock_;
};

/* ------------------------------------------------------------------------------------------------------------- */
/* wave miniport                                                                                                   */

class ClWaveRt : public IMiniportWaveRT, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(ClWaveRt);
    ~ClWaveRt() {}
    IMP_IMiniportWaveRT;
    BOOLEAN system_ = FALSE;

private:
    PCPIN_DESCRIPTOR pins_[4];
    PCCONNECTION_DESCRIPTOR conns_[2];
    PCFILTER_DESCRIPTOR filter_;
    KSPIN_INTERFACE iface_;
    KSPIN_MEDIUM medium_;
    VOID Describe();
};

/* pins: 0 render sink (KSPIN_DATAFLOW_IN, streaming), 1 render bridge out, 2 capture bridge in, 3 capture source out */
VOID ClWaveRt::Describe() {
    RtlZeroMemory(pins_, sizeof(pins_));
    PKSDATARANGE *ranges = system_ ? g_ranges_sys : g_ranges_multi;
    static PKSDATARANGE bridge_range[] = { nullptr };
    static KSDATARANGE analog = { sizeof(KSDATARANGE), 0, 0, 0, STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO), STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
                                  STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE) };
    bridge_range[0] = &analog;
    for (int i = 0; i < 4; ++i) {
        const bool streaming = i == 0 || i == 3;
        PCPIN_DESCRIPTOR &p = pins_[i];
        p.MaxGlobalInstanceCount = streaming ? 1 : 0;
        p.MaxFilterInstanceCount = streaming ? 1 : 0;
        p.MinFilterInstanceCount = 0;
        p.KsPinDescriptor.DataRangesCount = 1;
        p.KsPinDescriptor.DataRanges = streaming ? ranges : bridge_range;
        p.KsPinDescriptor.DataFlow = (i == 0 || i == 2) ? KSPIN_DATAFLOW_IN : KSPIN_DATAFLOW_OUT;
        p.KsPinDescriptor.Communication = streaming ? KSPIN_COMMUNICATION_SINK : KSPIN_COMMUNICATION_NONE;
        p.KsPinDescriptor.Category = streaming ? (i == 0 ? &KSCATEGORY_AUDIO : &KSCATEGORY_AUDIO) : nullptr;
    }
    /* filter-internal connections: render sink -> render bridge, capture bridge -> capture source */
    conns_[0] = { PCFILTER_NODE, 0, PCFILTER_NODE, 1 };
    conns_[1] = { PCFILTER_NODE, 2, PCFILTER_NODE, 3 };
    RtlZeroMemory(&filter_, sizeof(filter_));
    filter_.Version = 0;
    filter_.PinSize = sizeof(PCPIN_DESCRIPTOR);
    filter_.PinCount = 4;
    filter_.Pins = pins_;
    filter_.ConnectionCount = 2;
    filter_.Connections = conns_;
    static const GUID cats[] = { STATICGUIDOF(KSCATEGORY_AUDIO), STATICGUIDOF(KSCATEGORY_RENDER), STATICGUIDOF(KSCATEGORY_CAPTURE),
                                 STATICGUIDOF(KSCATEGORY_REALTIME) };
    filter_.CategoryCount = 4;
    filter_.Categories = cats;
}

STDMETHODIMP_(NTSTATUS) ClWaveRt::NonDelegatingQueryInterface(REFIID iid, PVOID *obj) {
    if (IsEqualGUIDAligned(iid, IID_IUnknown)) *obj = PVOID(PUNKNOWN(PMINIPORTWAVERT(this)));
    else if (IsEqualGUIDAligned(iid, IID_IMiniport)) *obj = PVOID(PMINIPORT(this));
    else if (IsEqualGUIDAligned(iid, IID_IMiniportWaveRT)) *obj = PVOID(PMINIPORTWAVERT(this));
    else { *obj = nullptr; return STATUS_INVALID_PARAMETER; }
    PUNKNOWN(*obj)->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClWaveRt::Init(PUNKNOWN, PRESOURCELIST, PPORTWAVERT) {
    Describe();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClWaveRt::GetDescription(PPCFILTER_DESCRIPTOR *out) {
    *out = &filter_;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClWaveRt::DataRangeIntersection(ULONG pin, PKSDATARANGE range, PKSDATARANGE mine, ULONG out_len, PVOID out, PULONG actual) {
    UNREFERENCED_PARAMETER(pin);
    UNREFERENCED_PARAMETER(range);
    UNREFERENCED_PARAMETER(mine);
    /* default format: WAVEFORMATEXTENSIBLE, 48 kHz, 32-bit container / 24 valid bits */
    const ULONG need = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    if (out_len == 0) { *actual = need; return STATUS_BUFFER_OVERFLOW; }
    if (out_len < need) return STATUS_BUFFER_TOO_SMALL;
    auto *f = static_cast<KSDATAFORMAT_WAVEFORMATEXTENSIBLE *>(out);
    RtlZeroMemory(f, need);
    const USHORT ch = system_ ? 2 : CL_WDM_MULTI_CH;
    f->DataFormat.FormatSize = need;
    f->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    f->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    f->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    f->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f->WaveFormatExt.Format.nChannels = ch;
    f->WaveFormatExt.Format.nSamplesPerSec = 48000;
    f->WaveFormatExt.Format.wBitsPerSample = 32;
    f->WaveFormatExt.Format.nBlockAlign = static_cast<WORD>(ch * 4);
    f->WaveFormatExt.Format.nAvgBytesPerSec = 48000u * ch * 4u;
    f->WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f->WaveFormatExt.Samples.wValidBitsPerSample = 24;
    f->WaveFormatExt.dwChannelMask = system_ ? KSAUDIO_SPEAKER_STEREO : KSAUDIO_SPEAKER_DIRECTOUT;
    f->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    f->DataFormat.SampleSize = f->WaveFormatExt.Format.nBlockAlign;
    *actual = need;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClWaveRt::NewStream(PMINIPORTWAVERTSTREAM *stream, PPORTWAVERTSTREAM port, ULONG pin, BOOLEAN capture, PKSDATAFORMAT fmt) {
    *stream = nullptr;
    ClWaveRtStream *s = new (POOL_FLAG_NON_PAGED, CL_WDM_TAG) ClWaveRtStream(nullptr);
    if (s == nullptr) return STATUS_INSUFFICIENT_RESOURCES;
    s->AddRef();
    const NTSTATUS st = s->Init(this, port, pin, capture, fmt, system_);
    if (!NT_SUCCESS(st)) { s->Release(); return st; }
    *stream = PMINIPORTWAVERTSTREAM(s);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClWaveRt::GetDeviceDescription(PDEVICE_DESCRIPTION d) {
    RtlZeroMemory(d, sizeof(*d));
    d->Version = DEVICE_DESCRIPTION_VERSION3;
    d->Master = TRUE;
    d->ScatterGather = TRUE;
    d->Dma32BitAddresses = TRUE;
    d->InterfaceType = PNPBus;
    d->MaximumLength = 0xFFFFFFFF;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------------------------------------------- */

STDMETHODIMP_(NTSTATUS) ClWaveRtStream::NonDelegatingQueryInterface(REFIID iid, PVOID *obj) {
    if (IsEqualGUIDAligned(iid, IID_IUnknown)) *obj = PVOID(PUNKNOWN(PMINIPORTWAVERTSTREAM(this)));
    else if (IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStream)) *obj = PVOID(PMINIPORTWAVERTSTREAM(this));
    else { *obj = nullptr; return STATUS_INVALID_PARAMETER; }
    PUNKNOWN(*obj)->AddRef();
    return STATUS_SUCCESS;
}

NTSTATUS ClWaveRtStream::Init(ClWaveRt *mp, PPORTWAVERTSTREAM port, ULONG, BOOLEAN capture, PKSDATAFORMAT fmt, BOOLEAN system) {
    KeInitializeSpinLock(&lock_);
    mp_ = mp;
    port_ = port;
    port_->AddRef();
    capture_ = capture;
    system_ = system;
    LARGE_INTEGER f;
    KeQueryPerformanceCounter(&f);
    freq_ = f.QuadPart;
    timer_ = ExAllocateTimer(TimerCb, this, EX_TIMER_HIGH_RESOLUTION);
    if (timer_ == nullptr) return STATUS_INSUFFICIENT_RESOURCES;
    return SetFormat(fmt);
}

ClWaveRtStream::~ClWaveRtStream() {
    if (timer_ != nullptr) {
        EXT_DELETE_PARAMETERS p;
        ExInitializeDeleteTimerParameters(&p);
        ExDeleteTimer(timer_, TRUE, TRUE, &p); /* cancel + wait for a running callback */
        timer_ = nullptr;
    }
    if (mdl_ != nullptr) FreeAudioBuffer(mdl_, buf_bytes_);
    if (port_ != nullptr) port_->Release();
}

STDMETHODIMP_(NTSTATUS) ClWaveRtStream::SetFormat(PKSDATAFORMAT fmt) {
    const auto *wf = reinterpret_cast<const WAVEFORMATEX *>(fmt + 1);
    if (wf->nSamplesPerSec != 48000 && wf->nSamplesPerSec != 96000) return STATUS_INVALID_PARAMETER;
    if (wf->nChannels == 0 || wf->nChannels > (system_ ? 2u : CL_WDM_MULTI_CH)) return STATUS_INVALID_PARAMETER;
    BOOLEAN is_float = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) is_float = IsEqualGUIDAligned(reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf)->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    if (wf->wBitsPerSample != 16 && wf->wBitsPerSample != 24 && wf->wBitsPerSample != 32) return STATUS_INVALID_PARAMETER;
    if (state_ == KSSTATE_RUN) return STATUS_INVALID_DEVICE_STATE;
    channels_ = wf->nChannels;
    bps_ = wf->wBitsPerSample / 8u;
    rate_ = wf->nSamplesPerSec;
    block_ = channels_ * bps_;
    is_float_ = is_float;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClWaveRtStream::AllocateAudioBuffer(ULONG requested, PMDL *mdl, PULONG size, PULONG offset, PMEMORY_CACHING_TYPE cache) {
    /* whole frames, at least 10 ms */
    ULONG bytes = requested - (requested % block_);
    if (bytes < block_ * (rate_ / 100u)) bytes = block_ * (rate_ / 100u);
    PHYSICAL_ADDRESS lo, hi, skip;
    lo.QuadPart = 0;
    hi.QuadPart = MAXULONG64;
    skip.QuadPart = 0;
    PMDL m = port_->AllocatePagesForMdl(hi, bytes);
    if (m == nullptr) return STATUS_INSUFFICIENT_RESOURCES;
    buf_ = static_cast<PUCHAR>(port_->MapAllocatedPages(m, MmCached));
    if (buf_ == nullptr) { port_->FreePagesFromMdl(m); return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(buf_, bytes);
    mdl_ = m;
    buf_bytes_ = bytes;
    *mdl = m;
    *size = bytes;
    *offset = 0;
    *cache = MmCached;
    UNREFERENCED_PARAMETER(lo);
    UNREFERENCED_PARAMETER(skip);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID) ClWaveRtStream::FreeAudioBuffer(PMDL mdl, ULONG) {
    if (mdl == nullptr) return;
    if (buf_ != nullptr) port_->UnmapAllocatedPages(buf_, mdl);
    port_->FreePagesFromMdl(mdl);
    buf_ = nullptr;
    mdl_ = nullptr;
    buf_bytes_ = 0;
}

STDMETHODIMP_(VOID) ClWaveRtStream::GetHWLatency(PKSRTAUDIO_HWLATENCY lat) {
    lat->ChipsetDelay = 0;
    lat->CodecDelay = 0;
    lat->FifoSize = 0;
}

STDMETHODIMP_(NTSTATUS) ClWaveRtStream::GetPositionRegister(PKSRTAUDIO_HWREGISTER) { return STATUS_NOT_SUPPORTED; }
STDMETHODIMP_(NTSTATUS) ClWaveRtStream::GetClockRegister(PKSRTAUDIO_HWREGISTER) { return STATUS_NOT_SUPPORTED; }

ULONGLONG ClWaveRtStream::PositionBytes() const {
    if (state_ != KSSTATE_RUN) return paused_bytes_;
    const LONGLONG now = KeQueryPerformanceCounter(nullptr).QuadPart;
    const ULONGLONG frames = static_cast<ULONGLONG>((now - run_qpc_)) * rate_ / static_cast<ULONGLONG>(freq_);
    return paused_bytes_ + frames * block_;
}

STDMETHODIMP_(NTSTATUS) ClWaveRtStream::GetPosition(PKSAUDIO_POSITION pos) {
    if (buf_bytes_ == 0) return STATUS_INVALID_DEVICE_STATE;
    const ULONGLONG p = PositionBytes();
    pos->PlayOffset = p % buf_bytes_;
    pos->WriteOffset = pos->PlayOffset;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClWaveRtStream::SetState(KSSTATE s) {
    KIRQL irql;
    KeAcquireSpinLock(&lock_, &irql);
    if (s == KSSTATE_RUN && state_ != KSSTATE_RUN) {
        run_qpc_ = KeQueryPerformanceCounter(nullptr).QuadPart;
        state_ = KSSTATE_RUN;
        KeReleaseSpinLock(&lock_, irql);
        /* 1 ms periodic, high resolution */
        ExSetTimer(timer_, -10000LL, 10000LL, nullptr);
        return STATUS_SUCCESS;
    }
    if (s != KSSTATE_RUN && state_ == KSSTATE_RUN) {
        paused_bytes_ = PositionBytes();
        state_ = s;
        KeReleaseSpinLock(&lock_, irql);
        ExCancelTimer(timer_, nullptr);
        if (g_bus.base != nullptr) {
            ClShmHeader *h = static_cast<ClShmHeader *>(g_bus.base);
            InterlockedAnd(reinterpret_cast<volatile LONG *>(&h->driver_io_running), ~static_cast<LONG>(system_ ? 2u : 1u));
        }
        return STATUS_SUCCESS;
    }
    if (s == KSSTATE_STOP) { paused_bytes_ = 0; copied_bytes_ = 0; }
    state_ = s;
    KeReleaseSpinLock(&lock_, irql);
    return STATUS_SUCCESS;
}

VOID ClWaveRtStream::TimerCb(PEX_TIMER, PVOID ctx) { static_cast<ClWaveRtStream *>(ctx)->Copy(); }

/* runs at DISPATCH_LEVEL every 1 ms: move [copied, position) between the cyclic buffer and the bus */
VOID ClWaveRtStream::Copy() {
    if (g_bus.base == nullptr || buf_ == nullptr || state_ != KSSTATE_RUN) return;
    ClShmHeader *h = static_cast<ClShmHeader *>(g_bus.base);
    const ULONGLONG pos = PositionBytes();
    if (pos <= copied_bytes_) return;
    ULONGLONG todo = pos - copied_bytes_;
    if (todo > buf_bytes_) { copied_bytes_ = pos - buf_bytes_; todo = buf_bytes_; } /* fell behind > 1 buffer: skip */
    const ULONG frames_total = static_cast<ULONG>(todo / block_);
    ClKbusDriverBeat(&g_bus, system_ ? 2u : 1u, frames_total, sample_time_, rate_);
    const BOOLEAN engine = ClKbusEngineAlive(&g_bus);
    XSTATE_SAVE xs;
    const BOOLEAN fpu = is_float_ && NT_SUCCESS(KeSaveExtendedProcessorState(XSTATE_MASK_LEGACY, &xs));
    ULONG done = 0;
    while (done < frames_total) {
        const ULONG off = static_cast<ULONG>((copied_bytes_ + static_cast<ULONGLONG>(done) * block_) % buf_bytes_);
        ULONG n = (buf_bytes_ - off) / block_; /* up to the wrap */
        if (n > frames_total - done) n = frames_total - done;
        if (capture_) {
            if (engine) {
                const ULONG first = system_ ? (h->sys_in_first <= CL_SHM_MAX_CH - 2u ? h->sys_in_first : 0u) : 0u;
                (void)ClKbusRingReadInterleaved(&g_bus, &h->rx, buf_ + off, channels_, first, n, bps_, is_float_ && fpu);
            } else {
                RtlZeroMemory(buf_ + off, static_cast<SIZE_T>(n) * block_);
            }
        } else if (engine) {
            ClKbusRingWriteInterleaved(&g_bus, system_ ? &h->sys_tx : &h->tx, buf_ + off, channels_, n, bps_, is_float_ && fpu);
        }
        done += n;
    }
    if (fpu) KeRestoreExtendedProcessorState(&xs);
    copied_bytes_ += static_cast<ULONGLONG>(frames_total) * block_;
    sample_time_ += frames_total;
}

/* ------------------------------------------------------------------------------------------------------------- */
/* topology miniport: one bridge pin per direction, no nodes (volume is the application's)                       */

class ClTopology : public IMiniportTopology, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(ClTopology);
    ~ClTopology() {}
    IMP_IMiniportTopology;
    BOOLEAN system_ = FALSE;

private:
    PCPIN_DESCRIPTOR pins_[4];
    PCCONNECTION_DESCRIPTOR conns_[2];
    PCFILTER_DESCRIPTOR filter_;
};

STDMETHODIMP_(NTSTATUS) ClTopology::NonDelegatingQueryInterface(REFIID iid, PVOID *obj) {
    if (IsEqualGUIDAligned(iid, IID_IUnknown)) *obj = PVOID(PUNKNOWN(PMINIPORTTOPOLOGY(this)));
    else if (IsEqualGUIDAligned(iid, IID_IMiniport)) *obj = PVOID(PMINIPORT(this));
    else if (IsEqualGUIDAligned(iid, IID_IMiniportTopology)) *obj = PVOID(PMINIPORTTOPOLOGY(this));
    else { *obj = nullptr; return STATUS_INVALID_PARAMETER; }
    PUNKNOWN(*obj)->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClTopology::Init(PUNKNOWN, PRESOURCELIST, PPORTTOPOLOGY) {
    static KSDATARANGE analog = { sizeof(KSDATARANGE), 0, 0, 0, STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO), STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
                                  STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE) };
    static PKSDATARANGE ranges[] = { &analog };
    RtlZeroMemory(pins_, sizeof(pins_));
    /* 0 render in (from wave), 1 render out (speaker jack), 2 capture in (line jack), 3 capture out (to wave) */
    const GUID *cats[4] = { &KSNODETYPE_SPEAKER, &KSNODETYPE_SPEAKER, &KSNODETYPE_LINE_CONNECTOR, &KSNODETYPE_LINE_CONNECTOR };
    for (int i = 0; i < 4; ++i) {
        pins_[i].KsPinDescriptor.DataRangesCount = 1;
        pins_[i].KsPinDescriptor.DataRanges = ranges;
        pins_[i].KsPinDescriptor.DataFlow = (i == 0 || i == 2) ? KSPIN_DATAFLOW_IN : KSPIN_DATAFLOW_OUT;
        pins_[i].KsPinDescriptor.Communication = KSPIN_COMMUNICATION_NONE;
        pins_[i].KsPinDescriptor.Category = cats[i];
    }
    conns_[0] = { PCFILTER_NODE, 0, PCFILTER_NODE, 1 };
    conns_[1] = { PCFILTER_NODE, 2, PCFILTER_NODE, 3 };
    RtlZeroMemory(&filter_, sizeof(filter_));
    filter_.PinSize = sizeof(PCPIN_DESCRIPTOR);
    filter_.PinCount = 4;
    filter_.Pins = pins_;
    filter_.ConnectionCount = 2;
    filter_.Connections = conns_;
    static const GUID cat[] = { STATICGUIDOF(KSCATEGORY_AUDIO), STATICGUIDOF(KSCATEGORY_TOPOLOGY) };
    filter_.CategoryCount = 2;
    filter_.Categories = cat;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClTopology::GetDescription(PPCFILTER_DESCRIPTOR *out) {
    *out = &filter_;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) ClTopology::DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG) { return STATUS_NOT_IMPLEMENTED; }

/* ------------------------------------------------------------------------------------------------------------- */
/* adapter                                                                                                         */

template <class Mp>
static NTSTATUS register_subdevice(PDEVICE_OBJECT dev, PIRP irp, PRESOURCELIST res, REFCLSID port_clsid, PCWSTR name, BOOLEAN system,
                                   PUNKNOWN *port_out) {
    PPORT port = nullptr;
    NTSTATUS st = PcNewPort(&port, port_clsid);
    if (!NT_SUCCESS(st)) return st;
    Mp *mp = new (POOL_FLAG_NON_PAGED, CL_WDM_TAG) Mp(nullptr);
    if (mp == nullptr) { port->Release(); return STATUS_INSUFFICIENT_RESOURCES; }
    mp->AddRef();
    mp->system_ = system;
    st = port->Init(dev, irp, PUNKNOWN(static_cast<CUnknown *>(mp)), nullptr, res);
    if (NT_SUCCESS(st)) st = PcRegisterSubdevice(dev, name, port);
    mp->Release();
    if (!NT_SUCCESS(st)) { port->Release(); return st; }
    *port_out = port;
    return STATUS_SUCCESS;
}

static NTSTATUS StartDevice(PDEVICE_OBJECT dev, PIRP irp, PRESOURCELIST res) {
    init_ranges();
    struct Pair { PCWSTR wave, topo; BOOLEAN system; } pairs[2] = { { L"WaveSystem", L"TopologySystem", TRUE },
                                                                   { L"WaveMultitrack", L"TopologyMultitrack", FALSE } };
    for (auto &p : pairs) {
        PUNKNOWN wave = nullptr, topo = nullptr;
        NTSTATUS st = register_subdevice<ClTopology>(dev, irp, res, CLSID_PortTopology, p.topo, p.system, &topo);
        if (!NT_SUCCESS(st)) return st;
        st = register_subdevice<ClWaveRt>(dev, irp, res, CLSID_PortWaveRT, p.wave, p.system, &wave);
        if (!NT_SUCCESS(st)) { topo->Release(); return st; }
        /* wave render bridge (1) -> topology render in (0); topology capture out (3) -> wave capture bridge (2) */
        PcRegisterPhysicalConnection(dev, wave, 1, topo, 0);
        PcRegisterPhysicalConnection(dev, topo, 3, wave, 2);
        wave->Release();
        topo->Release();
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AddDevice(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo) {
    return PcAddAdapterDevice(drv, pdo, PCPFNSTARTDEVICE(StartDevice), CL_MAX_SUBDEVICES, 0);
}

/* IRPs for the bus control device are ours, everything else goes to PortCls */
static NTSTATUS Dispatch(PDEVICE_OBJECT dev, PIRP irp) {
    if (g_bus.ctl != nullptr && dev == g_bus.ctl) return ClKbusDispatchIoctl(&g_bus, irp);
    const UCHAR mj = IoGetCurrentIrpStackLocation(irp)->MajorFunction;
    return g_pc_dispatch[mj](dev, irp);
}

static VOID Unload(PDRIVER_OBJECT drv) {
    ClKbusDestroy(&g_bus);
    if (g_pc_unload != nullptr) g_pc_unload(drv); /* PortCls' own unload */
}

extern "C" DRIVER_INITIALIZE DriverEntry;
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg) {
    NTSTATUS st = PcInitializeAdapterDriver(drv, reg, PDRIVER_ADD_DEVICE(AddDevice));
    if (!NT_SUCCESS(st)) return st;
    st = ClKbusCreate(drv, &g_bus);
    if (!NT_SUCCESS(st)) return st;
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) {
        g_pc_dispatch[i] = drv->MajorFunction[i];
        drv->MajorFunction[i] = Dispatch;
    }
    g_pc_unload = drv->DriverUnload;
    drv->DriverUnload = Unload;
    return STATUS_SUCCESS;
}

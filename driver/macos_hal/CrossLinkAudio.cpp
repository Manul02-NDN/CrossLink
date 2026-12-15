/*
 * CrossLinkAudio.driver — CrossLink virtual audio driver for macOS (CoreAudio AudioServerPlugIn, own code on the
 * public AudioServerPlugIn.h API; no sample code, no third-party code).
 *
 * Devices (both with one input and one output stream, Float32 interleaved, 48 / 96 kHz):
 *   "CrossLink Virtual Audio"  - Multitrack, 256 channels  (input <- SHM rx ring, output -> SHM tx ring)
 *   "CrossLink System (2 ch)"  - System Stereo, 2 channels  (input <- rx channels [sys_in_first, +1],
 *                                                            output -> SHM sys_tx ring)
 *
 * Clock: zero time stamps from mach_absolute_time() at the nominal rate (the device runs on the host clock); every
 * zero time stamp is also published to the SHM clock anchor (driver_clock_ns feed-forward for the engine's PI-PLL).
 * With CrossLinkEngine closed (engine heartbeat stale) the devices keep running on that clock: inputs are silent,
 * outputs are discarded, no client ever stalls.
 *
 * Real-time rules: GetZeroTimeStamp / BeginIO / DoIO / EndIO take no lock, allocate nothing and make no system call
 * other than mach_absolute_time(). Property access from the HAL threads uses one pthread mutex (never on the IO path).
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <initializer_list>
#include <cstring>

#include "crosslink/cl_shm_map.hpp"

using crosslink::ShmMapping;

namespace {

/* ---------------------------------------------------------------------------------------------------------- */
/* object model                                                                                              */

enum : AudioObjectID {
    kObjPlugIn = kAudioObjectPlugInObject, /* 1 */
    kObjDevMulti = 2,
    kObjInMulti = 3,
    kObjOutMulti = 4,
    kObjDevSys = 5,
    kObjInSys = 6,
    kObjOutSys = 7
};

constexpr UInt32 kMultiChannels = CL_SHM_MAX_CH;
constexpr UInt32 kSysChannels = CL_SHM_SYS_CH;
constexpr UInt32 kZeroPeriod = 16384u;      /* frames between zero time stamps */
constexpr UInt32 kChunk = 256u;             /* conversion chunk (frames) */
constexpr Float64 kRates[2] = { 48000.0, 96000.0 };

#define CL_MANUFACTURER CFSTR("CrossLink")
#define CL_BUNDLE_ID CFSTR("com.crosslink.audio.v2")

struct Device {
    AudioObjectID id, in_id, out_id;
    UInt32 channels;
    CFStringRef name, uid, model_uid;
    /* state (guarded by g_mutex for writers; read lock-free by IO) */
    std::atomic<Float64> rate{ 48000.0 };
    std::atomic<UInt32> io_clients{ 0u };
    std::atomic<bool> in_active{ true }, out_active{ true };
    /* zero time stamp clock (IO thread only after StartIO) */
    UInt64 anchor_host = 0u;
    UInt64 zts_count = 0u;
    Float64 ticks_per_frame = 0.0;
    UInt64 seed = 1u;
    /* sys input: non-consuming reader cursor (when the multichannel device is the consumer) */
    uint64_t peek_pos = 0u;
    std::atomic<Float64> pending_rate{ 0.0 };
};

struct Driver {
    AudioServerPlugInDriverInterface *vtbl;
    std::atomic<ULONG> refs{ 1u };
    AudioServerPlugInHostRef host = nullptr;
    Device multi{ kObjDevMulti, kObjInMulti, kObjOutMulti, kMultiChannels, CFSTR("CrossLink Virtual Audio"),
                  CFSTR("CrossLinkVirtualAudio_UID"), CFSTR("CrossLinkVirtualAudio_Model") };
    Device sys{ kObjDevSys, kObjInSys, kObjOutSys, kSysChannels, CFSTR("CrossLink System (2 ch)"),
                CFSTR("CrossLinkSystem2ch_UID"), CFSTR("CrossLinkSystem2ch_Model") };
    ShmMapping shm;
    std::atomic<bool> shm_ok{ false };
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    mach_timebase_info_data_t tb{};
    /* IO scratch (one device IO thread each; no allocation in IO) */
    int32_t scratch_multi[kMultiChannels * kChunk];
    int32_t scratch_sys[kMultiChannels * kChunk];
};

Driver *g_drv = nullptr;
AudioServerPlugInDriverInterface g_vtbl;
AudioServerPlugInDriverInterface *g_vtbl_ptr = &g_vtbl;

Driver *drv(AudioServerPlugInDriverRef r) {
    return (r != nullptr && reinterpret_cast<Driver *>(r) == g_drv) ? g_drv : nullptr;
}

Device *dev_of(Driver *d, AudioObjectID id) {
    if (id == kObjDevMulti) return &d->multi;
    if (id == kObjDevSys) return &d->sys;
    return nullptr;
}
Device *dev_of_stream(Driver *d, AudioObjectID id) {
    if (id == kObjInMulti || id == kObjOutMulti) return &d->multi;
    if (id == kObjInSys || id == kObjOutSys) return &d->sys;
    return nullptr;
}
bool is_input_stream(AudioObjectID id) { return id == kObjInMulti || id == kObjInSys; }

int64_t host_to_ns(const Driver *d, UInt64 t) {
    return static_cast<int64_t>(static_cast<__uint128_t>(t) * d->tb.numer / d->tb.denom);
}

void try_open_shm(Driver *d) {
    if (d->shm_ok.load(std::memory_order_acquire)) return;
    if (d->shm.open(nullptr, true)) {
        ClShmHeader *h = d->shm.header();
        h->driver_channels.store(kMultiChannels, std::memory_order_release);
        d->shm_ok.store(true, std::memory_order_release);
    }
}

AudioStreamBasicDescription asbd(Float64 rate, UInt32 ch) {
    AudioStreamBasicDescription f{};
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = static_cast<UInt32>(kAudioFormatFlagIsFloat) | static_cast<UInt32>(kAudioFormatFlagsNativeEndian) | static_cast<UInt32>(kAudioFormatFlagIsPacked);
    f.mBytesPerPacket = 4u * ch;
    f.mFramesPerPacket = 1u;
    f.mBytesPerFrame = 4u * ch;
    f.mChannelsPerFrame = ch;
    f.mBitsPerChannel = 32u;
    return f;
}

void notify(Driver *d, AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 n) {
    if (d->host != nullptr) d->host->PropertiesChanged(d->host, obj, n, a);
}

/* ---------------------------------------------------------------------------------------------------------- */
/* IUnknown                                                                                                  */

HRESULT QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    Driver *d = drv(static_cast<AudioServerPlugInDriverRef>(inDriver));
    if (d == nullptr || outInterface == nullptr) return kAudioHardwareIllegalOperationError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(nullptr, inUUID);
    const bool ok = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (!ok) { *outInterface = nullptr; return E_NOINTERFACE; }
    d->refs.fetch_add(1u);
    *outInterface = d;
    return S_OK;
}
ULONG AddRef(void *inDriver) {
    Driver *d = drv(static_cast<AudioServerPlugInDriverRef>(inDriver));
    return d != nullptr ? d->refs.fetch_add(1u) + 1u : 0u;
}
ULONG Release(void *inDriver) {
    Driver *d = drv(static_cast<AudioServerPlugInDriverRef>(inDriver));
    if (d == nullptr) return 0u;
    const ULONG r = d->refs.fetch_sub(1u) - 1u;
    return r; /* the driver object lives as long as the process (coreaudiod never unloads plug-ins) */
}

/* ---------------------------------------------------------------------------------------------------------- */
/* basic operations                                                                                          */

OSStatus Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    Driver *d = drv(inDriver);
    if (d == nullptr) return kAudioHardwareBadObjectError;
    d->host = inHost;
    mach_timebase_info(&d->tb);
    /* restore the last nominal rate of each device */
    for (Device *v : { &d->multi, &d->sys }) {
        CFPropertyListRef data = nullptr;
        CFStringRef key = v == &d->multi ? CFSTR("multi_rate") : CFSTR("sys_rate");
        if (inHost != nullptr && inHost->CopyFromStorage(inHost, key, &data) == 0 && data != nullptr) {
            if (CFGetTypeID(data) == CFNumberGetTypeID()) {
                double r = 0.0;
                CFNumberGetValue(static_cast<CFNumberRef>(data), kCFNumberDoubleType, &r);
                if (r == 48000.0 || r == 96000.0) v->rate.store(r);
            }
            CFRelease(data);
        }
    }
    try_open_shm(d);
    return 0;
}

OSStatus CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *) {
    return kAudioHardwareUnsupportedOperationError;
}
OSStatus DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID) { return kAudioHardwareUnsupportedOperationError; }
OSStatus AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, const AudioServerPlugInClientInfo *) {
    Driver *d = drv(inDriver);
    return (d != nullptr && dev_of(d, dev) != nullptr) ? 0 : kAudioHardwareBadObjectError;
}
OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, const AudioServerPlugInClientInfo *) {
    Driver *d = drv(inDriver);
    return (d != nullptr && dev_of(d, dev) != nullptr) ? 0 : kAudioHardwareBadObjectError;
}

OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt64 action, void *) {
    Driver *d = drv(inDriver);
    Device *v = d != nullptr ? dev_of(d, dev) : nullptr;
    if (v == nullptr) return kAudioHardwareBadObjectError;
    const Float64 r = static_cast<Float64>(action);
    if (r != 48000.0 && r != 96000.0) return kAudioDeviceUnsupportedFormatError;
    pthread_mutex_lock(&d->mutex);
    v->rate.store(r);
    v->ticks_per_frame = 0.0; /* re-anchored by the next StartIO / zero time stamp */
    v->pending_rate.store(0.0);
    pthread_mutex_unlock(&d->mutex);
    if (d->host != nullptr) {
        CFNumberRef n = CFNumberCreate(nullptr, kCFNumberDoubleType, &r);
        d->host->WriteToStorage(d->host, v == &d->multi ? CFSTR("multi_rate") : CFSTR("sys_rate"), n);
        CFRelease(n);
    }
    return 0;
}
OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt64, void *) {
    Driver *d = drv(inDriver);
    Device *v = d != nullptr ? dev_of(d, dev) : nullptr;
    if (v != nullptr) v->pending_rate.store(0.0);
    return 0;
}

/* ---------------------------------------------------------------------------------------------------------- */
/* properties                                                                                                */

template <typename T>
OSStatus put(UInt32 inDataSize, UInt32 *outDataSize, void *outData, const T &v) {
    if (inDataSize < sizeof(T)) return kAudioHardwareBadPropertySizeError;
    std::memcpy(outData, &v, sizeof(T));
    *outDataSize = sizeof(T);
    return 0;
}
OSStatus put_cfstr(UInt32 inDataSize, UInt32 *outDataSize, void *outData, CFStringRef s) {
    if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
    CFRetain(s);
    std::memcpy(outData, &s, sizeof(s));
    *outDataSize = sizeof(CFStringRef);
    return 0;
}
OSStatus put_ids(UInt32 inDataSize, UInt32 *outDataSize, void *outData, const AudioObjectID *ids, UInt32 n) {
    const UInt32 k = std::min<UInt32>(n, inDataSize / sizeof(AudioObjectID));
    std::memcpy(outData, ids, k * sizeof(AudioObjectID));
    *outDataSize = k * sizeof(AudioObjectID);
    return 0;
}

enum class Kind { None, PlugIn, Device, Stream };
Kind kind_of(Driver *d, AudioObjectID id) {
    if (id == kObjPlugIn) return Kind::PlugIn;
    if (dev_of(d, id) != nullptr) return Kind::Device;
    if (dev_of_stream(d, id) != nullptr) return Kind::Stream;
    return Kind::None;
}

/* size (bytes) of a property, 0 = not supported */
UInt32 prop_size(Driver *d, AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata) {
    (void)qsize; (void)qdata;
    switch (kind_of(d, obj)) {
    case Kind::PlugIn:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: return sizeof(AudioClassID);
        case kAudioObjectPropertyOwner: return sizeof(AudioObjectID);
        case kAudioObjectPropertyManufacturer: case kAudioPlugInPropertyResourceBundle: return sizeof(CFStringRef);
        case kAudioObjectPropertyOwnedObjects: case kAudioPlugInPropertyDeviceList: return 2u * sizeof(AudioObjectID);
        case kAudioPlugInPropertyTranslateUIDToDevice: return sizeof(AudioObjectID);
        default: return 0u;
        }
    case Kind::Device: {
        const bool in = a->mScope == kAudioObjectPropertyScopeInput, out = a->mScope == kAudioObjectPropertyScopeOutput;
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: return sizeof(AudioClassID);
        case kAudioObjectPropertyOwner: return sizeof(AudioObjectID);
        case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer: case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID: return sizeof(CFStringRef);
        case kAudioObjectPropertyOwnedObjects: case kAudioDevicePropertyStreams:
            return (in || out ? 1u : 2u) * sizeof(AudioObjectID);
        case kAudioObjectPropertyControlList: return 0u * sizeof(AudioObjectID) + 0u; /* no controls */
        case kAudioDevicePropertyTransportType: case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning: case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset: case kAudioDevicePropertyIsHidden: case kAudioDevicePropertyZeroTimeStampPeriod:
            return sizeof(UInt32);
        case kAudioDevicePropertyRelatedDevices: return sizeof(AudioObjectID);
        case kAudioDevicePropertyNominalSampleRate: return sizeof(Float64);
        case kAudioDevicePropertyAvailableNominalSampleRates: return 2u * sizeof(AudioValueRange);
        case kAudioDevicePropertyPreferredChannelsForStereo: return 2u * sizeof(UInt32);
        case kAudioDevicePropertyPreferredChannelLayout: {
            const Device *v = dev_of(d, obj);
            return static_cast<UInt32>(offsetof(AudioChannelLayout, mChannelDescriptions) + v->channels * sizeof(AudioChannelDescription));
        }
        default: return 0u;
        }
    }
    case Kind::Stream:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: return sizeof(AudioClassID);
        case kAudioObjectPropertyOwner: return sizeof(AudioObjectID);
        case kAudioObjectPropertyName: return sizeof(CFStringRef);
        case kAudioObjectPropertyOwnedObjects: return 0u;
        case kAudioStreamPropertyIsActive: case kAudioStreamPropertyDirection: case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel: case kAudioStreamPropertyLatency: return sizeof(UInt32);
        case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat: return sizeof(AudioStreamBasicDescription);
        case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
            return 2u * sizeof(AudioStreamRangedDescription);
        default: return 0u;
        }
    default: return 0u;
    }
}

bool has_prop(Driver *d, AudioObjectID obj, const AudioObjectPropertyAddress *a) {
    const Kind k = kind_of(d, obj);
    if (k == Kind::None) return false;
    if (k == Kind::Device && a->mSelector == kAudioObjectPropertyControlList) return true;
    if (k == Kind::Stream && a->mSelector == kAudioObjectPropertyOwnedObjects) return true;
    if (k == Kind::PlugIn && a->mSelector == kAudioPlugInPropertyTranslateUIDToDevice) return true;
    return prop_size(d, obj, a, 0u, nullptr) > 0u;
}

Boolean HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t, const AudioObjectPropertyAddress *a) {
    Driver *d = drv(inDriver);
    return (d != nullptr && a != nullptr && has_prop(d, obj, a)) ? 1 : 0;
}

OSStatus IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t, const AudioObjectPropertyAddress *a, Boolean *out) {
    Driver *d = drv(inDriver);
    if (d == nullptr || a == nullptr || out == nullptr) return kAudioHardwareIllegalOperationError;
    if (!has_prop(d, obj, a)) return kAudioHardwareUnknownPropertyError;
    const Kind k = kind_of(d, obj);
    *out = (k == Kind::Device && a->mSelector == kAudioDevicePropertyNominalSampleRate) ||
           (k == Kind::Stream && (a->mSelector == kAudioStreamPropertyIsActive || a->mSelector == kAudioStreamPropertyVirtualFormat ||
                                  a->mSelector == kAudioStreamPropertyPhysicalFormat));
    return 0;
}

OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t, const AudioObjectPropertyAddress *a, UInt32 qs,
                             const void *qd, UInt32 *out) {
    Driver *d = drv(inDriver);
    if (d == nullptr || a == nullptr || out == nullptr) return kAudioHardwareIllegalOperationError;
    if (!has_prop(d, obj, a)) return kAudioHardwareUnknownPropertyError;
    *out = prop_size(d, obj, a, qs, qd);
    return 0;
}

OSStatus GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t, const AudioObjectPropertyAddress *a, UInt32 qs,
                         const void *qd, UInt32 inSize, UInt32 *outSize, void *outData) {
    Driver *d = drv(inDriver);
    if (d == nullptr || a == nullptr || outSize == nullptr || outData == nullptr) return kAudioHardwareIllegalOperationError;
    const Kind k = kind_of(d, obj);
    switch (k) {
    case Kind::PlugIn:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: return put<AudioClassID>(inSize, outSize, outData, kAudioObjectClassID);
        case kAudioObjectPropertyClass: return put<AudioClassID>(inSize, outSize, outData, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: return put<AudioObjectID>(inSize, outSize, outData, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: return put_cfstr(inSize, outSize, outData, CL_MANUFACTURER);
        case kAudioPlugInPropertyResourceBundle: return put_cfstr(inSize, outSize, outData, CFSTR(""));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            const AudioObjectID ids[2] = { kObjDevMulti, kObjDevSys };
            return put_ids(inSize, outSize, outData, ids, 2u);
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            if (qs < sizeof(CFStringRef) || qd == nullptr) return kAudioHardwareBadPropertySizeError;
            CFStringRef uid = *static_cast<const CFStringRef *>(qd);
            AudioObjectID r = kAudioObjectUnknown;
            if (uid != nullptr && CFStringCompare(uid, d->multi.uid, 0) == kCFCompareEqualTo) r = kObjDevMulti;
            if (uid != nullptr && CFStringCompare(uid, d->sys.uid, 0) == kCFCompareEqualTo) r = kObjDevSys;
            return put<AudioObjectID>(inSize, outSize, outData, r);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    case Kind::Device: {
        Device *v = dev_of(d, obj);
        const bool in = a->mScope == kAudioObjectPropertyScopeInput, out = a->mScope == kAudioObjectPropertyScopeOutput;
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: return put<AudioClassID>(inSize, outSize, outData, kAudioObjectClassID);
        case kAudioObjectPropertyClass: return put<AudioClassID>(inSize, outSize, outData, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: return put<AudioObjectID>(inSize, outSize, outData, kObjPlugIn);
        case kAudioObjectPropertyName: return put_cfstr(inSize, outSize, outData, v->name);
        case kAudioObjectPropertyManufacturer: return put_cfstr(inSize, outSize, outData, CL_MANUFACTURER);
        case kAudioDevicePropertyDeviceUID: return put_cfstr(inSize, outSize, outData, v->uid);
        case kAudioDevicePropertyModelUID: return put_cfstr(inSize, outSize, outData, v->model_uid);
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: {
            AudioObjectID ids[2];
            UInt32 n = 0u;
            if (!out) ids[n++] = v->in_id;
            if (!in) ids[n++] = v->out_id;
            return put_ids(inSize, outSize, outData, ids, n);
        }
        case kAudioObjectPropertyControlList: *outSize = 0u; return 0;
        case kAudioDevicePropertyTransportType: return put<UInt32>(inSize, outSize, outData, kAudioDeviceTransportTypeVirtual);
        case kAudioDevicePropertyRelatedDevices: return put<AudioObjectID>(inSize, outSize, outData, v->id);
        case kAudioDevicePropertyClockDomain: return put<UInt32>(inSize, outSize, outData, 0x434C4E4Bu /* 'CLNK': both devices share the host clock */);
        case kAudioDevicePropertyDeviceIsAlive: return put<UInt32>(inSize, outSize, outData, 1u);
        case kAudioDevicePropertyDeviceIsRunning: return put<UInt32>(inSize, outSize, outData, v->io_clients.load() > 0u ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: return put<UInt32>(inSize, outSize, outData, v == &d->sys ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: return put<UInt32>(inSize, outSize, outData, v == &d->sys ? 1u : 0u);
        case kAudioDevicePropertyLatency: return put<UInt32>(inSize, outSize, outData, 0u);
        case kAudioDevicePropertySafetyOffset: return put<UInt32>(inSize, outSize, outData, 0u);
        case kAudioDevicePropertyIsHidden: return put<UInt32>(inSize, outSize, outData, 0u);
        case kAudioDevicePropertyZeroTimeStampPeriod: return put<UInt32>(inSize, outSize, outData, kZeroPeriod);
        case kAudioDevicePropertyNominalSampleRate: return put<Float64>(inSize, outSize, outData, v->rate.load());
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r[2] = { { kRates[0], kRates[0] }, { kRates[1], kRates[1] } };
            const UInt32 n = std::min<UInt32>(2u, inSize / sizeof(AudioValueRange));
            std::memcpy(outData, r, n * sizeof(AudioValueRange));
            *outSize = n * sizeof(AudioValueRange);
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            const UInt32 ch[2] = { 1u, 2u };
            if (inSize < sizeof(ch)) return kAudioHardwareBadPropertySizeError;
            std::memcpy(outData, ch, sizeof(ch));
            *outSize = sizeof(ch);
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 sz = prop_size(d, obj, a, 0u, nullptr);
            if (inSize < sz) return kAudioHardwareBadPropertySizeError;
            auto *l = static_cast<AudioChannelLayout *>(outData);
            std::memset(l, 0, sz);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = v->channels;
            for (UInt32 i = 0u; i < v->channels; ++i)
                l->mChannelDescriptions[i].mChannelLabel = v->channels == 2u ? (i == 0u ? kAudioChannelLabel_Left : kAudioChannelLabel_Right)
                                                                            : (kAudioChannelLabel_Discrete_0 + i);
            *outSize = sz;
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }
    case Kind::Stream: {
        Device *v = dev_of_stream(d, obj);
        const bool input = is_input_stream(obj);
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: return put<AudioClassID>(inSize, outSize, outData, kAudioObjectClassID);
        case kAudioObjectPropertyClass: return put<AudioClassID>(inSize, outSize, outData, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: return put<AudioObjectID>(inSize, outSize, outData, v->id);
        case kAudioObjectPropertyName:
            return put_cfstr(inSize, outSize, outData, v == &d->sys ? (input ? CFSTR("System Stereo In") : CFSTR("System Stereo Out"))
                                                                    : (input ? CFSTR("Multitrack In (256 ch)") : CFSTR("Multitrack Out (256 ch)")));
        case kAudioObjectPropertyOwnedObjects: *outSize = 0u; return 0;
        case kAudioStreamPropertyIsActive: return put<UInt32>(inSize, outSize, outData, (input ? v->in_active : v->out_active).load() ? 1u : 0u);
        case kAudioStreamPropertyDirection: return put<UInt32>(inSize, outSize, outData, input ? 1u : 0u);
        case kAudioStreamPropertyTerminalType:
            return put<UInt32>(inSize, outSize, outData, input ? kAudioStreamTerminalTypeLine : kAudioStreamTerminalTypeLine);
        case kAudioStreamPropertyStartingChannel: return put<UInt32>(inSize, outSize, outData, 1u);
        case kAudioStreamPropertyLatency: return put<UInt32>(inSize, outSize, outData, 0u);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: return put<AudioStreamBasicDescription>(inSize, outSize, outData, asbd(v->rate.load(), v->channels));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r[2];
            for (int i = 0; i < 2; ++i) { r[i].mFormat = asbd(kRates[i], v->channels); r[i].mSampleRateRange = { kRates[i], kRates[i] }; }
            const UInt32 n = std::min<UInt32>(2u, inSize / sizeof(AudioStreamRangedDescription));
            std::memcpy(outData, r, n * sizeof(AudioStreamRangedDescription));
            *outSize = n * sizeof(AudioStreamRangedDescription);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }
    default: return kAudioHardwareBadObjectError;
    }
}

OSStatus SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t, const AudioObjectPropertyAddress *a, UInt32, const void *,
                         UInt32 inSize, const void *inData) {
    Driver *d = drv(inDriver);
    if (d == nullptr || a == nullptr || inData == nullptr) return kAudioHardwareIllegalOperationError;
    const Kind k = kind_of(d, obj);
    if (k == Kind::Device && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        const Float64 r = *static_cast<const Float64 *>(inData);
        if (r != 48000.0 && r != 96000.0) return kAudioHardwareIllegalOperationError;
        Device *v = dev_of(d, obj);
        if (r != v->rate.load() && d->host != nullptr) d->host->RequestDeviceConfigurationChange(d->host, v->id, static_cast<UInt64>(r), nullptr);
        else if (d->host == nullptr) PerformDeviceConfigurationChange(inDriver, v->id, static_cast<UInt64>(r), nullptr);
        return 0;
    }
    if (k == Kind::Stream && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const auto *f = static_cast<const AudioStreamBasicDescription *>(inData);
        Device *v = dev_of_stream(d, obj);
        if (f->mFormatID != kAudioFormatLinearPCM || f->mChannelsPerFrame != v->channels || f->mBitsPerChannel != 32u ||
            (f->mFormatFlags & kAudioFormatFlagIsFloat) == 0u || (f->mSampleRate != 48000.0 && f->mSampleRate != 96000.0))
            return kAudioDeviceUnsupportedFormatError;
        if (f->mSampleRate != v->rate.load()) {
            if (d->host != nullptr) d->host->RequestDeviceConfigurationChange(d->host, v->id, static_cast<UInt64>(f->mSampleRate), nullptr);
            else PerformDeviceConfigurationChange(inDriver, v->id, static_cast<UInt64>(f->mSampleRate), nullptr);
        }
        return 0;
    }
    if (k == Kind::Stream && a->mSelector == kAudioStreamPropertyIsActive) {
        if (inSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        Device *v = dev_of_stream(d, obj);
        (is_input_stream(obj) ? v->in_active : v->out_active).store(*static_cast<const UInt32 *>(inData) != 0u);
        AudioObjectPropertyAddress pa = { kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        notify(d, obj, &pa, 1u);
        return 0;
    }
    return kAudioHardwareUnknownPropertyError;
}

/* ---------------------------------------------------------------------------------------------------------- */
/* IO                                                                                                        */

uint32_t io_bit(const Driver *d, const Device *v) { return v == &d->multi ? 1u : 2u; }

OSStatus StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32) {
    Driver *d = drv(inDriver);
    Device *v = d != nullptr ? dev_of(d, dev) : nullptr;
    if (v == nullptr) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&d->mutex);
    if (v->io_clients.fetch_add(1u) == 0u) {
        try_open_shm(d);
        v->anchor_host = mach_absolute_time();
        v->zts_count = 0u;
        v->seed += 1u;
        const double ns_per_tick = static_cast<double>(d->tb.numer) / static_cast<double>(d->tb.denom);
        v->ticks_per_frame = (1e9 / v->rate.load()) / ns_per_tick;
        if (d->shm_ok.load()) {
            ClShmHeader *h = d->shm.header();
            h->driver_io_running.fetch_or(io_bit(d, v), std::memory_order_acq_rel);
            if (v == &d->multi) h->rx.read_pos.store(h->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            v->peek_pos = h->rx.write_pos.load(std::memory_order_acquire);
        }
    }
    pthread_mutex_unlock(&d->mutex);
    AudioObjectPropertyAddress pa = { kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    notify(d, dev, &pa, 1u);
    return 0;
}

OSStatus StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32) {
    Driver *d = drv(inDriver);
    Device *v = d != nullptr ? dev_of(d, dev) : nullptr;
    if (v == nullptr) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&d->mutex);
    if (v->io_clients.load() > 0u && v->io_clients.fetch_sub(1u) == 1u && d->shm_ok.load())
        d->shm.header()->driver_io_running.fetch_and(~io_bit(d, v), std::memory_order_acq_rel);
    pthread_mutex_unlock(&d->mutex);
    AudioObjectPropertyAddress pa = { kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    notify(d, dev, &pa, 1u);
    return 0;
}

OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32, Float64 *outSampleTime, UInt64 *outHostTime,
                          UInt64 *outSeed) {
    Driver *d = drv(inDriver);
    Device *v = d != nullptr ? dev_of(d, dev) : nullptr;
    if (v == nullptr) return kAudioHardwareBadObjectError;
    const UInt64 now = mach_absolute_time();
    if (!(v->ticks_per_frame > 0.0)) { /* after a rate change: re-anchor on the new period */
        v->ticks_per_frame = (1e9 / v->rate.load()) / (static_cast<double>(d->tb.numer) / static_cast<double>(d->tb.denom));
        v->anchor_host = now;
        v->zts_count = 0u;
        v->seed += 1u;
    }
    const double period_ticks = v->ticks_per_frame * kZeroPeriod;
    while (static_cast<double>(now - v->anchor_host) >= period_ticks * static_cast<double>(v->zts_count + 1u)) ++v->zts_count;
    const UInt64 host = v->anchor_host + static_cast<UInt64>(period_ticks * static_cast<double>(v->zts_count));
    *outSampleTime = static_cast<Float64>(v->zts_count * kZeroPeriod);
    *outHostTime = host;
    *outSeed = v->seed;
    if (v == &d->multi && d->shm_ok.load(std::memory_order_acquire)) {
        const int64_t ns_per_frame_q32 = static_cast<int64_t>(std::llround((1e9 / v->rate.load()) * 4294967296.0));
        crosslink::clock_publish(d->shm.header()->clock, v->zts_count * kZeroPeriod, host_to_ns(d, host), ns_per_frame_q32);
    }
    return 0;
}

OSStatus WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32, UInt32 op, Boolean *outWillDo, Boolean *outInPlace) {
    Driver *d = drv(inDriver);
    if (d == nullptr || dev_of(d, dev) == nullptr) return kAudioHardwareBadObjectError;
    const bool yes = op == kAudioServerPlugInIOOperationReadInput || op == kAudioServerPlugInIOOperationWriteMix;
    if (outWillDo != nullptr) *outWillDo = yes;
    if (outInPlace != nullptr) *outInPlace = true;
    return 0;
}

OSStatus BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *) {
    Driver *d = drv(inDriver);
    return (d != nullptr && dev_of(d, dev) != nullptr) ? 0 : kAudioHardwareBadObjectError;
}

inline float to_float(int32_t v) { return static_cast<float>(v) * (1.0f / 8388608.0f); }
inline int32_t to_int24(float x) {
    const float s = x * 8388608.0f;
    if (!(s > -8388608.0f)) return -8388608; /* also NaN */
    if (s >= 8388607.0f) return 8388607;
    return static_cast<int32_t>(lrintf(s));
}

OSStatus DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, AudioObjectID stream, UInt32, UInt32 op, UInt32 frames,
                       const AudioServerPlugInIOCycleInfo *, void *ioMain, void *) {
    Driver *d = drv(inDriver);
    Device *v = d != nullptr ? dev_of(d, dev) : nullptr;
    if (v == nullptr || dev_of_stream(d, stream) != v) return kAudioHardwareBadObjectError;
    auto *buf = static_cast<float *>(ioMain);
    if (buf == nullptr) return 0;
    const UInt32 C = v->channels;
    const bool shm = d->shm_ok.load(std::memory_order_acquire);
    ClShmHeader *h = shm ? d->shm.header() : nullptr;
    const int64_t now_ns = host_to_ns(d, mach_absolute_time());
    if (h != nullptr) {
        h->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
        h->driver_heartbeat_ns.store(now_ns, std::memory_order_release);
        h->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
        h->driver_io_frames.store(frames, std::memory_order_relaxed);
        /* follow the engine's stream rate */
        const uint32_t er = h->sample_rate.load(std::memory_order_acquire);
        if (crosslink::engine_alive(*h, now_ns) && (er == 48000u || er == 96000u) && static_cast<Float64>(er) != v->rate.load() &&
            v->pending_rate.load() != static_cast<Float64>(er) && d->host != nullptr) {
            v->pending_rate.store(static_cast<Float64>(er));
            d->host->RequestDeviceConfigurationChange(d->host, v->id, er, nullptr);
        }
    }
    const bool engine = h != nullptr && crosslink::engine_alive(*h, now_ns);
    int32_t *scratch = v == &d->multi ? d->scratch_multi : d->scratch_sys;

    if (op == kAudioServerPlugInIOOperationReadInput) {
        if (!engine) {
            std::memset(buf, 0, static_cast<size_t>(frames) * C * sizeof(float));
            if (h != nullptr && v == &d->multi) h->rx.read_pos.store(h->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            return 0;
        }
        const uint32_t first = std::min<uint32_t>(h->sys_in_first.load(std::memory_order_relaxed), CL_SHM_MAX_CH - 2u);
        const bool multi_running = (h->driver_io_running.load(std::memory_order_acquire) & 1u) != 0u;
        for (UInt32 off = 0u; off < frames; off += kChunk) {
            const UInt32 n = std::min(kChunk, frames - off);
            if (v == &d->multi || !multi_running) {
                /* this device is the consumer of the rx ring */
                const uint32_t lanes = v == &d->multi ? C : first + 2u;
                (void)crosslink::ring_read(h, h->rx, lanes, n, [&](uint32_t c) -> int32_t * {
                    if (v == &d->multi) return scratch + static_cast<size_t>(c) * n;
                    return c >= first ? scratch + static_cast<size_t>(c - first) * n : nullptr;
                });
            } else {
                /* System device next to a running Multitrack device: non-consuming reader of the newest frames */
                const uint64_t w = h->rx.write_pos.load(std::memory_order_acquire);
                if (w - v->peek_pos > h->rx.frames / 2u || v->peek_pos > w) v->peek_pos = w > 2u * n ? w - 2u * n : 0u;
                const uint32_t mask = h->rx.frames - 1u;
                for (uint32_t c = 0u; c < 2u; ++c) {
                    const int32_t *lane = cl_shm_lane(h, &h->rx, first + c);
                    for (uint32_t i = 0u; i < n; ++i) scratch[c * n + i] = (v->peek_pos + i < w) ? lane[(v->peek_pos + i) & mask] : 0;
                }
                v->peek_pos += std::min<uint64_t>(n, w - v->peek_pos);
            }
            for (UInt32 i = 0u; i < n; ++i)
                for (UInt32 c = 0u; c < C; ++c) buf[static_cast<size_t>(off + i) * C + c] = to_float(scratch[static_cast<size_t>(c) * n + i]);
        }
        return 0;
    }
    if (op == kAudioServerPlugInIOOperationWriteMix) {
        if (!engine) return 0; /* nobody listens: discard */
        ClShmRing &r = v == &d->multi ? h->tx : h->sys_tx;
        for (UInt32 off = 0u; off < frames; off += kChunk) {
            const UInt32 n = std::min(kChunk, frames - off);
            for (UInt32 i = 0u; i < n; ++i)
                for (UInt32 c = 0u; c < C; ++c) scratch[static_cast<size_t>(c) * n + i] = to_int24(buf[static_cast<size_t>(off + i) * C + c]);
            crosslink::ring_write(h, r, C, n, [&](uint32_t c) -> const int32_t * { return scratch + static_cast<size_t>(c) * n; });
        }
        return 0;
    }
    return 0;
}

OSStatus EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *) {
    Driver *d = drv(inDriver);
    return (d != nullptr && dev_of(d, dev) != nullptr) ? 0 : kAudioHardwareBadObjectError;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------------------- */
/* factory (named in Info.plist CFPlugInFactories)                                                           */

extern "C" __attribute__((visibility("default"))) void *CrossLinkAudio_Create(CFAllocatorRef, CFUUIDRef requestedType) {
    if (!CFEqual(requestedType, kAudioServerPlugInTypeUUID)) return nullptr;
    if (g_drv == nullptr) {
        g_vtbl = AudioServerPlugInDriverInterface{
            nullptr, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice, AddDeviceClient, RemoveDeviceClient,
            PerformDeviceConfigurationChange, AbortDeviceConfigurationChange, HasProperty, IsPropertySettable, GetPropertyDataSize,
            GetPropertyData, SetPropertyData, StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation, BeginIOOperation, DoIOOperation,
            EndIOOperation };
        static Driver instance;
        instance.vtbl = g_vtbl_ptr;
        g_drv = &instance;
    }
    return g_drv;
}

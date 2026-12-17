#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define kPlugIn_BundleID    "com.inkaarch.widestereo.driver"
#define kDevice_UID         CFSTR("com.inkaarch.widestereo.device")
#define kDevice_ModelUID    CFSTR("com.inkaarch.widestereo.model")
#define kDevice_Name        CFSTR("MacBook Pro Speakers")
#define kDevice_Mfg         CFSTR("WideStereo")

#define kObjectID_PlugIn        1
#define kObjectID_Device        2
#define kObjectID_Stream_Out    3
#define kObjectID_Stream_In     4

#define kRingFrames     16384
#define kRingMask       (kRingFrames - 1)
#define kMaxXTCBuf      256
#define kZeroTSPeriod   16384

// Default Spatial DSP settings
static const float kWidth   = 1.65f;
static const float kXTC     = 0.28f;
static const float kGain    = 0.92f;
static const float kXTCMs   = 0.22f;

static UInt32 gRefCount = 0;
static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t gStateLock = PTHREAD_MUTEX_INITIALIZER;

static Float64 gSampleRate = 44100.0;
static UInt32 gIOClients = 0;
static Float64 gHostTicksPerFrame = 0.0;
static UInt64 gAnchorHostTime = 0;
static UInt64 gNumberTimeStamps = 0;
static Float64 gAnchorSampleTime = 0.0;

// Processed loopback ring buffer (driver writes widened audio, bridge reads)
static float gRingL[kRingFrames];
static float gRingR[kRingFrames];
static _Atomic uint32_t gWriteIdx = 0;
static _Atomic uint32_t gReadIdx = 0;

// XTC delay line
static float gXTCBufL[kMaxXTCBuf];
static float gXTCBufR[kMaxXTCBuf];
static uint32_t gXTCPos = 0;
static uint32_t gXTCDelay = 10;

static void UpdateClockTicks(void) {
    struct mach_timebase_info info;
    mach_timebase_info(&info);
    Float64 freq = (1000000000.0 * (Float64)info.denom) / (Float64)info.numer;
    gHostTicksPerFrame = freq / gSampleRate;
    gXTCDelay = (uint32_t)fmaxf(2.0f, fminf((float)(kMaxXTCBuf - 2), roundf((kXTCMs / 1000.0f) * (float)gSampleRate)));
}

static void FillStreamDesc(AudioStreamBasicDescription *desc, Float64 sr) {
    memset(desc, 0, sizeof(*desc));
    desc->mSampleRate       = sr;
    desc->mFormatID         = kAudioFormatLinearPCM;
    desc->mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    desc->mBytesPerPacket   = 8;
    desc->mFramesPerPacket  = 1;
    desc->mBytesPerFrame    = 8;
    desc->mChannelsPerFrame = 2;
    desc->mBitsPerChannel   = 32;
}

static void ProcessSpatialDSP(const float *inInterleaved, UInt32 frames) {
    uint32_t w = atomic_load_explicit(&gWriteIdx, memory_order_relaxed);
    uint32_t r = atomic_load_explicit(&gReadIdx, memory_order_acquire);
    if ((w - r) > (kRingFrames - frames)) {
        r = w - (kRingFrames / 4);
        atomic_store_explicit(&gReadIdx, r, memory_order_release);
    }

    float norm = 1.0f / fmaxf(0.75f, 1.0f - kXTC * 0.45f);
    uint32_t pos = gXTCPos;
    uint32_t d = gXTCDelay;

    for (UInt32 i = 0; i < frames; ++i) {
        float l = inInterleaved[i * 2];
        float rch = inInterleaved[i * 2 + 1];

        // 1. Mid/Side widening
        float mid = 0.5f * (l + rch);
        float side = 0.5f * (l - rch) * kWidth;
        float wl = mid + side;
        float wr = mid - side;

        // 2. Crosstalk Cancellation
        uint32_t d_idx = (pos + kMaxXTCBuf - d) % kMaxXTCBuf;
        float dl = gXTCBufL[d_idx];
        float dr = gXTCBufR[d_idx];
        gXTCBufL[pos] = wl;
        gXTCBufR[pos] = wr;
        pos = (pos + 1) % kMaxXTCBuf;

        float xl = (wl - kXTC * dr) * norm;
        float xr = (wr - kXTC * dl) * norm;

        // 3. Soft limiter
        uint32_t idx = (w + i) & kRingMask;
        gRingL[idx] = tanhf(xl * kGain);
        gRingR[idx] = tanhf(xr * kGain);
    }
    gXTCPos = pos;
    atomic_store_explicit(&gWriteIdx, w + frames, memory_order_release);
}

// Forward declarations
static HRESULT WS_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG   WS_AddRef(void *inDriver);
static ULONG   WS_Release(void *inDriver);
static OSStatus WS_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus WS_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDesc, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus WS_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus WS_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus WS_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus WS_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static OSStatus WS_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static Boolean  WS_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
static OSStatus WS_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus WS_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
static OSStatus WS_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus WS_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus WS_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus WS_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus WS_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus WS_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus WS_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus WS_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus WS_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    WS_QueryInterface,
    WS_AddRef,
    WS_Release,
    WS_Initialize,
    WS_CreateDevice,
    WS_DestroyDevice,
    WS_AddDeviceClient,
    WS_RemoveDeviceClient,
    WS_PerformDeviceConfigurationChange,
    WS_AbortDeviceConfigurationChange,
    WS_HasProperty,
    WS_IsPropertySettable,
    WS_GetPropertyDataSize,
    WS_GetPropertyData,
    WS_SetPropertyData,
    WS_StartIO,
    WS_StopIO,
    WS_GetZeroTimeStamp,
    WS_WillDoIOOperation,
    WS_BeginIOOperation,
    WS_DoIOOperation,
    WS_EndIOOperation
};

static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;
static AudioServerPlugInDriverRef gDriverRef = &gDriverInterfacePtr;

static HRESULT WS_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    (void)inDriver;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        CFRelease(req);
        gRefCount++;
        *outInterface = gDriverRef;
        return S_OK;
    }
    CFRelease(req);
    *outInterface = NULL;
    return E_NOINTERFACE;
}

static ULONG WS_AddRef(void *inDriver) { (void)inDriver; return ++gRefCount; }
static ULONG WS_Release(void *inDriver) { (void)inDriver; return (gRefCount > 0) ? --gRefCount : 0; }

static OSStatus WS_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    gHost = inHost;
    UpdateClockTicks();
    return noErr;
}

static OSStatus WS_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c, AudioObjectID *o) {
    (void)d; (void)desc; (void)c; (void)o; return kAudioHardwareUnsupportedOperationError;
}
static OSStatus WS_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id) {
    (void)d; (void)id; return kAudioHardwareUnsupportedOperationError;
}
static OSStatus WS_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)id; (void)c; return noErr;
}
static OSStatus WS_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)id; (void)c; return noErr;
}
static OSStatus WS_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *info) {
    (void)d; (void)id; (void)a; (void)info; return noErr;
}
static OSStatus WS_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *info) {
    (void)d; (void)id; (void)a; (void)info; return noErr;
}

static Boolean WS_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr) {
    (void)d; (void)pid;
    if (obj == kObjectID_PlugIn) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioObjectPropertyManufacturer:
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
            case kAudioPlugInPropertyTranslateUIDToDevice:
            case kAudioPlugInPropertyResourceBundle:
                return true;
        }
        return false;
    }
    if (obj == kObjectID_Device) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioObjectPropertyOwnedObjects:
            case kAudioObjectPropertyControlList:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyRelatedDevices:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyStreams:
            case kAudioDevicePropertyNominalSampleRate:
            case kAudioDevicePropertyAvailableNominalSampleRates:
            case kAudioDevicePropertyZeroTimeStampPeriod:
            case kAudioDevicePropertyPreferredChannelsForStereo:
            case kAudioDevicePropertyIsHidden:
                return true;
        }
        return false;
    }
    if (obj == kObjectID_Stream_Out || obj == kObjectID_Stream_In) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                return true;
        }
        return false;
    }
    return false;
}

static OSStatus WS_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, Boolean *out) {
    (void)d; (void)pid;
    *out = false;
    if (obj == kObjectID_Device && addr->mSelector == kAudioDevicePropertyNominalSampleRate) {
        *out = true;
    }
    return noErr;
}

static OSStatus WS_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, UInt32 qs, const void *qd, UInt32 *outSize) {
    (void)d; (void)pid; (void)qs; (void)qd;
    *outSize = 0;

    if (obj == kObjectID_PlugIn) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
                *outSize = sizeof(AudioClassID); return noErr;
            case kAudioObjectPropertyManufacturer:
            case kAudioPlugInPropertyResourceBundle:
                *outSize = sizeof(CFStringRef); return noErr;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
                *outSize = sizeof(AudioObjectID); return noErr;
            case kAudioPlugInPropertyTranslateUIDToDevice:
                *outSize = sizeof(AudioObjectID); return noErr;
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (obj == kObjectID_Device) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyZeroTimeStampPeriod:
            case kAudioDevicePropertyIsHidden:
                *outSize = sizeof(UInt32); return noErr;
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
                *outSize = sizeof(CFStringRef); return noErr;
            case kAudioDevicePropertyRelatedDevices:
                *outSize = sizeof(AudioObjectID); return noErr;
            case kAudioObjectPropertyControlList:
                *outSize = 0; return noErr;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioDevicePropertyStreams:
                if (addr->mScope == kAudioObjectPropertyScopeGlobal) *outSize = 2 * sizeof(AudioObjectID);
                else if (addr->mScope == kAudioDevicePropertyScopeOutput || addr->mScope == kAudioDevicePropertyScopeInput) *outSize = sizeof(AudioObjectID);
                else *outSize = 0;
                return noErr;
            case kAudioDevicePropertyNominalSampleRate:
                *outSize = sizeof(Float64); return noErr;
            case kAudioDevicePropertyAvailableNominalSampleRates:
                *outSize = 2 * sizeof(AudioValueRange); return noErr;
            case kAudioDevicePropertyPreferredChannelsForStereo:
                *outSize = 2 * sizeof(UInt32); return noErr;
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (obj == kObjectID_Stream_Out || obj == kObjectID_Stream_In) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:
                *outSize = sizeof(UInt32); return noErr;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                *outSize = sizeof(AudioStreamBasicDescription); return noErr;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                *outSize = 2 * sizeof(AudioStreamRangedDescription); return noErr;
        }
        return kAudioHardwareUnknownPropertyError;
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus WS_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, UInt32 qs, const void *qd, UInt32 ds, UInt32 *outSize, void *out) {
    (void)d; (void)pid; (void)qs; (void)ds;

    if (obj == kObjectID_PlugIn) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)out = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return noErr;
            case kAudioObjectPropertyClass: *(AudioClassID *)out = kAudioPlugInClassID; *outSize = sizeof(AudioClassID); return noErr;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)out = kAudioObjectPlugInObject; *outSize = sizeof(AudioObjectID); return noErr;
            case kAudioObjectPropertyManufacturer: *(CFStringRef *)out = kDevice_Mfg; *outSize = sizeof(CFStringRef); return noErr;
            case kAudioPlugInPropertyResourceBundle: *(CFStringRef *)out = CFSTR(""); *outSize = sizeof(CFStringRef); return noErr;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
                *(AudioObjectID *)out = kObjectID_Device; *outSize = sizeof(AudioObjectID); return noErr;
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                CFStringRef uid = (qd) ? *(const CFStringRef *)qd : NULL;
                *(AudioObjectID *)out = (uid && CFEqual(uid, kDevice_UID)) ? kObjectID_Device : kAudioObjectUnknown;
                *outSize = sizeof(AudioObjectID);
                return noErr;
            }
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (obj == kObjectID_Device) {
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)out = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return noErr;
            case kAudioObjectPropertyClass: *(AudioClassID *)out = kAudioDeviceClassID; *outSize = sizeof(AudioClassID); return noErr;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)out = kObjectID_PlugIn; *outSize = sizeof(AudioObjectID); return noErr;
            case kAudioObjectPropertyName: *(CFStringRef *)out = kDevice_Name; *outSize = sizeof(CFStringRef); return noErr;
            case kAudioObjectPropertyManufacturer: *(CFStringRef *)out = kDevice_Mfg; *outSize = sizeof(CFStringRef); return noErr;
            case kAudioDevicePropertyDeviceUID: *(CFStringRef *)out = kDevice_UID; *outSize = sizeof(CFStringRef); return noErr;
            case kAudioDevicePropertyModelUID: *(CFStringRef *)out = kDevice_ModelUID; *outSize = sizeof(CFStringRef); return noErr;
            case kAudioDevicePropertyTransportType: *(UInt32 *)out = kAudioDeviceTransportTypeVirtual; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyRelatedDevices: *(AudioObjectID *)out = kObjectID_Device; *outSize = sizeof(AudioObjectID); return noErr;
            case kAudioDevicePropertyClockDomain: *(UInt32 *)out = 0; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyDeviceIsAlive: *(UInt32 *)out = 1; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyDeviceIsRunning: *(UInt32 *)out = (gIOClients > 0) ? 1 : 0; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyDeviceCanBeDefaultDevice: *(UInt32 *)out = 1; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: *(UInt32 *)out = 1; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyLatency: *(UInt32 *)out = 0; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertySafetyOffset: *(UInt32 *)out = 64; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyZeroTimeStampPeriod: *(UInt32 *)out = kZeroTSPeriod; *outSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyIsHidden: *(UInt32 *)out = 0; *outSize = sizeof(UInt32); return noErr;
            case kAudioObjectPropertyControlList: *outSize = 0; return noErr;
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                UInt32 *ch = (UInt32 *)out; ch[0] = 1; ch[1] = 2; *outSize = 2 * sizeof(UInt32); return noErr;
            }
            case kAudioObjectPropertyOwnedObjects:
            case kAudioDevicePropertyStreams: {
                AudioObjectID *list = (AudioObjectID *)out;
                if (addr->mScope == kAudioObjectPropertyScopeGlobal) {
                    list[0] = kObjectID_Stream_Out; list[1] = kObjectID_Stream_In; *outSize = 2 * sizeof(AudioObjectID);
                } else if (addr->mScope == kAudioDevicePropertyScopeOutput) {
                    list[0] = kObjectID_Stream_Out; *outSize = sizeof(AudioObjectID);
                } else if (addr->mScope == kAudioDevicePropertyScopeInput) {
                    list[0] = kObjectID_Stream_In; *outSize = sizeof(AudioObjectID);
                } else {
                    *outSize = 0;
                }
                return noErr;
            }
            case kAudioDevicePropertyNominalSampleRate:
                *(Float64 *)out = gSampleRate; *outSize = sizeof(Float64); return noErr;
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                AudioValueRange *r = (AudioValueRange *)out;
                r[0].mMinimum = 44100.0; r[0].mMaximum = 44100.0;
                r[1].mMinimum = 48000.0; r[1].mMaximum = 48000.0;
                *outSize = 2 * sizeof(AudioValueRange);
                return noErr;
            }
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (obj == kObjectID_Stream_Out || obj == kObjectID_Stream_In) {
        bool is_in = (obj == kObjectID_Stream_In);
        switch (addr->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)out = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return noErr;
            case kAudioObjectPropertyClass: *(AudioClassID *)out = kAudioStreamClassID; *outSize = sizeof(AudioClassID); return noErr;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)out = kObjectID_Device; *outSize = sizeof(AudioObjectID); return noErr;
            case kAudioStreamPropertyIsActive: *(UInt32 *)out = 1; *outSize = sizeof(UInt32); return noErr;
            case kAudioStreamPropertyDirection: *(UInt32 *)out = is_in ? 1 : 0; *outSize = sizeof(UInt32); return noErr;
            case kAudioStreamPropertyTerminalType: *(UInt32 *)out = is_in ? kAudioStreamTerminalTypeLine : kAudioStreamTerminalTypeSpeaker; *outSize = sizeof(UInt32); return noErr;
            case kAudioStreamPropertyStartingChannel: *(UInt32 *)out = 1; *outSize = sizeof(UInt32); return noErr;
            case kAudioStreamPropertyLatency: *(UInt32 *)out = 0; *outSize = sizeof(UInt32); return noErr;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                FillStreamDesc((AudioStreamBasicDescription *)out, gSampleRate);
                *outSize = sizeof(AudioStreamBasicDescription);
                return noErr;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: {
                AudioStreamRangedDescription *rd = (AudioStreamRangedDescription *)out;
                FillStreamDesc(&rd[0].mFormat, 44100.0);
                rd[0].mSampleRateRange.mMinimum = 44100.0; rd[0].mSampleRateRange.mMaximum = 44100.0;
                FillStreamDesc(&rd[1].mFormat, 48000.0);
                rd[1].mSampleRateRange.mMinimum = 48000.0; rd[1].mSampleRateRange.mMaximum = 48000.0;
                *outSize = 2 * sizeof(AudioStreamRangedDescription);
                return noErr;
            }
        }
        return kAudioHardwareUnknownPropertyError;
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus WS_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, UInt32 qs, const void *qd, UInt32 ds, const void *data) {
    (void)d; (void)pid; (void)qs; (void)qd;
    if (obj == kObjectID_Device && addr->mSelector == kAudioDevicePropertyNominalSampleRate && ds == sizeof(Float64)) {
        Float64 sr = *(const Float64 *)data;
        if (sr == 44100.0 || sr == 48000.0) {
            pthread_mutex_lock(&gStateLock);
            gSampleRate = sr;
            UpdateClockTicks();
            pthread_mutex_unlock(&gStateLock);
            return noErr;
        }
    }
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus WS_StartIO(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid) {
    (void)d; (void)id; (void)cid;
    pthread_mutex_lock(&gStateLock);
    if (gIOClients == 0) {
        UpdateClockTicks();
        gAnchorHostTime = mach_absolute_time();
        gNumberTimeStamps = 0;
        gAnchorSampleTime = 0.0;
    }
    gIOClients++;
    pthread_mutex_unlock(&gStateLock);
    return noErr;
}

static OSStatus WS_StopIO(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid) {
    (void)d; (void)id; (void)cid;
    pthread_mutex_lock(&gStateLock);
    if (gIOClients > 0) gIOClients--;
    pthread_mutex_unlock(&gStateLock);
    return noErr;
}

static OSStatus WS_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)d; (void)id; (void)cid;
    UInt64 now = mach_absolute_time();
    Float64 ticksPerCycle = gHostTicksPerFrame * (Float64)kZeroTSPeriod;
    UInt64 nextCycle = gAnchorHostTime + (UInt64)((Float64)(gNumberTimeStamps + 1) * ticksPerCycle);
    if (now >= nextCycle) {
        gNumberTimeStamps++;
    }
    *outSampleTime = (Float64)(gNumberTimeStamps * kZeroTSPeriod);
    *outHostTime = gAnchorHostTime + (UInt64)((Float64)gNumberTimeStamps * ticksPerCycle);
    *outSeed = 1;
    return noErr;
}

static OSStatus WS_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, UInt32 opID, Boolean *outWillDo, Boolean *outInPlace) {
    (void)d; (void)id; (void)cid;
    *outWillDo = false;
    *outInPlace = true;
    if (opID == kAudioServerPlugInIOOperationWriteMix || opID == kAudioServerPlugInIOOperationReadInput) {
        *outWillDo = true;
    }
    return noErr;
}

static OSStatus WS_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, UInt32 opID, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)id; (void)cid; (void)opID; (void)frames; (void)info; return noErr;
}

static OSStatus WS_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 cid, UInt32 opID, UInt32 frames, const AudioServerPlugInIOCycleInfo *info, void *ioMain, void *ioSec) {
    (void)d; (void)dev; (void)cid; (void)info; (void)ioSec;
    if (opID == kAudioServerPlugInIOOperationWriteMix && stream == kObjectID_Stream_Out) {
        ProcessSpatialDSP((const float *)ioMain, frames);
    } else if (opID == kAudioServerPlugInIOOperationReadInput && stream == kObjectID_Stream_In) {
        float *out = (float *)ioMain;
        uint32_t w = atomic_load_explicit(&gWriteIdx, memory_order_acquire);
        uint32_t r = atomic_load_explicit(&gReadIdx, memory_order_relaxed);
        uint32_t avail = w - r;
        for (UInt32 i = 0; i < frames; ++i) {
            if (i < avail) {
                uint32_t idx = (r + i) & kRingMask;
                out[i * 2] = gRingL[idx];
                out[i * 2 + 1] = gRingR[idx];
            } else {
                out[i * 2] = 0.0f;
                out[i * 2 + 1] = 0.0f;
            }
        }
        uint32_t consumed = (avail < frames) ? avail : frames;
        atomic_store_explicit(&gReadIdx, r + consumed, memory_order_release);
    }
    return noErr;
}

static OSStatus WS_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, UInt32 opID, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)id; (void)cid; (void)opID; (void)frames; (void)info; return noErr;
}

void *WideStereo_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (!CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) return NULL;
    gRefCount++;
    return gDriverRef;
}

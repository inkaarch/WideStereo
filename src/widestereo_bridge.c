#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define kVirtualUID CFSTR("com.inkaarch.widestereo.device")
#define RING_FRAMES 8192
#define RING_MASK   (RING_FRAMES - 1)

static volatile sig_atomic_t g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

typedef struct {
    float l[RING_FRAMES];
    float r[RING_FRAMES];
    _Atomic uint32_t w;
    _Atomic uint32_t rd;
    AudioBufferList *abl;
    float *scratch;
    AudioUnit in_unit;
    AudioUnit out_unit;
} Bridge;

static bool has_stereo(AudioDeviceID dev, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = { kAudioDevicePropertyStreamConfiguration, scope, kAudioObjectPropertyElementMaster };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &sz) != noErr || sz == 0) return false;
    AudioBufferList *abl = (AudioBufferList *)malloc(sz);
    UInt32 ch = 0;
    if (abl && AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, abl) == noErr) {
        for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) ch += abl->mBuffers[i].mNumberChannels;
    }
    free(abl);
    return ch >= 2;
}

static AudioDeviceID find_virtual(void) {
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMaster };
    CFStringRef uid = kVirtualUID;
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 sz = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(uid), &uid, &sz, &dev) == noErr) {
        return dev;
    }
    return kAudioObjectUnknown;
}

static AudioDeviceID find_builtin_output(void) {
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMaster };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &sz) != noErr) return kAudioObjectUnknown;
    UInt32 count = sz / sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)malloc(sz);
    AudioDeviceID found = kAudioObjectUnknown;
    if (devs && AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, devs) == noErr) {
        for (UInt32 i = 0; i < count; ++i) {
            if (!has_stereo(devs[i], kAudioDevicePropertyScopeOutput)) continue;
            UInt32 transport = 0;
            UInt32 tsz = sizeof(transport);
            AudioObjectPropertyAddress ta = { kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMaster };
            if (AudioObjectGetPropertyData(devs[i], &ta, 0, NULL, &tsz, &transport) == noErr &&
                transport == kAudioDeviceTransportTypeBuiltIn) {
                found = devs[i];
                break;
            }
        }
    }
    free(devs);
    return found;
}

static OSStatus in_cb(void *ctx, AudioUnitRenderActionFlags *f, const AudioTimeStamp *ts, UInt32 bus, UInt32 n, AudioBufferList *io) {
    (void)io;
    Bridge *b = (Bridge *)ctx;
    if (n > 4096) return noErr;
    b->abl->mNumberBuffers = 1;
    b->abl->mBuffers[0].mNumberChannels = 2;
    b->abl->mBuffers[0].mDataByteSize = n * 8;
    b->abl->mBuffers[0].mData = b->scratch;
    if (AudioUnitRender(b->in_unit, f, ts, bus, n, b->abl) != noErr) return noErr;

    uint32_t w = atomic_load_explicit(&b->w, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&b->rd, memory_order_acquire);
    if ((w - rd) > RING_FRAMES - n) {
        rd = w - (RING_FRAMES / 4);
        atomic_store_explicit(&b->rd, rd, memory_order_release);
    }
    for (UInt32 i = 0; i < n; ++i) {
        uint32_t idx = (w + i) & RING_MASK;
        b->l[idx] = b->scratch[i * 2];
        b->r[idx] = b->scratch[i * 2 + 1];
    }
    atomic_store_explicit(&b->w, w + n, memory_order_release);
    return noErr;
}

static OSStatus out_cb(void *ctx, AudioUnitRenderActionFlags *f, const AudioTimeStamp *ts, UInt32 bus, UInt32 n, AudioBufferList *io) {
    (void)f; (void)ts; (void)bus;
    Bridge *b = (Bridge *)ctx;
    float *out = (float *)io->mBuffers[0].mData;
    uint32_t w = atomic_load_explicit(&b->w, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&b->rd, memory_order_relaxed);
    uint32_t avail = w - rd;
    for (UInt32 i = 0; i < n; ++i) {
        if (i < avail) {
            uint32_t idx = (rd + i) & RING_MASK;
            out[i * 2] = b->l[idx];
            out[i * 2 + 1] = b->r[idx];
        } else {
            out[i * 2] = 0.0f;
            out[i * 2 + 1] = 0.0f;
        }
    }
    atomic_store_explicit(&b->rd, rd + (avail < n ? avail : n), memory_order_release);
    return noErr;
}

static AudioUnit make_unit(bool is_in, AudioDeviceID dev, double sr, AURenderCallback cb, void *ctx) {
    AudioComponentDescription d = { kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0 };
    AudioComponent c = AudioComponentFindNext(NULL, &d);
    AudioUnit u = NULL;
    if (!c || AudioComponentInstanceNew(c, &u) != noErr) return NULL;
    UInt32 ein = is_in ? 1 : 0, eout = is_in ? 0 : 1;
    AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &ein, sizeof(ein));
    AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &eout, sizeof(eout));
    AudioUnitSetProperty(u, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof(dev));

    AudioStreamBasicDescription fmt = { sr, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 8, 1, 8, 2, 32, 0 };
    AURenderCallbackStruct cbs = { cb, ctx };
    if (is_in) {
        AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &fmt, sizeof(fmt));
        AudioUnitSetProperty(u, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, &cbs, sizeof(cbs));
    } else {
        AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
        AudioUnitSetProperty(u, kAudioOutputUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cbs, sizeof(cbs));
    }
    if (AudioUnitInitialize(u) != noErr) { AudioComponentInstanceDispose(u); return NULL; }
    return u;
}

int main(void) {
    AudioDeviceID in_dev = find_virtual();
    AudioDeviceID out_dev = find_builtin_output();
    if (in_dev == kAudioObjectUnknown || out_dev == kAudioObjectUnknown) {
        fprintf(stderr, "WideStereo device or Built-in Output not found.\n");
        return 1;
    }
    Bridge *b = (Bridge *)calloc(1, sizeof(Bridge));
    b->scratch = (float *)calloc(4096 * 2, sizeof(float));
    b->abl = (AudioBufferList *)calloc(1, sizeof(AudioBufferList));
    b->in_unit = make_unit(true, in_dev, 44100.0, in_cb, b);
    b->out_unit = make_unit(false, out_dev, 44100.0, out_cb, b);
    if (!b->in_unit || !b->out_unit) {
        fprintf(stderr, "Failed to start bridge AudioUnits.\n");
        return 1;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    AudioOutputUnitStart(b->in_unit);
    AudioOutputUnitStart(b->out_unit);
    while (g_running) usleep(250000);
    AudioOutputUnitStop(b->out_unit);
    AudioOutputUnitStop(b->in_unit);
    AudioComponentInstanceDispose(b->out_unit);
    AudioComponentInstanceDispose(b->in_unit);
    free(b->abl); free(b->scratch); free(b);
    return 0;
}

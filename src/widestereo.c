#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <sys/select.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define RING_FRAMES 8192
#define RING_MASK   (RING_FRAMES - 1)
#define MAX_XTC_BUF 256

static volatile sig_atomic_t g_running = 1;

typedef struct {
    float left[RING_FRAMES];
    float right[RING_FRAMES];
    _Atomic uint32_t write_idx;
    _Atomic uint32_t read_idx;

    // DSP state
    float xtc_buf_l[MAX_XTC_BUF];
    float xtc_buf_r[MAX_XTC_BUF];
    uint32_t xtc_pos;
    uint32_t xtc_delay;

    // Live-tunable parameters
    _Atomic float width;
    _Atomic float xtc;
    _Atomic float gain;
    _Atomic bool bypass;

    // Temp input render buffer
    AudioBufferList *in_abl;
    float *in_scratch;
    uint32_t in_scratch_frames;
    AudioUnit input_unit;
    AudioUnit output_unit;
    double sample_rate;
} AppState;

static void handle_sigint(int sig) {
    (void)sig;
    g_running = 0;
}

static bool cfstring_contains_ci(CFStringRef str, const char *needle) {
    if (!str) return false;
    char buf[256];
    if (!CFStringGetCString(str, buf, sizeof(buf), kCFStringEncodingUTF8)) return false;
    for (char *p = buf; *p; ++p) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    char low[128];
    size_t i = 0;
    for (; needle[i] && i < sizeof(low) - 1; ++i) {
        char c = needle[i];
        low[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    low[i] = '\0';
    return strstr(buf, low) != NULL;
}

static uint32_t get_channel_count(AudioDeviceID dev, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        scope,
        kAudioObjectPropertyElementMaster
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &addr, 0, NULL, &size) != noErr || size == 0) {
        return 0;
    }
    AudioBufferList *abl = (AudioBufferList *)malloc(size);
    if (!abl) return 0;
    uint32_t channels = 0;
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, abl) == noErr) {
        for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) {
            channels += abl->mBuffers[i].mNumberChannels;
        }
    }
    free(abl);
    return channels;
}

static AudioDeviceID find_device(const char *needle, bool is_input) {
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMaster
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr) {
        return kAudioObjectUnknown;
    }
    UInt32 count = size / sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)malloc(size);
    if (!devs) return kAudioObjectUnknown;
    AudioDeviceID found = kAudioObjectUnknown;

    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, devs) == noErr) {
        AudioObjectPropertyScope scope = is_input ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput;
        for (UInt32 i = 0; i < count; ++i) {
            if (get_channel_count(devs[i], scope) < 2) continue;
            CFStringRef name = NULL;
            UInt32 nsize = sizeof(name);
            AudioObjectPropertyAddress naddr = {
                kAudioObjectPropertyName,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMaster
            };
            if (AudioObjectGetPropertyData(devs[i], &naddr, 0, NULL, &nsize, &name) == noErr && name) {
                bool match = cfstring_contains_ci(name, needle);
                CFRelease(name);
                if (match) {
                    found = devs[i];
                    break;
                }
            }
        }
    }
    free(devs);
    return found;
}

static void list_devices(void) {
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMaster
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr) return;
    UInt32 count = size / sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)malloc(size);
    if (!devs) return;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, devs) == noErr) {
        for (UInt32 i = 0; i < count; ++i) {
            uint32_t ins = get_channel_count(devs[i], kAudioDevicePropertyScopeInput);
            uint32_t outs = get_channel_count(devs[i], kAudioDevicePropertyScopeOutput);
            CFStringRef name = NULL;
            UInt32 nsize = sizeof(name);
            AudioObjectPropertyAddress naddr = {
                kAudioObjectPropertyName,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMaster
            };
            char buf[256] = "Unknown";
            if (AudioObjectGetPropertyData(devs[i], &naddr, 0, NULL, &nsize, &name) == noErr && name) {
                CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
                CFRelease(name);
            }
            printf("  [%u] %s (in=%u, out=%u)\n", (unsigned)devs[i], buf, ins, outs);
        }
    }
    free(devs);
}

static OSStatus input_callback(
    void *inRefCon,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
) {
    (void)ioData;
    AppState *st = (AppState *)inRefCon;
    if (inNumberFrames > st->in_scratch_frames) return noErr;

    st->in_abl->mNumberBuffers = 1;
    st->in_abl->mBuffers[0].mNumberChannels = 2;
    st->in_abl->mBuffers[0].mDataByteSize = inNumberFrames * 2 * sizeof(float);
    st->in_abl->mBuffers[0].mData = st->in_scratch;

    OSStatus err = AudioUnitRender(st->input_unit, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, st->in_abl);
    if (err != noErr) return err;

    uint32_t w = atomic_load_explicit(&st->write_idx, memory_order_relaxed);
    uint32_t r = atomic_load_explicit(&st->read_idx, memory_order_acquire);
    uint32_t used = w - r;
    if (used > RING_FRAMES - inNumberFrames) {
        // Keep buffer from drifting into huge latency
        r = w - (RING_FRAMES / 4);
        atomic_store_explicit(&st->read_idx, r, memory_order_release);
    }

    for (UInt32 i = 0; i < inNumberFrames; ++i) {
        uint32_t idx = (w + i) & RING_MASK;
        st->left[idx] = st->in_scratch[i * 2];
        st->right[idx] = st->in_scratch[i * 2 + 1];
    }
    atomic_store_explicit(&st->write_idx, w + inNumberFrames, memory_order_release);
    return noErr;
}

static OSStatus output_callback(
    void *inRefCon,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
) {
    (void)ioActionFlags;
    (void)inTimeStamp;
    (void)inBusNumber;
    AppState *st = (AppState *)inRefCon;
    float *out = (float *)ioData->mBuffers[0].mData;

    uint32_t w = atomic_load_explicit(&st->write_idx, memory_order_acquire);
    uint32_t r = atomic_load_explicit(&st->read_idx, memory_order_relaxed);
    uint32_t avail = w - r;

    float width = atomic_load_explicit(&st->width, memory_order_relaxed);
    float xtc = atomic_load_explicit(&st->xtc, memory_order_relaxed);
    float gain = atomic_load_explicit(&st->gain, memory_order_relaxed);
    bool bypass = atomic_load_explicit(&st->bypass, memory_order_relaxed);
    float norm = 1.0f / fmaxf(0.75f, 1.0f - xtc * 0.45f);

    uint32_t d = st->xtc_delay;
    uint32_t pos = st->xtc_pos;

    for (UInt32 i = 0; i < inNumberFrames; ++i) {
        float l = 0.0f, rch = 0.0f;
        if (i < avail) {
            uint32_t idx = (r + i) & RING_MASK;
            l = st->left[idx];
            rch = st->right[idx];
        }

        if (!bypass) {
            // 1. Mid/Side stereo widening
            float mid = 0.5f * (l + rch);
            float side = 0.5f * (l - rch) * width;
            float wl = mid + side;
            float wr = mid - side;

            // 2. Speaker Crosstalk Cancellation (XTC)
            uint32_t d_idx = (pos + MAX_XTC_BUF - d) % MAX_XTC_BUF;
            float dl = st->xtc_buf_l[d_idx];
            float dr = st->xtc_buf_r[d_idx];
            st->xtc_buf_l[pos] = wl;
            st->xtc_buf_r[pos] = wr;
            pos = (pos + 1) % MAX_XTC_BUF;

            if (xtc > 0.005f) {
                float xl = (wl - xtc * dr) * norm;
                float xr = (wr - xtc * dl) * norm;
                wl = xl;
                wr = xr;
            }

            // 3. Soft limiter (tanhf)
            l = tanhf(wl * gain);
            rch = tanhf(wr * gain);
        }

        out[i * 2] = l;
        out[i * 2 + 1] = rch;
    }
    st->xtc_pos = pos;
    uint32_t consumed = (avail < inNumberFrames) ? avail : inNumberFrames;
    atomic_store_explicit(&st->read_idx, r + consumed, memory_order_release);
    return noErr;
}

static AudioUnit create_hal_unit(bool is_input, AudioDeviceID dev, double sr, AURenderCallback cb, void *ctx) {
    AudioComponentDescription desc = {
        kAudioUnitType_Output,
        kAudioUnitSubType_HALOutput,
        kAudioUnitManufacturer_Apple,
        0, 0
    };
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) return NULL;
    AudioUnit unit = NULL;
    if (AudioComponentInstanceNew(comp, &unit) != noErr) return NULL;

    UInt32 enable_in = is_input ? 1 : 0;
    UInt32 enable_out = is_input ? 0 : 1;
    AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &enable_in, sizeof(enable_in));
    AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &enable_out, sizeof(enable_out));
    AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof(dev));

    AudioStreamBasicDescription fmt = {0};
    fmt.mSampleRate = sr;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mBytesPerPacket = 8;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = 8;
    fmt.mChannelsPerFrame = 2;
    fmt.mBitsPerChannel = 32;

    if (is_input) {
        AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &fmt, sizeof(fmt));
        AURenderCallbackStruct cbs = {cb, ctx};
        AudioUnitSetProperty(unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, &cbs, sizeof(cbs));
    } else {
        AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
        AURenderCallbackStruct cbs = {cb, ctx};
        AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cbs, sizeof(cbs));
    }

    if (AudioUnitInitialize(unit) != noErr) {
        AudioComponentInstanceDispose(unit);
        return NULL;
    }
    return unit;
}

static void print_status(AppState *st) {
    bool bp = atomic_load(&st->bypass);
    float w = atomic_load(&st->width);
    float x = atomic_load(&st->xtc);
    printf("\r%s | width=%.2f | xtc=%.2f   ", bp ? "BYPASS (original)" : "WIDESTEREO ON    ", w, x);
    fflush(stdout);
}

int main(int argc, char **argv) {
    float init_width = 1.65f;
    float init_xtc = 0.28f;
    float init_gain = 0.92f;
    float xtc_ms = 0.22f;
    double sr = 44100.0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--list") == 0) {
            list_devices();
            return 0;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            init_width = strtof(argv[++i], NULL);
        } else if (strcmp(argv[i], "--xtc") == 0 && i + 1 < argc) {
            init_xtc = strtof(argv[++i], NULL);
        } else if (strcmp(argv[i], "--xtc-ms") == 0 && i + 1 < argc) {
            xtc_ms = strtof(argv[++i], NULL);
        } else if (strcmp(argv[i], "--gain") == 0 && i + 1 < argc) {
            init_gain = strtof(argv[++i], NULL);
        } else if (strcmp(argv[i], "--sr") == 0 && i + 1 < argc) {
            sr = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: widestereo [--width 1.65] [--xtc 0.28] [--xtc-ms 0.22] [--gain 0.92] [--sr 44100] [--list]\n");
            return 0;
        }
    }

    AudioDeviceID in_dev = find_device("blackhole", true);
    AudioDeviceID out_dev = find_device("built-in output", false);
    if (out_dev == kAudioObjectUnknown) out_dev = find_device("macbook pro speakers", false);

    if (in_dev == kAudioObjectUnknown || out_dev == kAudioObjectUnknown) {
        fprintf(stderr, "BlackHole 2ch or Built-in Output not found.\n");
        list_devices();
        return 1;
    }

    AppState *st = (AppState *)calloc(1, sizeof(AppState));
    st->sample_rate = sr;
    st->xtc_delay = (uint32_t)fmaxf(2.0f, fminf((float)(MAX_XTC_BUF - 2), roundf((xtc_ms / 1000.0f) * (float)sr)));
    atomic_init(&st->width, fmaxf(0.5f, fminf(3.0f, init_width)));
    atomic_init(&st->xtc, fmaxf(0.0f, fminf(0.65f, init_xtc)));
    atomic_init(&st->gain, fmaxf(0.2f, fminf(1.5f, init_gain)));
    atomic_init(&st->bypass, false);

    st->in_scratch_frames = 4096;
    st->in_scratch = (float *)calloc(st->in_scratch_frames * 2, sizeof(float));
    st->in_abl = (AudioBufferList *)calloc(1, sizeof(AudioBufferList));

    st->input_unit = create_hal_unit(true, in_dev, sr, input_callback, st);
    st->output_unit = create_hal_unit(false, out_dev, sr, output_callback, st);
    if (!st->input_unit || !st->output_unit) {
        fprintf(stderr, "Failed to initialize CoreAudio units.\n");
        return 1;
    }

    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    AudioOutputUnitStart(st->input_unit);
    AudioOutputUnitStart(st->output_unit);

    bool interactive = isatty(STDIN_FILENO);
    struct termios old_t, new_t;
    if (interactive) {
        tcgetattr(STDIN_FILENO, &old_t);
        new_t = old_t;
        new_t.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &new_t);
        printf("WideStereo (native CoreAudio, %.0f Hz, xtc_delay=%u samples)\n", sr, st->xtc_delay);
        printf("Output macOS -> BlackHole 2ch | Keys: [ / ] width | - / = xtc | Space bypass | q quit\n");
        print_status(st);
    }

    while (g_running) {
        if (interactive) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(STDIN_FILENO, &fds);
            struct timeval tv = {0, 50000};
            if (select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) > 0) {
                char c = 0;
                if (read(STDIN_FILENO, &c, 1) == 1) {
                    if (c == 'q' || c == 'Q') {
                        break;
                    } else if (c == ' ') {
                        atomic_store(&st->bypass, !atomic_load(&st->bypass));
                    } else if (c == '[') {
                        atomic_store(&st->width, fmaxf(0.5f, atomic_load(&st->width) - 0.1f));
                    } else if (c == ']') {
                        atomic_store(&st->width, fminf(3.0f, atomic_load(&st->width) + 0.1f));
                    } else if (c == '-') {
                        atomic_store(&st->xtc, fmaxf(0.0f, atomic_load(&st->xtc) - 0.05f));
                    } else if (c == '=' || c == '+') {
                        atomic_store(&st->xtc, fminf(0.65f, atomic_load(&st->xtc) + 0.05f));
                    }
                    print_status(st);
                }
            }
        } else {
            usleep(200000);
        }
    }

    if (interactive) {
        tcsetattr(STDIN_FILENO, TCSANOW, &old_t);
        printf("\nStopped.\n");
    }

    AudioOutputUnitStop(st->output_unit);
    AudioOutputUnitStop(st->input_unit);
    AudioComponentInstanceDispose(st->output_unit);
    AudioComponentInstanceDispose(st->input_unit);
    free(st->in_abl);
    free(st->in_scratch);
    free(st);
    return 0;
}

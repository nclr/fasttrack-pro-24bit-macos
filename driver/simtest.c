/* Runs the plug-in's streaming code against a simulated card and clock: no hardware, no
 * sound, a few seconds. Every sample carries its own sample time, so a cut, a repeat or a
 * wrong delay shows in what reaches the "card". Run with: make -C driver sim */
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>

static double g_now; /* simulated host time, ms */
static uint64_t sim_ticks(void);
#define mach_absolute_time sim_ticks
#define IOServiceGetMatchingService(port, match) ((void)(match), (io_service_t)0) /* never touch a real card */
#ifndef DRIVER
#define DRIVER "FastTrack24.c"
#endif
#include DRIVER

static double g_ticks_per_ms, g_ppm; /* the card's bus runs this much faster than the host */
static uint64_t sim_ticks(void) { return (uint64_t)((g_now + 1000) * g_ticks_per_ms); }
static double bus_now(void) { return g_now * (1 + g_ppm * 1e-6) + 5000; }

/* ---- the card ---- */
typedef struct { int k; UInt64 frame; uint8_t *buf; IOUSBIsocFrame *fl; void *ref; } Xfer;
static Xfer g_q[64];
static int g_nq;
static int64_t g_next[NIF];                /* sample expected next on each output pair, -1 in silence */
static int g_begun[NIF];                   /* the current playback has reached the card */
static int g_cuts, g_wrong, g_samples;
static double g_delay_lo, g_delay_hi;      /* sample time to USB frame, in samples */
static int64_t g_t, g_t0;                  /* Core Audio: next sample time to write, and the first one */

static IOReturn f_bus(void *s, UInt64 *f, AbsoluteTime *at) {
    (void)s;
    uint64_t t = sim_ticks();
    *f = (UInt64)bus_now();
    memcpy(at, &t, sizeof t);
    return 0;
}
static IOReturn f_write(void *s, UInt8 pipe, void *buf, UInt64 frame, UInt32 n, IOUSBIsocFrame *fl, IOAsyncCallback1 cb, void *ref) {
    (void)pipe; (void)n; (void)cb;
    if ((double)frame < bus_now() + 1) return kIOReturnIsoTooOld;
    g_q[g_nq++] = (Xfer){s == (void *)g_if[1], frame, buf, fl, ref};
    return 0;
}
static IOReturn f_pipe(void *s, UInt8 p, UInt8 *d, UInt8 *n, UInt8 *t, UInt16 *m, UInt8 *i) {
    (void)s; (void)p;
    *d = kUSBOut; *n = 3; *t = kUSBIsoc; *m = 294; *i = 1;
    return 0;
}
static IOReturn f_ctl(void *s, UInt8 p, IOUSBDevRequest *r) { (void)s; (void)p; (void)r; return 0; }
static IOUSBInterfaceInterface650 g_vt = {.GetBusFrameNumber = f_bus, .WriteIsochPipeAsync = f_write, .GetPipeProperties = f_pipe, .ControlRequest = f_ctl};
static IOUSBInterfaceInterface650 *g_fake[NIF] = {&g_vt, &g_vt};

static int32_t get24(const uint8_t *p) { return (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8) >> 8; }
enum { TAG = 1000 }; /* sample time t is sent as t + TAG, loud enough not to count as silence */

static void hear(const Xfer *x) {
    const uint8_t *p = x->buf;
    for (int f = 0; f < FRAMES_PER_SLOT; f++) {
        double host_ms = ((double)(x->frame + (UInt64)f) - 5000) / (1 + g_ppm * 1e-6);
        double dev = (host_ms + 1000 - (double)g_anchor / g_ticks_per_ms) * atomic_load(&g_rate) / 1000;
        for (int i = 0; i < x->fl[f].frReqCount / 6; i++, p += 6) {
            int32_t l = get24(p), r = get24(p + 3);
            if (l != -r) g_wrong++;
            if (!l) {
                g_next[x->k] = -1;
                continue;
            }
            int64_t t = l - TAG;
            if (t == g_t0) g_begun[x->k] = 1; /* a playback may begin at any point, but only with its first sample */
            else if (t != g_next[x->k]) g_cuts++;
            g_next[x->k] = t + 1;
            g_samples++;
            if (!g_begun[x->k]) continue; /* the end of the playback before */
            double delay = dev + i - (double)t;
            if (delay < g_delay_lo) g_delay_lo = delay;
            if (delay > g_delay_hi) g_delay_hi = delay;
        }
        x->fl[f].frActCount = x->fl[f].frReqCount;
    }
}

/* ---- Core Audio ---- */
static UInt32 g_block;
static double g_io_late;  /* how late Core Audio writes, ms */
static double g_stall_until; /* the USB thread does not run before this */
static int g_resets;

static void start_io(UInt32 block) {
    StartIO(NULL, kObjDevice, 1);
    g_block = block;
    g_t = g_t0 = 2 * block + 92; /* as measured with Core Audio */
    g_begun[0] = g_begun[1] = 0;
    service();
}

static void run(double ms, int io) {
    static float a[4096 * 2], b[4096 * 2];
    for (double end = g_now + ms; g_now < end; g_now += 0.125) {
        double dev = (double)(sim_ticks() - g_anchor) / g_ticks_per_frame;
        while (io && dev >= (double)(g_t - g_block) + g_io_late * atomic_load(&g_rate) / 1000) { /* a block is written one block ahead */
            for (UInt32 i = 0; i < g_block; i++) {
                a[2 * i] = b[2 * i] = (float)(g_t + i + TAG) / 8388608.0f;
                a[2 * i + 1] = b[2 * i + 1] = -a[2 * i];
            }
            AudioServerPlugInIOCycleInfo info = {0};
            info.mOutputTime.mSampleTime = (Float64)g_t;
            DoIOOperation(NULL, kObjDevice, kObjStream, 1, kAudioServerPlugInIOOperationWriteMix, g_block, &info, a, NULL);
            DoIOOperation(NULL, kObjDevice, kObjStream2, 1, kAudioServerPlugInIOOperationWriteMix, g_block, &info, b, NULL);
            g_t += g_block;
        }
        if (g_now < g_stall_until) continue;
        while (g_nq && bus_now() >= (double)(g_q[0].frame + FRAMES_PER_SLOT)) {
            Xfer x = g_q[0];
            memmove(g_q, g_q + 1, (size_t)--g_nq * sizeof *g_q);
            hear(&x);
            on_done(x.ref, kIOReturnSuccess, x.fl);
        }
        if (g_parked) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, false);
        if (g_state == ST_READY && !g_fresh) { /* the plug-in would re-enumerate the card here */
            g_resets++;
            g_fresh = 1;
        }
        if (g_state == ST_READY) service();
    }
}

static int g_failed;
static void check(const char *what, int ok) {
    printf("  %-4s %s: %d cuts, %u gaps, %u underruns, %d resets, delay %.0f..%.0f samples\n", ok ? "ok" : "FAIL", what, g_cuts, g_gaps,
           g_underruns, g_resets, g_delay_lo, g_delay_hi);
    g_failed += !ok;
}
static void fresh(double rate, double ppm) {
    for (int guard = 0; g_state != ST_READY && guard < 100; guard++) run(100, 0);
    atomic_store(&g_rate, rate);
    g_ticks_per_frame = g_host_ticks_per_sec / rate;
    g_ppm = ppm;
    g_cuts = g_wrong = g_samples = g_resets = 0;
    g_gaps = g_underruns = g_usb_errors = 0;
    g_delay_lo = 1e9;
    g_delay_hi = -1e9;
    g_io_late = 0;
}
static int clean(void) { return !g_cuts && !g_wrong && !g_gaps && !g_underruns && !g_resets && !g_usb_errors; }
static int on_time(double slack) { return fabs(g_delay_lo - latency_frames()) < slack && fabs(g_delay_hi - latency_frames()) < slack; }
static int all_played(void) { return g_samples == NIF * (g_t - g_t0); }

static void expect(const char *what, int ok) {
    printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
    g_failed += !ok;
}

/* Where Core Audio puts each channel of common formats, going by the layout the device reports:
 * everything but the LFE belongs on the stereo pair, nothing on outputs 3-4. */
static void test_layout(void) {
    static const struct { const char *what; AudioChannelLayoutTag tag; int n, lfe; } in[] = {
        {"mono", kAudioChannelLayoutTag_Mono, 1, -1},
        {"stereo", kAudioChannelLayoutTag_Stereo, 2, -1},
        {"5.1", kAudioChannelLayoutTag_MPEG_5_1_A, 6, 3},
        {"7.1", kAudioChannelLayoutTag_MPEG_7_1_C, 8, 3},
    };
    puts("channel layout:");
    AudioObjectPropertyAddress a = {kAudioDevicePropertyPreferredChannelLayout, kAudioObjectPropertyScopeOutput, 0};
    union { AudioChannelLayout l; uint8_t bytes[512]; } dev = {0};
    UInt32 size = 0, got = 0, pair[2] = {0};
    OSStatus s = GetPropertyDataSize(NULL, kObjDevice, 0, &a, 0, NULL, &size);
    if (!s) s = GetPropertyData(NULL, kObjDevice, 0, &a, 0, NULL, size, &got, &dev);
    expect("one label for each output", !s && got == size && dev.l.mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions &&
          dev.l.mNumberChannelDescriptions == NOUT && size == offsetof(AudioChannelLayout, mChannelDescriptions[NOUT]));
    a.mSelector = kAudioDevicePropertyPreferredChannelsForStereo;
    s = GetPropertyData(NULL, kObjDevice, 0, &a, 0, NULL, sizeof pair, &got, pair);
    expect("left and right are the stereo pair", !s && pair[0] == 1 && pair[1] == 2 && dev.l.mNumberChannelDescriptions >= 2 &&
          dev.l.mChannelDescriptions[0].mChannelLabel == kAudioChannelLabel_Left &&
          dev.l.mChannelDescriptions[1].mChannelLabel == kAudioChannelLabel_Right);
    for (size_t k = 0; k < sizeof in / sizeof *in; k++) {
        AudioChannelLayout from = {.mChannelLayoutTag = in[k].tag};
        const AudioChannelLayout *io[2] = {&from, &dev.l};
        Float32 mix[8][NOUT] = {{0}};
        size = (UInt32)(sizeof mix[0] * (size_t)in[k].n);
        int ok = AudioFormatGetProperty(kAudioFormatProperty_MatrixMixMap, sizeof io, io, &size, mix) == 0;
        for (int c = 0; c < in[k].n; c++) ok &= (c == in[k].lfe || mix[c][0] > 0 || mix[c][1] > 0) && mix[c][2] == 0 && mix[c][3] == 0;
        if (in[k].n != 2) ok &= mix[in[k].n == 1 ? 0 : 2][0] == mix[in[k].n == 1 ? 0 : 2][1]; /* mono and centre: in the middle */
        expect(in[k].what, ok);
    }
}

int main(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    g_host_ticks_per_sec = 1e9 * tb.denom / tb.numer;
    g_ticks_per_ms = g_host_ticks_per_sec / 1000;
    g_ticks_per_frame = g_host_ticks_per_sec / 48000;
    g_usb_rl = CFRunLoopGetCurrent();
    for (int k = 0; k < NIF; k++) g_if[k] = &g_fake[k];
    g_state = ST_READY;
    g_fresh = 1;
    char what[99];

    test_layout();

    puts("every block size, both rates, card clock 100 ppm off:");
    const UInt32 blocks[] = {15, 512, 1024, 2048, 4096};
    for (int i = 0; i < 5; i++)
        for (int r = 0; r < NRATES; r++) {
            fresh(RATES[r], i & 1 ? 100 : -100);
            start_io(blocks[i]);
            run(4000, 1);
            StopIO(NULL, kObjDevice, 1);
            run(400, 0);
            snprintf(what, sizeof what, "blocks of %u at %.0f Hz", blocks[i], RATES[r]);
            check(what, clean() && all_played() && on_time(100) && g_state == ST_READY);
        }

    puts("Core Audio writing 15 ms late:");
    for (int i = 0; i < 2; i++) {
        fresh(48000, 0);
        g_io_late = 15;
        start_io(i ? 4096 : 512);
        run(4000, 1);
        StopIO(NULL, kObjDevice, 1);
        run(400, 0);
        check(i ? "blocks of 4096" : "blocks of 512", clean() && all_played());
    }

    puts("a long playback on a card clock 100 ppm fast, then the other sample rate:");
    fresh(48000, 100);
    start_io(4096);
    run(170000, 1); /* the 24-bit tags end just after this */
    StopIO(NULL, kObjDevice, 1);
    int ok = clean() && on_time(100);
    double lo = g_delay_lo, hi = g_delay_hi; /* what is still queued can't be timed on the new rate's clock */
    atomic_store(&g_rate, 44100);
    g_ticks_per_frame = g_host_ticks_per_sec / 44100;
    run(100, 0);
    g_delay_lo = lo;
    g_delay_hi = hi;
    check("170 s at 48 kHz, stopped at once", ok && clean() && g_state == ST_READY);
    fresh(44100, 100);
    start_io(4096);
    run(4000, 1);
    StopIO(NULL, kObjDevice, 1);
    run(400, 0);
    check("then 44.1 kHz", clean() && all_played() && on_time(100));

    puts("USB thread starved from the moment IO stops (background priority):");
    for (int i = 0; i < 5; i++) {
        const double at[] = {0, 5, 20, 40, 100};
        fresh(48000, 0);
        start_io(4096);
        run(1000, 1);
        StopIO(NULL, kObjDevice, 1);
        run(at[i], 0);
        g_stall_until = g_now + 300;
        run(6000, 0);
        snprintf(what, sizeof what, "starved after %.0f ms", at[i]);
        check(what, clean() && g_state == ST_READY);
    }

    puts("IO stops and starts again within 20 ms:");
    fresh(48000, 0);
    for (int i = 0; i < 20; i++) {
        start_io(512);
        run(200 + i, 1);
        StopIO(NULL, kObjDevice, 1);
        run(i, 0);
    }
    run(400, 0);
    check("20 times", clean() && g_state == ST_READY);

    puts("starved after IO stops, and a new playback starts meanwhile:");
    fresh(48000, 0);
    for (int i = 0; i < 20; i++) {
        start_io(4096);
        run(300, 1);
        StopIO(NULL, kObjDevice, 1);
        g_stall_until = g_now + 60 + 10 * i;
        run(50 + 10 * i, 0);
    }
    run(400, 0);
    check("20 times", clean() && g_state == ST_READY);

    puts("USB thread starved during playback:");
    fresh(48000, 0);
    start_io(4096);
    for (int i = 0; i < 10; i++) {
        run(300, 1);
        g_stall_until = g_now + 20;
    }
    StopIO(NULL, kObjDevice, 1);
    run(400, 0);
    check("20 ms, ten times: no effect", clean() && all_played() && on_time(100));
    fresh(48000, 0);
    start_io(512);
    run(1000, 1);
    g_stall_until = g_now + 80;
    run(1000, 1);
    int gaps = g_gaps;
    g_delay_lo = 1e9;
    g_delay_hi = -1e9;
    run(1000, 1);
    int back = on_time(100);
    StopIO(NULL, kObjDevice, 1);
    run(400, 0);
    check("80 ms: one gap, back on time, card reset afterwards", gaps == 1 && g_gaps == 1 && back && g_resets == 1 && g_cuts == NIF);

    printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed != 0;
}

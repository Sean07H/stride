/* lib_demo_services.c — S5 runtime services demo (headless).
 *
 * Exercises, against the particles library:
 *   - per-kernel CPU timers (stride_stats_*): calls accumulate,
 *     reset zeroes, last/total are sane
 *   - asset loaders from stride_runtime.h: text read, CSV parse,
 *     missing-file handling
 *   - audio hook: StrideTone rendered through the StrideAudio
 *     callback into a buffer, then written out as a WAV file sink
 *   - camera/draw helpers (only under xvfb with
 *     STRIDE_SERVICES_GL=1: opens a 64x48 window, draws points
 *     and a billboard, presents)
 *
 * Build:
 *   python3 stride.py compile examples/particles.stride --lib -o particles_lib
 *   gcc -O2 -std=c11 -I. -Iruntime examples/lib_demo_services.c \
 *       particles_lib -o /tmp/lib_demo_services -lm -fopenmp -lX11
 * Run: /tmp/lib_demo_services  (exit 0 + PASS line on success)
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "particles_lib.h"
#include "stride_runtime.h"

static int failures = 0;
#define CHECK(cond, msg)                                        \
    do {                                                        \
        if (!(cond)) {                                          \
            printf("FAIL: %s (line %d)\n", msg, __LINE__);      \
            failures++;                                         \
        }                                                       \
    } while (0)

/* WAV file sink: collects rendered blocks, writes a 16-bit PCM WAV. */
typedef struct {
    FILE *f;
    long data_bytes;
    int rate;
} WavSink;

static void wav_sink_begin(WavSink *w, const char *path, int rate) {
    w->f = fopen(path, "wb");
    w->data_bytes = 0;
    w->rate = rate;
}

static void wav_sink_cb(void *ud, int16_t *frames, int nframes) {
    WavSink *w = (WavSink *)ud;
    if (!w->f) return;
    fwrite(frames, sizeof(int16_t), (size_t)nframes, w->f);
    w->data_bytes += (long)nframes * 2;
}

static void wav_sink_end(WavSink *w) {
    if (!w->f) return;
    long data = w->data_bytes;
    /* Patch header: sizes were unknown while streaming. */
    uint32_t riff_size = (uint32_t)(36 + data);
    uint32_t byte_rate = (uint32_t)(w->rate * 2);
    uint16_t block_align = 2, bits = 16;
    fseek(w->f, 4, SEEK_SET);  fwrite(&riff_size, 4, 1, w->f);
    fseek(w->f, 24, SEEK_SET); fwrite(&byte_rate, 4, 1, w->f);
    fseek(w->f, 32, SEEK_SET); fwrite(&block_align, 2, 1, w->f);
    fseek(w->f, 34, SEEK_SET); fwrite(&bits, 2, 1, w->f);
    fseek(w->f, 40, SEEK_SET);
    uint32_t d32 = (uint32_t)data;
    fwrite(&d32, 4, 1, w->f);
    fclose(w->f);
    w->f = NULL;
}

static void wav_header_placeholder(WavSink *w) {
    /* 44-byte canonical PCM header; sizes patched in wav_sink_end. */
    fwrite("RIFF", 1, 4, w->f);
    uint32_t zero32 = 0; fwrite(&zero32, 4, 1, w->f);
    fwrite("WAVEfmt ", 1, 8, w->f);
    uint32_t fmt_size = 16; fwrite(&fmt_size, 4, 1, w->f);
    uint16_t fmt = 1, channels = 1; fwrite(&fmt, 2, 1, w->f); fwrite(&channels, 2, 1, w->f);
    uint32_t rate = (uint32_t)w->rate; fwrite(&rate, 4, 1, w->f);
    fwrite(&zero32, 4, 1, w->f);
    uint16_t align = 2, bits = 16; fwrite(&align, 2, 1, w->f); fwrite(&bits, 2, 1, w->f);
    fwrite("data", 1, 4, w->f);
    fwrite(&zero32, 4, 1, w->f);
}

int main(void) {
    if (!stride_create_all()) { printf("FAIL: create\n"); return 1; }
    stride_Particles_set_count(200000);

    /* ---- per-kernel timers ---- */
    stride_stats_reset();
    CHECK(stride_stats_step_calls() == 0, "stats start at 0 calls");
    kernel_step(0.016f, 0.999f);  /* warmup */
    kernel_step(0.016f, 0.999f);
    kernel_step(0.016f, 0.999f);
    CHECK(stride_stats_step_calls() == 3, "stats count 3 calls");
    CHECK(stride_stats_step_last_ms() > 0.0, "stats last_ms > 0");
    CHECK(stride_stats_step_total_ms() >= stride_stats_step_last_ms(),
          "stats total >= last");
    printf("stats: calls=%lld last_ms=%.3f total_ms=%.3f\n",
           stride_stats_step_calls(), stride_stats_step_last_ms(),
           stride_stats_step_total_ms());
    stride_stats_reset();
    CHECK(stride_stats_step_calls() == 0 && stride_stats_step_total_ms() == 0.0,
          "stats reset zeroes");

    /* ---- asset loaders ---- */
    const char *csv_path = "/tmp/stride_demo_assets.csv";
    FILE *f = fopen(csv_path, "w");
    CHECK(f != NULL, "write csv fixture");
    if (f) { fputs("1.5, -2.25, 3\n4,5.5\n", f); fclose(f); }
    char *text = stride_read_text(csv_path);
    CHECK(text != NULL, "read_text loads");
    double vals[16];
    int n = text ? stride_parse_csv(text, vals, 16) : -1;
    CHECK(n == 5, "csv parses 5 values");
    if (n == 5) {
        CHECK(fabs(vals[0] - 1.5) < 1e-9 && fabs(vals[1] + 2.25) < 1e-9 &&
              fabs(vals[2] - 3.0) < 1e-9 && fabs(vals[3] - 4.0) < 1e-9 &&
              fabs(vals[4] - 5.5) < 1e-9, "csv values correct");
    }
    free(text);
    CHECK(stride_read_text("/tmp/stride_demo_missing_xyz.txt") == NULL,
          "missing file -> NULL");
    double dummy[4];
    CHECK(stride_parse_csv("not a number", dummy, 4) == -1,
          "non-numeric csv -> -1");

    /* ---- audio hook: tone -> WAV sink through the callback ---- */
    const char *wav_path = "/tmp/stride_demo_tone.wav";
    WavSink sink;
    wav_sink_begin(&sink, wav_path, 8000);
    CHECK(sink.f != NULL, "wav sink opens");
    if (sink.f) {
        wav_header_placeholder(&sink);
        StrideTone tone = {0.0, 440.0, 8000.0, 0.5};
        int16_t block[512];
        for (int b = 0; b < 6; b++) {
            stride_tone_fill(&tone, block, 512);
            wav_sink_cb(&sink, block, 512);
        }
        wav_sink_end(&sink);
        /* Non-silence check: re-read the WAV data section. */
        size_t len = 0;
        uint8_t *bytes = stride_read_file(wav_path, &len);
        CHECK(bytes != NULL && len == 44 + 6 * 512 * 2, "wav size exact");
        if (bytes && len > 44) {
            int nonzero = 0;
            for (size_t i = 44; i + 1 < len; i += 2) {
                int16_t s;
                memcpy(&s, bytes + i, 2);
                if (s != 0) nonzero++;
            }
            CHECK(nonzero > 2000, "wav tone is non-silent");
            printf("wav: %zu bytes, %d nonzero samples\n", len, nonzero);
        }
        free(bytes);
    }
    /* Direct callback API smoke: register a counting callback. */
    {
        static int cb_calls;
        /* counting via tone ud is overkill; use render with tone cb */
        StrideAudio audio;
        StrideTone tone2 = {0.0, 220.0, 8000.0, 0.25};
        stride_audio_init(&audio, stride_tone_callback, &tone2, 8000);
        int16_t buf[256];
        stride_audio_render(&audio, buf, 256);
        int nonzero = 0;
        for (int i = 0; i < 256; i++) if (buf[i] != 0) nonzero++;
        CHECK(nonzero > 100, "audio_render tone callback fills buffer");
        (void)cb_calls;
    }

    /* ---- camera/draw helpers (Xvfb only) ---- */
    if (getenv("STRIDE_SERVICES_GL")) {
        StrideWindow sw;
        memset(&sw, 0, sizeof(sw));
        CHECK(stride_window_open(&sw, 64, 48, "stride services demo") == 1,
              "window opens");
        StrideCamera cam = {0.0f, 0.0f, 1.0f};
        float xs[3] = {-10.0f, 0.0f, 10.0f};
        float ys[3] = {0.0f, 5.0f, 0.0f};
        stride_fb_clear(&sw, 0, 0, 0);
        stride_fb_points(&sw, &cam, xs, ys, 3, 255, 255, 255);
        stride_fb_billboard(&sw, &cam, 0.0f, 0.0f, 4.0f, 255, 0, 0);
        stride_window_present(&sw);
        StrideInput in;
        memset(&in, 0, sizeof(in));
        stride_window_poll(&sw, &in);
        stride_window_close(&sw);
        printf("gl helpers: ok\n");
    }

    stride_destroy();
    if (failures) { printf("lib_demo_services: FAIL (%d checks)\n", failures); return 1; }
    printf("lib_demo_services: PASS\n");
    return 0;
}

/* Android audio backend for virtio-snd using AAudio (low-latency playback + microphone capture). */
#include "audio_mac.h"

#include <aaudio/AAudio.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    HvVirtioSnd *snd;
    pthread_mutex_t lock;
    AAudioStream *out_stream;
    unsigned out_ch, out_host_ch, out_fmt, out_rate;
    int out_running;
    AAudioStream *in_stream;
    unsigned in_ch, in_host_ch, in_fmt, in_rate;
    int in_running;
} AndroidAudio;

static AndroidAudio g_audio[2] = {{.lock = PTHREAD_MUTEX_INITIALIZER}, {.lock = PTHREAD_MUTEX_INITIALIZER}}; /* one for each sound device */
static _Atomic int mic_wanted;

static void out_error_cb(AAudioStream *stream, void *user, aaudio_result_t err);
static void in_error_cb(AAudioStream *stream, void *user, aaudio_result_t err);

static int open_stream_once(AAudioStream **out, aaudio_direction_t dir, unsigned channels, unsigned format,
                            unsigned rate_hz, aaudio_performance_mode_t perf,
                            AAudioStream_dataCallback cb, void *user, AAudioStream_errorCallback err_cb) {
    AAudioStreamBuilder *b = NULL;
    aaudio_result_t r = AAudio_createStreamBuilder(&b);
    if (r != AAUDIO_OK || !b) return -1;

    AAudioStreamBuilder_setDirection(b, dir);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, perf);
    AAudioStreamBuilder_setSampleRate(b, (int32_t)rate_hz);
    AAudioStreamBuilder_setChannelCount(b, (int32_t)channels);
    /* S16 -> PCM_I16, FLOAT/S32 -> PCM_FLOAT (S32 converted in callback for universal API compatibility) */
    AAudioStreamBuilder_setFormat(b, format == HV_VSND_FMT_S16 ? AAUDIO_FORMAT_PCM_I16 : AAUDIO_FORMAT_PCM_FLOAT);
    if (dir == AAUDIO_DIRECTION_OUTPUT) {
        AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
        AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
    } else {
        AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_GENERIC);
    }
    AAudioStreamBuilder_setDataCallback(b, cb, user);
    if (err_cb) AAudioStreamBuilder_setErrorCallback(b, err_cb, user);

    r = AAudioStreamBuilder_openStream(b, out);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !*out) {
        *out = NULL;
        return -1;
    }
    int32_t burst = AAudioStream_getFramesPerBurst(*out);
    int32_t cap = AAudioStream_getBufferCapacityInFrames(*out);
    if (burst > 0 && cap > 0) {
        int32_t want = burst * 2;
        if (want > cap) want = cap;
        AAudioStream_setBufferSizeInFrames(*out, want);
    }
    return 0;
}

static int open_stream(AAudioStream **out, aaudio_direction_t dir, unsigned channels, unsigned *actual_ch,
                       unsigned format, unsigned rate_hz, AAudioStream_dataCallback cb, void *user,
                       AAudioStream_errorCallback err_cb) {
    unsigned ch = channels;
    if (open_stream_once(out, dir, ch, format, rate_hz, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY, cb, user, err_cb) != 0 &&
        open_stream_once(out, dir, ch, format, rate_hz, AAUDIO_PERFORMANCE_MODE_NONE, cb, user, err_cb) != 0) {
        if (dir == AAUDIO_DIRECTION_INPUT && ch > 1) {
            ch = 1;
            if (open_stream_once(out, dir, ch, format, rate_hz, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY, cb, user, err_cb) != 0 &&
                open_stream_once(out, dir, ch, format, rate_hz, AAUDIO_PERFORMANCE_MODE_NONE, cb, user, err_cb) != 0) {
                fprintf(stderr, "hayate-audio: AAudio open (in) failed (ch %u/%u fmt %u rate %u)\n",
                        channels, ch, format, rate_hz);
                return -1;
            }
        } else {
            fprintf(stderr, "hayate-audio: AAudio open (%s) failed (ch %u fmt %u rate %u)\n",
                    dir == AAUDIO_DIRECTION_OUTPUT ? "out" : "in", channels, format, rate_hz);
            return -1;
        }
    }
    int32_t got_ch = AAudioStream_getChannelCount(*out);
    *actual_ch = got_ch > 0 ? (unsigned)got_ch : ch;
    return 0;
}

static aaudio_data_callback_result_t out_callback(AAudioStream *stream, void *user, void *audio_data, int32_t num_frames) {
    (void)stream;
    AndroidAudio *a = user;
    if (!a->snd || num_frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    uint32_t ch = a->out_host_ch ? a->out_host_ch : a->out_ch;
    if (ch != a->out_ch) {
        memset(audio_data, 0, (size_t)num_frames * ch * (a->out_fmt == HV_VSND_FMT_S16 ? 2 : 4));
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    uint32_t samples = (uint32_t)num_frames * a->out_ch;
    if (a->out_fmt == HV_VSND_FMT_S32) {
        /* Guest sends S32, AAudio expects FLOAT: convert in chunks */
        float *dst = (float *)audio_data;
        int32_t tmp[512];
        uint32_t done = 0;
        while (done < samples) {
            uint32_t chunk = samples - done;
            if (chunk > 512) chunk = 512;
            hv_virtio_snd_pull(a->snd, tmp, chunk * 4);
            for (uint32_t i = 0; i < chunk; i++) dst[done + i] = (float)tmp[i] * (1.0f / 2147483648.0f);
            done += chunk;
        }
    } else {
        uint32_t bps = a->out_fmt == HV_VSND_FMT_S16 ? 2 : 4;
        hv_virtio_snd_pull(a->snd, audio_data, samples * bps);
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static aaudio_data_callback_result_t in_callback(AAudioStream *stream, void *user, void *audio_data, int32_t num_frames) {
    (void)stream;
    AndroidAudio *a = user;
    if (!a->snd || num_frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    uint32_t hch = a->in_host_ch ? a->in_host_ch : a->in_ch;
    if (hch == 1 && a->in_ch == 2) {
        if (a->in_fmt == HV_VSND_FMT_S16) {
            const int16_t *src = (const int16_t *)audio_data;
            int16_t tmp[512];
            int32_t done = 0;
            while (done < num_frames) {
                int32_t f = num_frames - done;
                if (f > 256) f = 256;
                for (int32_t i = 0; i < f; i++) tmp[i * 2] = tmp[i * 2 + 1] = src[done + i];
                hv_virtio_snd_push_rx(a->snd, tmp, (uint32_t)f * 4);
                done += f;
            }
        } else {
            const float *src = (const float *)audio_data;
            int32_t tmp_i[512];
            float tmp_f[512];
            int32_t done = 0;
            while (done < num_frames) {
                int32_t f = num_frames - done;
                if (f > 256) f = 256;
                if (a->in_fmt == HV_VSND_FMT_S32) {
                    for (int32_t i = 0; i < f; i++) {
                        float v = src[done + i];
                        if (v > 1.0f) v = 1.0f;
                        else if (v < -1.0f) v = -1.0f;
                        tmp_i[i * 2] = tmp_i[i * 2 + 1] = (int32_t)(v * 2147483647.0f);
                    }
                    hv_virtio_snd_push_rx(a->snd, tmp_i, (uint32_t)f * 8);
                } else {
                    for (int32_t i = 0; i < f; i++) tmp_f[i * 2] = tmp_f[i * 2 + 1] = src[done + i];
                    hv_virtio_snd_push_rx(a->snd, tmp_f, (uint32_t)f * 8);
                }
                done += f;
            }
        }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    uint32_t samples = (uint32_t)num_frames * a->in_ch;
    if (a->in_fmt == HV_VSND_FMT_S32) {
        const float *src = (const float *)audio_data;
        int32_t tmp[512];
        uint32_t done = 0;
        while (done < samples) {
            uint32_t chunk = samples - done;
            if (chunk > 512) chunk = 512;
            for (uint32_t i = 0; i < chunk; i++) {
                float v = src[done + i];
                if (v > 1.0f) v = 1.0f;
                else if (v < -1.0f) v = -1.0f;
                tmp[i] = (int32_t)(v * 2147483647.0f);
            }
            hv_virtio_snd_push_rx(a->snd, tmp, chunk * 4);
            done += chunk;
        }
    } else {
        uint32_t bps = a->in_fmt == HV_VSND_FMT_S16 ? 2 : 4;
        hv_virtio_snd_push_rx(a->snd, audio_data, samples * bps);
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void *reopen_out_thread(void *arg) {
    AndroidAudio *a = arg;
    pthread_mutex_lock(&a->lock);
    if (a->out_stream) {
        AAudioStream_close(a->out_stream);
        a->out_stream = NULL;
    }
    if (a->out_running) {
        if (open_stream(&a->out_stream, AAUDIO_DIRECTION_OUTPUT, a->out_ch, &a->out_host_ch,
                        a->out_fmt, a->out_rate, out_callback, a, out_error_cb) == 0) {
            if (AAudioStream_requestStart(a->out_stream) != AAUDIO_OK) {
                AAudioStream_close(a->out_stream);
                a->out_stream = NULL;
            }
        }
    }
    pthread_mutex_unlock(&a->lock);
    return NULL;
}

static void out_error_cb(AAudioStream *stream, void *user, aaudio_result_t err) {
    (void)stream;
    (void)err;
    pthread_t t;
    if (pthread_create(&t, NULL, reopen_out_thread, user) == 0) pthread_detach(t);
}

static void *reopen_in_thread(void *arg) {
    AndroidAudio *a = arg;
    pthread_mutex_lock(&a->lock);
    if (a->in_stream) {
        AAudioStream_close(a->in_stream);
        a->in_stream = NULL;
    }
    if (a->in_running) {
        if (open_stream(&a->in_stream, AAUDIO_DIRECTION_INPUT, a->in_ch, &a->in_host_ch,
                        a->in_fmt, a->in_rate, in_callback, a, in_error_cb) == 0) {
            if (AAudioStream_requestStart(a->in_stream) != AAUDIO_OK) {
                AAudioStream_close(a->in_stream);
                a->in_stream = NULL;
            }
        }
    }
    pthread_mutex_unlock(&a->lock);
    return NULL;
}

static void in_error_cb(AAudioStream *stream, void *user, aaudio_result_t err) {
    (void)stream;
    (void)err;
    pthread_t t;
    if (pthread_create(&t, NULL, reopen_in_thread, user) == 0) pthread_detach(t);
}

static int out_start(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    AndroidAudio *a = opaque;
    pthread_mutex_lock(&a->lock);
    if (a->out_stream && (channels != a->out_ch || format != a->out_fmt || rate_hz != a->out_rate)) {
        AAudioStream_requestStop(a->out_stream);
        AAudioStream_close(a->out_stream);
        a->out_stream = NULL;
        a->out_running = 0;
    }
    a->out_ch = channels;
    a->out_fmt = format;
    a->out_rate = rate_hz;
    if (!a->out_stream) {
        if (open_stream(&a->out_stream, AAUDIO_DIRECTION_OUTPUT, channels, &a->out_host_ch,
                        format, rate_hz, out_callback, a, out_error_cb) != 0) {
            pthread_mutex_unlock(&a->lock);
            return -1;
        }
    }
    if (!a->out_running) {
        aaudio_result_t r = AAudioStream_requestStart(a->out_stream);
        if (r != AAUDIO_OK) {
            fprintf(stderr, "hayate-audio: AAudio out start failed: %s\n", AAudio_convertResultToText(r));
            AAudioStream_close(a->out_stream);
            a->out_stream = NULL;
            pthread_mutex_unlock(&a->lock);
            return -1;
        }
        a->out_running = 1;
        fprintf(stderr, "hayate-audio: AAudio output started (%u ch, fmt %u, %u Hz)\n", channels, format, rate_hz);
    }
    pthread_mutex_unlock(&a->lock);
    return 0;
}

static void out_stop(void *opaque) {
    AndroidAudio *a = opaque;
    pthread_mutex_lock(&a->lock);
    if (a->out_stream && a->out_running) {
        AAudioStream_requestStop(a->out_stream);
    }
    a->out_running = 0;
    pthread_mutex_unlock(&a->lock);
}

static int in_start(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    AndroidAudio *a = opaque;
    mic_wanted = 1;
    pthread_mutex_lock(&a->lock);
    if (a->in_stream && (channels != a->in_ch || format != a->in_fmt || rate_hz != a->in_rate)) {
        AAudioStream_requestStop(a->in_stream);
        AAudioStream_close(a->in_stream);
        a->in_stream = NULL;
        a->in_running = 0;
    }
    a->in_ch = channels;
    a->in_fmt = format;
    a->in_rate = rate_hz;
    if (!a->in_stream) {
        if (open_stream(&a->in_stream, AAUDIO_DIRECTION_INPUT, channels, &a->in_host_ch,
                        format, rate_hz, in_callback, a, in_error_cb) != 0) {
            pthread_mutex_unlock(&a->lock);
            return -1;
        }
    }
    if (!a->in_running) {
        aaudio_result_t r = AAudioStream_requestStart(a->in_stream);
        if (r != AAUDIO_OK) {
            fprintf(stderr, "hayate-audio: AAudio in start failed: %s\n", AAudio_convertResultToText(r));
            AAudioStream_close(a->in_stream);
            a->in_stream = NULL;
            pthread_mutex_unlock(&a->lock);
            return -1;
        }
        a->in_running = 1;
        fprintf(stderr, "hayate-audio: AAudio input (mic) started (%u ch, fmt %u, %u Hz)\n", channels, format, rate_hz);
    }
    pthread_mutex_unlock(&a->lock);
    return 0;
}

static void in_stop(void *opaque) {
    AndroidAudio *a = opaque;
    pthread_mutex_lock(&a->lock);
    if (a->in_stream && a->in_running) {
        AAudioStream_requestStop(a->in_stream);
    }
    a->in_running = 0;
    pthread_mutex_unlock(&a->lock);
}

void hv_audio_attach(HvVirtioSnd *d) {
    AndroidAudio *a = &g_audio[g_audio[0].snd && g_audio[0].snd != d];
    a->snd = d;
    d->backend = (HvVirtioSndBackend){out_start, out_stop, a, in_start, in_stop};
}

int hv_audio_mic_wanted(void) { return mic_wanted; }

void hv_audio_mic_allowed(void) {
    for (int i = 0; i < 2; i++)
        if (g_audio[i].snd) g_audio[i].snd->rx_retry = 1;
}

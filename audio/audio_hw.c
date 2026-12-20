/*
 * Copyright (C) 2016 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "audio_hw_primary"
//#define LOG_NDEBUG 0

#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>
#include <cutils/str_parms.h>
#include <cutils/properties.h>

#include <hardware/hardware.h>
#include <system/audio.h>
#include <hardware/audio.h>

#include <alsa/asoundlib.h>
#include <audio_utils/resampler.h>
#include <audio_utils/echo_reference.h>
#include <hardware/audio_effect.h>
#include <audio_effects/effect_aec.h>

/* Minimum granularity - Arbitrary but small value */
#define CODEC_BASE_FRAME_COUNT 32

#define CHANNEL_STEREO 2

#define PCM_OPEN_RETRIES 100
#define PCM_OPEN_WAIT_TIME_MS 20

/* Capture codec parameters */
/* Set up a capture period of 20 ms:
 * CAPTURE_PERIOD = PERIOD_SIZE / SAMPLE_RATE, so (20e-3) = PERIOD_SIZE / (16e3)
 * => PERIOD_SIZE = 320 frames, where each "frame" consists of 1 sample of every channel (here, 2ch) */
#define CAPTURE_PERIOD_MULTIPLIER 10
#define CAPTURE_PERIOD_SIZE (CODEC_BASE_FRAME_COUNT * CAPTURE_PERIOD_MULTIPLIER)
#define CAPTURE_PERIOD_COUNT 2
#define CAPTURE_PERIOD_START_THRESHOLD 0
#define CAPTURE_CODEC_SAMPLING_RATE 16000

/* Playback codec parameters */
/* number of base blocks in a short period (low latency) */
#define PLAYBACK_PERIOD_MULTIPLIER 32  /* 21 ms */
/* number of frames per short period (low latency) */
#define PLAYBACK_PERIOD_SIZE 1024
/* number of pseudo periods for low latency playback */
#define PLAYBACK_PERIOD_COUNT 4
#define PLAYBACK_PERIOD_START_THRESHOLD 2
#define PLAYBACK_CODEC_SAMPLING_RATE 48000
#define PLAYBACK_WRITE_TIMEOUT_MS 1000
#define CAPTURE_READ_TIMEOUT_MS 1000
#define PCM_OPERATION_TIMEOUT_MS 1500
#define PCM_WORKER_EXIT_WAIT_MS 500
#define MIN_WRITE_SLEEP_US      2000

struct alsa_audio_device {
    struct audio_hw_device hw_device;

    pthread_mutex_t lock;   /* see note below on mutex acquisition order */
    int out_devices;
    int in_devices;
    struct alsa_stream_in *active_input;
    struct alsa_stream_out *active_output;
    bool mic_mute;
};

/* Configuration for a stream */
struct pcm_config {
    unsigned int channels;
    unsigned int rate;
    unsigned int period_size;
    unsigned int period_count;
    snd_pcm_format_t format;

    /* Values to use for the ALSA start, stop and silence thresholds, and
     * silence size.  Setting any one of these values to 0 will cause the
     * default tinyalsa values to be used instead.
     * Tinyalsa defaults are as follows.
     *
     * start_threshold   : period_count * period_size
     * stop_threshold    : period_count * period_size
     * silence_threshold : 0
     * silence_size      : 0
     */
    unsigned int start_threshold;
    unsigned int stop_threshold;
    unsigned int silence_threshold;
    unsigned int silence_size;

    /* Minimum number of frames available before pcm_mmap_write() will actually
     * write into the kernel buffer. Only used if the stream is opened in mmap mode
     * (pcm_open() called with PCM_MMAP flag set).   Use 0 for default.
     */
    int avail_min;
};

struct pcm_worker;

struct alsa_stream_in {
    struct audio_stream_in stream;

    pthread_mutex_t lock;   /* see note below on mutex acquisition order */
    struct pcm_config config;
    struct pcm_worker *worker;
    bool unavailable;
    bool standby;
    struct alsa_audio_device *dev;
    int read_threshold;
    unsigned int read;
};

struct alsa_stream_out {
    struct audio_stream_out stream;

    pthread_mutex_t lock;   /* see note below on mutex acquisition order */
    struct pcm_config config;
    struct pcm_worker *worker;
    bool unavailable;
    int standby;
    struct alsa_audio_device *dev;
    int write_threshold;
    unsigned int written;
};

static size_t out_get_buffer_size(const struct audio_stream *stream);

static void select_devices(struct alsa_audio_device *adev)
{
    int headphones_on;
    int speaker_on;
    int headset_mic_on;

    headphones_on = adev->out_devices & (AUDIO_DEVICE_OUT_WIRED_HEADSET |
                                    AUDIO_DEVICE_OUT_WIRED_HEADPHONE);
    speaker_on = adev->out_devices & AUDIO_DEVICE_OUT_SPEAKER;
    headset_mic_on = adev->in_devices & AUDIO_DEVICE_IN_WIRED_HEADSET;

    ALOGV("hp=%c speaker=%c headset-mic=%c", headphones_on ? 'y' : 'n', speaker_on ? 'y' : 'n', headset_mic_on ? 'y' : 'n');
}

static int64_t monotonic_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void monotonic_deadline_ms(struct timespec *ts, int timeout_ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

/*
 * The ALSA pulse plugin performs a number of synchronous round-trips to the
 * host audio server (open/prepare/start/prepare-on-xrun/close).  When the host
 * server stops answering those calls block indefinitely inside libasound.
 *
 * A persistent per-stream worker owns the snd_pcm_t and performs every ALSA
 * call on it.  AudioFlinger threads only wait for a bounded time; if a call
 * does not complete, the stream abandons that worker (which keeps ownership of
 * the PCM and closes it once the host answers).  A new stream generation is
 * only started after the abandoned worker has exited, so a blocked call can
 * never race with fresh PCM use or hold AudioFlinger locks indefinitely.
 */

enum pcm_worker_op {
    PCM_WORKER_WRITE = 1,
    PCM_WORKER_READ = 2,
};

struct pcm_worker {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int refs;

    bool exited;
    bool cancel;
    bool abandoned;

    bool req_pending;
    bool req_active;
    bool req_done;
    int req_op;
    uint8_t *req_buf;
    size_t req_bytes;
    ssize_t req_ret;

    bool capture;
    unsigned int channels;
    unsigned int rate;
    unsigned int period_count;
    snd_pcm_format_t format;
    size_t frame_size;
};

static void pcm_worker_unref(struct pcm_worker *w)
{
    bool destroy = false;

    pthread_mutex_lock(&w->lock);
    if (--w->refs == 0)
        destroy = true;
    pthread_mutex_unlock(&w->lock);

    if (destroy) {
        pthread_cond_destroy(&w->cond);
        pthread_mutex_destroy(&w->lock);
        free(w);
    }
}

static void pcm_worker_cancel(struct pcm_worker *w)
{
    if (!w)
        return;
    pthread_mutex_lock(&w->lock);
    w->cancel = true;
    pthread_cond_broadcast(&w->cond);
    pthread_mutex_unlock(&w->lock);
}

static bool pcm_worker_canceled(struct pcm_worker *w)
{
    bool canceled;

    pthread_mutex_lock(&w->lock);
    canceled = w->cancel;
    pthread_mutex_unlock(&w->lock);
    return canceled;
}

static int pcm_worker_open(struct pcm_worker *w, snd_pcm_t **out_pcm)
{
    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *hwparams;
    snd_pcm_stream_t stream = w->capture ? SND_PCM_STREAM_CAPTURE
                                         : SND_PCM_STREAM_PLAYBACK;
    unsigned int pcm_retry_count = PCM_OPEN_RETRIES;
    unsigned int rate = w->rate;
    int ret;

    for (;;) {
        if (pcm_worker_canceled(w))
            return -ECANCELED;
        ret = snd_pcm_open(&pcm, "pulse", stream, 0);
        if (ret < 0) {
            if (pcm != NULL) {
                snd_pcm_close(pcm);
                pcm = NULL;
            }
            if (--pcm_retry_count == 0) {
                if (w->capture)
                    ALOGE("Failed to open pcm_in after %d tries", PCM_OPEN_RETRIES);
                else
                    ALOGE("Failed to open pcm_out after %d tries", PCM_OPEN_RETRIES);
                return -ENODEV;
            }
            usleep(PCM_OPEN_WAIT_TIME_MS * 1000);
        } else {
            break;
        }
    }

    snd_pcm_hw_params_alloca(&hwparams);
    if ((ret = snd_pcm_hw_params_any(pcm, hwparams)) < 0) {
        ALOGE("Can not configure this PCM device.");
        goto fail;
    }
    if ((ret = snd_pcm_hw_params_set_access(pcm, hwparams,
                                            SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) {
        ALOGE("Error setting access.");
        goto fail;
    }
    if ((ret = snd_pcm_hw_params_set_format(pcm, hwparams, w->format)) < 0) {
        ALOGE("Error setting format.");
        goto fail;
    }
    if ((ret = snd_pcm_hw_params_set_rate_near(pcm, hwparams, &rate, 0)) < 0) {
        ALOGE("Error setting rate.");
        goto fail;
    }
    if ((ret = snd_pcm_hw_params_set_channels(pcm, hwparams, w->channels)) < 0) {
        ALOGE("Error setting channels.");
        goto fail;
    }
    if (!w->capture) {
        snd_pcm_uframes_t num_frames = ((PLAYBACK_PERIOD_SIZE + 15) / 16) * 16;

        if ((ret = snd_pcm_hw_params_set_periods(pcm, hwparams,
                                                 w->period_count, 0)) < 0) {
            ALOGE("Error setting periods.");
            goto fail;
        }
        if ((ret = snd_pcm_hw_params_set_buffer_size(pcm, hwparams,
                                                     num_frames)) < 0) {
            ALOGE("Error setting buffer size.");
            goto fail;
        }
    }
    if ((ret = snd_pcm_hw_params(pcm, hwparams)) < 0) {
        ALOGE("Error setting HW params.");
        goto fail;
    }
    if ((ret = snd_pcm_prepare(pcm)) < 0) {
        ALOGE("Can not prepare this PCM device.");
        goto fail;
    }
    if (snd_pcm_state(pcm) != SND_PCM_STATE_PREPARED) {
        ALOGE("cannot open %s driver", w->capture ? "pcm_in" : "pcm_out");
        ret = -ENODEV;
        goto fail;
    }
    if ((ret = snd_pcm_nonblock(pcm, 1)) < 0) {
        ALOGE("Cannot set %s to non-blocking mode",
              w->capture ? "pcm_in" : "pcm_out");
        goto fail;
    }

    *out_pcm = pcm;
    return 0;

fail:
    if (pcm)
        snd_pcm_close(pcm);
    return ret < 0 ? ret : -ENODEV;
}

static ssize_t pcm_worker_write(struct pcm_worker *w, snd_pcm_t *pcm,
                                const uint8_t *buffer, size_t bytes)
{
    size_t frame_size = w->frame_size;
    size_t out_frames = bytes / frame_size;
    size_t bytes_written = 0;
    int64_t deadline_ms = monotonic_ms() + PLAYBACK_WRITE_TIMEOUT_MS;
    int ret = 0;

    while (out_frames > 0) {
        snd_pcm_sframes_t written;

        if (pcm_worker_canceled(w))
            return -ECANCELED;

        written = snd_pcm_writei(pcm, buffer + bytes_written, out_frames);
        if (written > 0) {
            bytes_written += (size_t)written * frame_size;
            out_frames -= (size_t)written;
            deadline_ms = monotonic_ms() + PLAYBACK_WRITE_TIMEOUT_MS;
            continue;
        }
        if (written == -EPIPE) {
            int64_t remaining = deadline_ms - monotonic_ms();

            if (remaining <= 0) {
                ret = -ETIMEDOUT;
                break;
            }
            if (snd_pcm_prepare(pcm) < 0) {
                ret = -EIO;
                break;
            }
            continue;
        }
        if (written == -EAGAIN) {
            int64_t remaining = deadline_ms - monotonic_ms();
            int wait_ret;

            if (remaining > 0) {
                wait_ret = snd_pcm_wait(pcm, (int)remaining);
                if (wait_ret > 0)
                    continue;
                if (wait_ret == -EPIPE) {
                    if (snd_pcm_prepare(pcm) < 0) {
                        ret = -EIO;
                        break;
                    }
                    continue;
                }
                if (wait_ret < 0) {
                    ret = wait_ret;
                    break;
                }
            }
            ALOGE("out_write timed out after writing %zu of %zu frames",
                  bytes_written / frame_size, bytes / frame_size);
            ret = -ETIMEDOUT;
            break;
        }
        ret = written < 0 ? (int)written : -EIO;
        break;
    }

    if (bytes_written > 0)
        return (ssize_t)bytes_written;
    if (ret < 0)
        return ret;
    return (ssize_t)bytes;
}

static ssize_t pcm_worker_read(struct pcm_worker *w, snd_pcm_t *pcm,
                               uint8_t *buffer, size_t bytes)
{
    size_t frame_size = w->frame_size;
    size_t total_frames = bytes / frame_size;
    size_t done_frames = 0;
    int64_t deadline_ms = monotonic_ms() + CAPTURE_READ_TIMEOUT_MS;
    int ret = 0;

    memset(buffer, 0, bytes);
    while (done_frames < total_frames) {
        snd_pcm_sframes_t got;

        if (pcm_worker_canceled(w))
            return -ECANCELED;

        got = snd_pcm_readi(pcm, buffer + done_frames * frame_size,
                            total_frames - done_frames);
        if (got > 0) {
            done_frames += (size_t)got;
            deadline_ms = monotonic_ms() + CAPTURE_READ_TIMEOUT_MS;
            continue;
        }
        if (got == -EPIPE) {
            int64_t remaining = deadline_ms - monotonic_ms();

            if (remaining <= 0) {
                ret = -ETIMEDOUT;
                break;
            }
            if (snd_pcm_prepare(pcm) < 0) {
                ret = -EIO;
                break;
            }
            continue;
        }
        if (got == -EAGAIN) {
            int64_t remaining = deadline_ms - monotonic_ms();
            int wait_ret;

            if (remaining > 0) {
                wait_ret = snd_pcm_wait(pcm, (int)remaining);
                if (wait_ret > 0)
                    continue;
                if (wait_ret == -EPIPE) {
                    if (snd_pcm_prepare(pcm) < 0) {
                        ret = -EIO;
                        break;
                    }
                    continue;
                }
                if (wait_ret < 0) {
                    ret = wait_ret;
                    break;
                }
            }
            ALOGE("in_read timed out after capturing %zu of %zu frames",
                  done_frames, total_frames);
            ret = -ETIMEDOUT;
            break;
        }
        ret = got < 0 ? (int)got : -EIO;
        break;
    }

    if (ret == -ETIMEDOUT)
        return (ssize_t)bytes; /* deliver silence/partial data, not a stall */
    if (ret < 0)
        return ret;
    return (ssize_t)bytes;
}

static void *pcm_worker_thread(void *arg)
{
    struct pcm_worker *w = arg;
    snd_pcm_t *pcm = NULL;

    for (;;) {
        int op;
        uint8_t *buf;
        size_t bytes;
        bool skip;
        ssize_t ret = -ECANCELED;

        pthread_mutex_lock(&w->lock);
        while (!w->req_pending && !w->cancel)
            pthread_cond_wait(&w->cond, &w->lock);
        if (!w->req_pending) {
            pthread_mutex_unlock(&w->lock);
            break;
        }
        op = w->req_op;
        buf = w->req_buf;
        bytes = w->req_bytes;
        w->req_pending = false;
        w->req_active = true;
        w->req_buf = NULL;
        skip = w->cancel;
        pthread_mutex_unlock(&w->lock);

        if (!skip) {
            if (!pcm) {
                ssize_t open_ret = pcm_worker_open(w, &pcm);
                if (open_ret < 0) {
                    ret = open_ret;
                    pcm = NULL;
                }
            }
            if (pcm) {
                if (op == PCM_WORKER_WRITE)
                    ret = pcm_worker_write(w, pcm, buf, bytes);
                else
                    ret = pcm_worker_read(w, pcm, buf, bytes);
            }
        }

        pthread_mutex_lock(&w->lock);
        w->req_active = false;
        if (w->cancel) {
            w->req_ret = -ECANCELED;
            w->req_done = true;
            pthread_cond_broadcast(&w->cond);
            pthread_mutex_unlock(&w->lock);
            free(buf);
            break;
        }
        w->req_ret = ret;
        w->req_done = true;
        pthread_cond_broadcast(&w->cond);
        pthread_mutex_unlock(&w->lock);
        /* Main owns buf after req_done is signalled. */
    }

    if (pcm)
        snd_pcm_close(pcm);

    pthread_mutex_lock(&w->lock);
    w->exited = true;
    pthread_cond_broadcast(&w->cond);
    pthread_mutex_unlock(&w->lock);
    pcm_worker_unref(w);
    return NULL;
}

static struct pcm_worker *pcm_worker_create(bool capture,
                                            const struct pcm_config *config)
{
    struct pcm_worker *w;
    pthread_condattr_t cattr;
    pthread_attr_t attr;
    pthread_t tid;
    int width;

    w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;

    width = snd_pcm_format_physical_width(config->format);
    if (width <= 0 || config->channels == 0) {
        free(w);
        return NULL;
    }

    pthread_mutex_init(&w->lock, NULL);
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&w->cond, &cattr);
    pthread_condattr_destroy(&cattr);

    w->refs = 1; /* stream reference */
    w->capture = capture;
    w->channels = config->channels;
    w->rate = config->rate;
    w->period_count = config->period_count;
    w->format = config->format;
    w->frame_size = (size_t)width * config->channels / 8;

    pthread_mutex_lock(&w->lock);
    w->refs++; /* worker thread reference */
    pthread_mutex_unlock(&w->lock);

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, pcm_worker_thread, w) != 0) {
        pthread_attr_destroy(&attr);
        pthread_mutex_lock(&w->lock);
        w->refs--;
        pthread_mutex_unlock(&w->lock);
        pcm_worker_unref(w);
        return NULL;
    }
    pthread_attr_destroy(&attr);
    return w;
}

static ssize_t pcm_worker_request(struct pcm_worker *w, int op,
                                  uint8_t *buf, size_t bytes,
                                  bool *abandoned)
{
    struct timespec deadline;
    ssize_t ret;
    int rc;

    *abandoned = false;

    pthread_mutex_lock(&w->lock);
    if (w->cancel || w->exited || w->req_pending || w->req_active) {
        pthread_mutex_unlock(&w->lock);
        return -ECANCELED;
    }

    w->req_op = op;
    w->req_buf = buf;
    w->req_bytes = bytes;
    w->req_done = false;
    w->req_pending = true;
    pthread_cond_broadcast(&w->cond);

    monotonic_deadline_ms(&deadline, PCM_OPERATION_TIMEOUT_MS);
    while (!w->req_done && !w->exited) {
        rc = pthread_cond_timedwait(&w->cond, &w->lock, &deadline);
        if (rc == ETIMEDOUT) {
            if (!w->req_done && !w->exited) {
                /* Worker keeps ownership of buf and frees it on exit. */
                w->cancel = true;
                w->abandoned = true;
                *abandoned = true;
                pthread_cond_broadcast(&w->cond);
                pthread_mutex_unlock(&w->lock);
                return -ETIMEDOUT;
            }
            break;
        }
    }

    if (w->req_done) {
        ret = w->req_ret;
        pthread_mutex_unlock(&w->lock);
        return ret;
    }
    pthread_mutex_unlock(&w->lock);
    return -ECANCELED;
}

/* Reap a finished worker, or briefly wait for a normal standby close. */
static bool pcm_worker_reap(struct pcm_worker **slot, int wait_ms)
{
    struct pcm_worker *w = *slot;
    bool exited;

    if (!w)
        return true;

    pthread_mutex_lock(&w->lock);
    if (!w->exited && wait_ms > 0 && w->cancel && !w->abandoned) {
        struct timespec deadline;

        monotonic_deadline_ms(&deadline, wait_ms);
        while (!w->exited) {
            if (pthread_cond_timedwait(&w->cond, &w->lock, &deadline) ==
                    ETIMEDOUT) {
                if (!w->exited)
                    w->abandoned = true;
                break;
            }
        }
    }
    exited = w->exited;
    pthread_mutex_unlock(&w->lock);

    if (exited) {
        *slot = NULL;
        pcm_worker_unref(w);
        return true;
    }
    return false;
}

/* must be called with hw device and output stream mutexes locked */
static int start_output_stream(struct alsa_stream_out *out)
{
    /* These values are retained for parity with the original HAL setup. */
    out->write_threshold = PLAYBACK_PERIOD_COUNT * PLAYBACK_PERIOD_SIZE;
    out->config.start_threshold =
            PLAYBACK_PERIOD_START_THRESHOLD * PLAYBACK_PERIOD_SIZE;
    out->config.avail_min = PLAYBACK_PERIOD_SIZE;

    if (out->worker && !pcm_worker_reap(&out->worker,
                                        PCM_WORKER_EXIT_WAIT_MS)) {
        return -EBUSY;
    }
    out->worker = pcm_worker_create(false, &out->config);
    if (!out->worker) {
        ALOGE("Failed to create output worker");
        return -ENOMEM;
    }

    out->unavailable = false;
    out->standby = 0;
    out->dev->active_output = out;
    return 0;
}

static uint32_t out_get_sample_rate(const struct audio_stream *stream)
{
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;
    return out->config.rate;
}

static int out_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    ALOGV("out_set_sample_rate: %d", 0);
    return -ENOSYS;
}

static size_t out_get_buffer_size(const struct audio_stream *stream)
{
    /* return the closest majoring multiple of 16 frames, as
     * audioflinger expects audio buffers to be a multiple of 16 frames */
    size_t size = PLAYBACK_PERIOD_SIZE;
    size = ((size + 15) / 16) * 16;
    size = size * audio_stream_out_frame_size((struct audio_stream_out *)stream);
    ALOGV("out_get_buffer_size: %zu", size);
    return size;
}

static audio_channel_mask_t out_get_channels(const struct audio_stream *stream)
{
    ALOGV("out_get_channels");
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;
    return audio_channel_out_mask_from_count(out->config.channels);
}

/* Converts audio_format to pcm_format without aborting.
 * Parameters:
 *  format  the audio_format_t to convert
 *
 * Returns SND_PCM_FORMAT_UNKNOWN if format is not a valid convertible
 * audio_format_t, so a caller can probe a format before committing to it.
 */
static inline snd_pcm_format_t pcm_format_from_audio_format_safe(audio_format_t format)
{
    switch (format) {
#if HAVE_BIG_ENDIAN
    case AUDIO_FORMAT_PCM_16_BIT:
        return SND_PCM_FORMAT_S16_BE;
    case AUDIO_FORMAT_PCM_24_BIT_PACKED:
        return SND_PCM_FORMAT_S24_3BE;
    case AUDIO_FORMAT_PCM_32_BIT:
        return SND_PCM_FORMAT_S32_BE;
    case AUDIO_FORMAT_PCM_8_24_BIT:
        return SND_PCM_FORMAT_S24_BE;
    case AUDIO_FORMAT_PCM_FLOAT:
        return SND_PCM_FORMAT_FLOAT_BE;
#else
    case AUDIO_FORMAT_PCM_16_BIT:
        return SND_PCM_FORMAT_S16_LE;
    case AUDIO_FORMAT_PCM_24_BIT_PACKED:
        return SND_PCM_FORMAT_S24_3LE;
    case AUDIO_FORMAT_PCM_32_BIT:
        return SND_PCM_FORMAT_S32_LE;
    case AUDIO_FORMAT_PCM_8_24_BIT:
        return SND_PCM_FORMAT_S24_LE;
    case AUDIO_FORMAT_PCM_FLOAT:
        return SND_PCM_FORMAT_FLOAT_LE;
#endif
    default:
        return SND_PCM_FORMAT_UNKNOWN;
    }
}

/* Converts audio_format to pcm_format.
 * Parameters:
 *  format  the audio_format_t to convert
 *
 * Logs a fatal error if format is not a valid convertible audio_format_t.
 */
static inline snd_pcm_format_t pcm_format_from_audio_format(audio_format_t format)
{
    snd_pcm_format_t pcm_format = pcm_format_from_audio_format_safe(format);
    if (pcm_format == SND_PCM_FORMAT_UNKNOWN) {
        LOG_ALWAYS_FATAL("pcm_format_from_audio_format: invalid audio format %#x", format);
        return 0;
    }
    return pcm_format;
}

/* Converts pcm_format to audio_format.
 * Parameters:
 *  format  the pcm_format to convert
 *
 * Logs a fatal error if format is not a valid convertible pcm_format.
 */
static audio_format_t audio_format_from_pcm_format(snd_pcm_format_t format)
{
    switch (format) {
#if HAVE_BIG_ENDIAN
    case SND_PCM_FORMAT_S16_BE:
        return AUDIO_FORMAT_PCM_16_BIT;
    case SND_PCM_FORMAT_S24_3BE:
        return AUDIO_FORMAT_PCM_24_BIT_PACKED;
    case SND_PCM_FORMAT_S24_BE:
        return AUDIO_FORMAT_PCM_8_24_BIT;
    case SND_PCM_FORMAT_S32_BE:
        return AUDIO_FORMAT_PCM_32_BIT;
    case SND_PCM_FORMAT_FLOAT_BE:
        return AUDIO_FORMAT_PCM_FLOAT;
#else
    case SND_PCM_FORMAT_S16_LE:
        return AUDIO_FORMAT_PCM_16_BIT;
    case SND_PCM_FORMAT_S24_3LE:
        return AUDIO_FORMAT_PCM_24_BIT_PACKED;
    case SND_PCM_FORMAT_S24_LE:
        return AUDIO_FORMAT_PCM_8_24_BIT;
    case SND_PCM_FORMAT_S32_LE:
        return AUDIO_FORMAT_PCM_32_BIT;
    case SND_PCM_FORMAT_FLOAT_LE:
        return AUDIO_FORMAT_PCM_FLOAT;
#endif
    default:
        LOG_ALWAYS_FATAL("audio_format_from_pcm_format: invalid pcm format %#x", format);
        return 0;
    }
}

static audio_format_t out_get_format(const struct audio_stream *stream)
{
    ALOGV("out_get_format");
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;
    return audio_format_from_pcm_format(out->config.format);
}

static int out_set_format(struct audio_stream *stream, audio_format_t format)
{
    ALOGV("out_set_format: %d",format);
    return -ENOSYS;
}

static int do_output_standby(struct alsa_stream_out *out)
{
    struct alsa_audio_device *adev = out->dev;

    if (!out->standby) {
        adev->active_output = NULL;
        out->standby = 1;
        if (out->worker)
            pcm_worker_cancel(out->worker);
    }
    return 0;
}

static int out_standby(struct audio_stream *stream)
{
    ALOGV("out_standby");
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;
    int status;

    pthread_mutex_lock(&out->dev->lock);
    pthread_mutex_lock(&out->lock);
    status = do_output_standby(out);
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_unlock(&out->dev->lock);
    return status;
}

static int out_dump(const struct audio_stream *stream, int fd)
{
    ALOGV("out_dump");
    return 0;
}

static int out_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    ALOGV("out_set_parameters");
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;
    struct alsa_audio_device *adev = out->dev;
    struct str_parms *parms;
    char value[32];
    int ret, val = 0;

    parms = str_parms_create_str(kvpairs);

    ret = str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_ROUTING, value, sizeof(value));
    if (ret >= 0) {
        val = atoi(value);
        pthread_mutex_lock(&adev->lock);
        pthread_mutex_lock(&out->lock);
        if (((adev->out_devices & AUDIO_DEVICE_OUT_ALL) != val) && (val != 0)) {
             adev->out_devices &= ~AUDIO_DEVICE_OUT_ALL;
             adev->out_devices |= val;
        }
        select_devices(adev);
        pthread_mutex_unlock(&out->lock);
        pthread_mutex_unlock(&adev->lock);
    }

    str_parms_destroy(parms);
    return ret;
}

static char * out_get_parameters(const struct audio_stream *stream, const char *keys)
{
    ALOGV("out_get_parameters");
    return strdup("");
}

static uint32_t out_get_latency(const struct audio_stream_out *stream)
{
    ALOGV("out_get_latency");
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;
    return (PLAYBACK_PERIOD_SIZE * PLAYBACK_PERIOD_COUNT * 1000) / out->config.rate;
}

static int out_set_volume(struct audio_stream_out *stream, float left,
        float right)
{
    ALOGV("out_set_volume: Left:%f Right:%f", left, right);
    return 0;
}

static ssize_t out_write(struct audio_stream_out *stream, const void* buffer,
        size_t bytes)
{
    int ret = 0;
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;
    struct alsa_audio_device *adev = out->dev;
    size_t frame_size = audio_stream_out_frame_size(stream);
    uint8_t *copy = NULL;
    bool abandoned = false;

    if (bytes == 0)
        return 0;

    /* acquiring hw device mutex systematically is useful if a low priority thread is waiting
     * on the output stream mutex - e.g. executing select_mode() while holding the hw device
     * mutex
     */
    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&out->lock);
    if (out->standby) {
        ret = start_output_stream(out);
        if (ret != 0) {
            pthread_mutex_unlock(&adev->lock);
            goto exit;
        }
    }

    pthread_mutex_unlock(&adev->lock);

    if (!out->worker) {
        out->standby = 1;
        ret = -ENODEV;
        goto exit;
    }

    /* The worker performs the non-blocking write loop and owns the PCM.
     * Copy the caller's buffer so an abandoned worker can never touch
     * memory owned by AudioFlinger after we return.
     */
    copy = malloc(bytes);
    if (!copy) {
        ret = -ENOMEM;
        goto exit;
    }
    memcpy(copy, buffer, bytes);

    ret = (int)pcm_worker_request(out->worker, PCM_WORKER_WRITE,
                                  copy, bytes, &abandoned);
    if (abandoned) {
        ALOGW("out_write timed out; abandoned output worker");
        copy = NULL; /* worker frees it after the blocked call returns */
        out->standby = 1;
    } else {
        if (ret >= 0) {
            out->written += (unsigned int)(ret / frame_size);
        } else if (ret != -ETIMEDOUT) {
            out->standby = 1;
            pcm_worker_cancel(out->worker);
        }
    }

exit:
    free(copy);
    pthread_mutex_unlock(&out->lock);

    if (ret < 0) {
        usleep((int64_t)bytes * 1000000 / audio_stream_out_frame_size(stream) /
                out_get_sample_rate(&stream->common));
    }

    if (ret > 0)
        return (ssize_t)ret;
    return ret < 0 ? (ssize_t)ret : (ssize_t)bytes;
}

static int out_get_render_position(const struct audio_stream_out *stream,
        uint32_t *dsp_frames)
{
    *dsp_frames = 0;
    ALOGV("out_get_render_position: dsp_frames: %p", dsp_frames);
    return -EINVAL;
}

static int out_add_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    ALOGV("out_add_audio_effect: %p", effect);
    return 0;
}

static int out_remove_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    ALOGV("out_remove_audio_effect: %p", effect);
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *stream,
        int64_t *timestamp)
{
    *timestamp = 0;
    ALOGV("out_get_next_write_timestamp: %ld", (long int)(*timestamp));
    return -EINVAL;
}

/** audio_stream_in implementation **/

/* must be called with hw device and input stream mutexes locked */
static int start_input_stream(struct alsa_stream_in *in)
{
    in->unavailable = true;
    if (in->worker && !pcm_worker_reap(&in->worker, PCM_WORKER_EXIT_WAIT_MS))
        return -EBUSY;

    in->worker = pcm_worker_create(true, &in->config);
    if (!in->worker) {
        ALOGE("Failed to create input worker");
        in->dev->active_input = NULL;
        return -ENOMEM;
    }

    in->unavailable = false;
    in->standby = false;
    in->dev->active_input = in;
    return 0;
}

static uint32_t in_get_sample_rate(const struct audio_stream *stream)
{
    struct alsa_stream_in *in = (struct alsa_stream_in *)stream;
    return in->config.rate;
}

static int in_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    ALOGV("in_set_sample_rate: %d", rate);
    return -ENOSYS;
}

static size_t get_input_buffer_size(audio_format_t format,
                                    audio_channel_mask_t channel_mask)
{
    /* return the closest majoring multiple of 16 frames, as
     * audioflinger expects audio buffers to be a multiple of 16 frames */
    size_t frames = CAPTURE_PERIOD_SIZE;
    frames = ((frames + 15) / 16) * 16;
    size_t bytes_per_frame = audio_channel_count_from_in_mask(channel_mask) *
                            audio_bytes_per_sample(format);
    size_t buffer_size = frames * bytes_per_frame;
    return buffer_size;
}

static audio_channel_mask_t in_get_channels(const struct audio_stream *stream)
{
    struct alsa_stream_in *in = (struct alsa_stream_in *)stream;
    ALOGV("in_get_channels: %d", in->config.channels);
    return audio_channel_in_mask_from_count(in->config.channels);
}

static audio_format_t in_get_format(const struct audio_stream *stream)
{
    struct alsa_stream_in *in = (struct alsa_stream_in *)stream;
    ALOGV("in_get_format: %d", in->config.format);
    return audio_format_from_pcm_format(in->config.format);
}

static int in_set_format(struct audio_stream *stream, audio_format_t format)
{
    return -ENOSYS;
}

static size_t in_get_buffer_size(const struct audio_stream *stream)
{

    size_t buffer_size = get_input_buffer_size(stream->get_format(stream),
                            stream->get_channels(stream));
    ALOGV("in_get_buffer_size: %zu", buffer_size);
    return buffer_size;
}

static int do_input_standby(struct alsa_stream_in *in)
{
    struct alsa_audio_device *adev = in->dev;

    if (!in->standby) {
        in->standby = true;
        adev->active_input = NULL;
        if (in->worker)
            pcm_worker_cancel(in->worker);
    }
    return 0;
}

static int in_standby(struct audio_stream *stream)
{
    struct alsa_stream_in *in = (struct alsa_stream_in *)stream;
    int status;

    pthread_mutex_lock(&in->lock);
    pthread_mutex_lock(&in->dev->lock);
    status = do_input_standby(in);
    pthread_mutex_unlock(&in->dev->lock);
    pthread_mutex_unlock(&in->lock);
    return status;
}

static int in_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int in_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    return 0;
}

static char * in_get_parameters(const struct audio_stream *stream,
        const char *keys)
{
    return strdup("");
}

static int in_set_gain(struct audio_stream_in *stream, float gain)
{
    return 0;
}

static ssize_t in_read(struct audio_stream_in *stream, void* buffer,
        		size_t bytes)
{
    ALOGV("in_read: bytes %zu", bytes);

    struct alsa_stream_in *in = (struct alsa_stream_in *)stream;
    struct alsa_audio_device *adev = in->dev;
    size_t frame_size = audio_stream_in_frame_size(stream);
    uint8_t *buf;
    bool abandoned = false;
    bool had_error = false;
    ssize_t ret;

    if (bytes == 0)
        return 0;

    buf = malloc(bytes);
    if (!buf)
        return -ENOMEM;

    /* acquiring hw device mutex systematically is useful if a low priority thread is waiting
     * on the output stream mutex - e.g. executing select_mode() while holding the hw device
     * mutex
     */
    pthread_mutex_lock(&in->lock);
    pthread_mutex_lock(&adev->lock);
    if (in->standby) {
        ret = start_input_stream(in);
        if (ret != 0) {
            pthread_mutex_unlock(&adev->lock);
            if (ret == -EBUSY)
                ALOGV("start_input_stream busy (old worker still exiting)");
            else
                ALOGE("start_input_stream failed with code %d", (int)ret);
            memset(buffer, 0, bytes);
            had_error = true;
            goto exit;
        }
    }

    pthread_mutex_unlock(&adev->lock);

    if (!in->worker) {
        in->standby = true;
        memset(buffer, 0, bytes);
        had_error = true;
        goto exit;
    }

    ret = pcm_worker_request(in->worker, PCM_WORKER_READ, buf, bytes,
                             &abandoned);
    if (abandoned) {
        ALOGW("in_read timed out; abandoned input worker");
        in->standby = true;
        buf = NULL; /* worker frees it after its blocked call returns */
        memset(buffer, 0, bytes);
        had_error = true;
    } else if (ret < 0) {
        ALOGE("in_read failed: %d", (int)ret);
        in->standby = true;
        pcm_worker_cancel(in->worker);
        memset(buffer, 0, bytes);
        had_error = true;
    } else {
        size_t copy = (size_t)ret < bytes ? (size_t)ret : bytes;

        memcpy(buffer, buf, copy);
        if (copy < bytes)
            memset((uint8_t *)buffer + copy, 0, bytes - copy);

        /*
         * Instead of writing zeroes here, we could trust the hardware
         * to always provide zeroes when muted.
         */
        if (adev->mic_mute)
            memset(buffer, 0, bytes);

        if (ret > 0)
            in->read += (unsigned int)(ret / frame_size);
    }

exit:
    free(buf);
    pthread_mutex_unlock(&in->lock);

    if (had_error) {
        usleep((int64_t)bytes * 1000000 / audio_stream_in_frame_size(stream) /
                in_get_sample_rate(&stream->common));
    }

    return (ssize_t)bytes;
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in *stream)
{
    return 0;
}

static int in_add_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int in_remove_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int adev_open_output_stream(struct audio_hw_device *dev,
        audio_io_handle_t handle,
        audio_devices_t devices,
        audio_output_flags_t flags,
        struct audio_config *config,
        struct audio_stream_out **stream_out,
        const char *address __unused)
{
    ALOGV("adev_open_output_stream...");

    struct alsa_audio_device *ladev = (struct alsa_audio_device *)dev;
    struct alsa_stream_out *out;
    snd_pcm_format_t req_format;
    int ret = 0;

    out = (struct alsa_stream_out *)calloc(1, sizeof(struct alsa_stream_out));
    if (!out)
        return -ENOMEM;

    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.add_audio_effect = out_add_audio_effect;
    out->stream.common.remove_audio_effect = out_remove_audio_effect;
    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;

    out->config.channels = CHANNEL_STEREO;
    out->config.period_size = PLAYBACK_PERIOD_SIZE;
    out->config.period_count = PLAYBACK_PERIOD_COUNT;

    /* Honor the requested format and rate. An unsupported format falls back
     * to S16_LE, and a rate of zero (no preference) to the default rate.
     */
    req_format = pcm_format_from_audio_format_safe(config->format);
    out->config.format = (req_format != SND_PCM_FORMAT_UNKNOWN) ? req_format
                                                                : SND_PCM_FORMAT_S16_LE;
    out->config.rate = (config->sample_rate != 0) ? config->sample_rate
                                                  : PLAYBACK_CODEC_SAMPLING_RATE;

    if (req_format == SND_PCM_FORMAT_UNKNOWN ||
           audio_channel_count_from_out_mask(config->channel_mask) != CHANNEL_STEREO ||
               out->config.rate != config->sample_rate) {
        config->sample_rate = out->config.rate;
        config->format = audio_format_from_pcm_format(out->config.format);
        config->channel_mask = audio_channel_out_mask_from_count(CHANNEL_STEREO);
        ret = -EINVAL;
    }

    ALOGI("adev_open_output_stream selects channels=%d rate=%d format=%d",
                out->config.channels, out->config.rate, out->config.format);

    out->dev = ladev;
    out->standby = 1;
    out->unavailable = false;

    config->format = out_get_format(&out->stream.common);
    config->channel_mask = out_get_channels(&out->stream.common);
    config->sample_rate = out_get_sample_rate(&out->stream.common);

    *stream_out = &out->stream;

    return 0;
}

static void adev_close_output_stream(struct audio_hw_device *dev,
        struct audio_stream_out *stream)
{
    struct alsa_stream_out *out = (struct alsa_stream_out *)stream;

    ALOGV("adev_close_output_stream...");
    out_standby(&out->stream.common);
    pthread_mutex_lock(&out->lock);
    if (out->worker) {
        pcm_worker_cancel(out->worker);
        pcm_worker_unref(out->worker);
        out->worker = NULL;
    }
    pthread_mutex_unlock(&out->lock);
    free(stream);
}

static int adev_set_parameters(struct audio_hw_device *dev, const char *kvpairs)
{
    ALOGV("adev_set_parameters");
    return -ENOSYS;
}

static char * adev_get_parameters(const struct audio_hw_device *dev,
        const char *keys)
{
    ALOGV("adev_get_parameters");
    return strdup("");
}

static int adev_init_check(const struct audio_hw_device *dev)
{
    ALOGV("adev_init_check");
    return 0;
}

static int adev_set_voice_volume(struct audio_hw_device *dev, float volume)
{
    ALOGV("adev_set_voice_volume: %f", volume);
    return -ENOSYS;
}

static int adev_set_master_volume(struct audio_hw_device *dev, float volume)
{
    ALOGV("adev_set_master_volume: %f", volume);
    return -ENOSYS;
}

static int adev_get_master_volume(struct audio_hw_device *dev, float *volume)
{
    ALOGV("adev_get_master_volume: %f", *volume);
    return -ENOSYS;
}

static int adev_set_master_mute(struct audio_hw_device *dev, bool muted)
{
    ALOGV("adev_set_master_mute: %d", muted);
    return -ENOSYS;
}

static int adev_get_master_mute(struct audio_hw_device *dev, bool *muted)
{
    ALOGV("adev_get_master_mute: %d", *muted);
    return -ENOSYS;
}

static int adev_set_mode(struct audio_hw_device *dev, audio_mode_t mode)
{
    ALOGV("adev_set_mode: %d", mode);
    return 0;
}

static int adev_set_mic_mute(struct audio_hw_device *dev, bool state)
{
    ALOGV("adev_set_mic_mute: %d",state);
    
    struct alsa_audio_device *adev = (struct alsa_audio_device *)dev;
    
    adev->mic_mute = state;

    return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state)
{
    ALOGV("adev_get_mic_mute");

    struct alsa_audio_device *adev = (struct alsa_audio_device *)dev;

    *state = adev->mic_mute;

    return 0;
}

static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev,
        const struct audio_config *config)
{
    size_t buffer_size = get_input_buffer_size(config->format, config->channel_mask);
    ALOGV("adev_get_input_buffer_size: %zu", buffer_size);
    return buffer_size;
}

static int adev_open_input_stream(struct audio_hw_device *dev,
        audio_io_handle_t handle,
        audio_devices_t devices,
        struct audio_config *config,
        struct audio_stream_in **stream_in,
        audio_input_flags_t flags __unused,
        const char *address __unused,
        audio_source_t source __unused)
{

    ALOGV("adev_open_input_stream...");

    struct alsa_audio_device *ladev = (struct alsa_audio_device *)dev;
    struct alsa_stream_in *in;
    int ret = 0;

    in = (struct alsa_stream_in *)calloc(1, sizeof(struct alsa_stream_in));
    if (!in)
        return -ENOMEM;

    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = in_dump;
    in->stream.common.set_parameters = in_set_parameters;
    in->stream.common.get_parameters = in_get_parameters;
    in->stream.common.add_audio_effect = in_add_audio_effect;
    in->stream.common.remove_audio_effect = in_remove_audio_effect;
    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;

    in->config.channels = CHANNEL_STEREO;
    in->config.rate = CAPTURE_CODEC_SAMPLING_RATE;
    in->config.format = SND_PCM_FORMAT_S32_LE;
    in->config.period_size = CAPTURE_PERIOD_SIZE;
    in->config.period_count = CAPTURE_PERIOD_COUNT;

    if (in->config.rate != config->sample_rate ||
           audio_channel_count_from_in_mask(config->channel_mask) != CHANNEL_STEREO ||
               in->config.format !=  pcm_format_from_audio_format(config->format) ) {
        ret = -EINVAL;
    }

    ALOGI("adev_open_input_stream selects channels=%d rate=%d format=%d",
                in->config.channels, in->config.rate, in->config.format);

    in->dev = ladev;
    in->standby = true;
    in->unavailable = false;

    config->format = in_get_format(&in->stream.common);
    config->channel_mask = in_get_channels(&in->stream.common);
    config->sample_rate = in_get_sample_rate(&in->stream.common);

    if (ret) {
        free(in);
    } else {
        *stream_in = &in->stream;
    }

    return ret;
 }

static void adev_close_input_stream(struct audio_hw_device *dev,
        			     struct audio_stream_in *in)
{
    struct alsa_stream_in *sin = (struct alsa_stream_in *)in;

    ALOGV("adev_close_input_stream...");
    in_standby(&in->common);
    pthread_mutex_lock(&sin->lock);
    if (sin->worker) {
        pcm_worker_cancel(sin->worker);
        pcm_worker_unref(sin->worker);
        sin->worker = NULL;
    }
    pthread_mutex_unlock(&sin->lock);
    free(in);
    return;
}

static int adev_dump(const audio_hw_device_t *device, int fd)
{
    ALOGV("adev_dump");
    return 0;
}

static int adev_close(hw_device_t *device)
{
    ALOGV("adev_close");
    free(device);
    return 0;
}

static int adev_open(const hw_module_t* module, const char* name,
        hw_device_t** device)
{
    struct alsa_audio_device *adev;
    char property[PROPERTY_VALUE_MAX];

    if (property_get("waydroid.pulse_runtime_path", property, "/run/user/1000/pulse") > 0) {
        setenv("PULSE_RUNTIME_PATH", property, 1);
    }

    ALOGV("adev_open: %s", name);

    if (strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0)
        return -EINVAL;

    adev = calloc(1, sizeof(struct alsa_audio_device));
    if (!adev)
        return -ENOMEM;

    adev->hw_device.common.tag = HARDWARE_DEVICE_TAG;
    adev->hw_device.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    adev->hw_device.common.module = (struct hw_module_t *) module;
    adev->hw_device.common.close = adev_close;
    adev->hw_device.init_check = adev_init_check;
    adev->hw_device.set_voice_volume = adev_set_voice_volume;
    adev->hw_device.set_master_volume = adev_set_master_volume;
    adev->hw_device.get_master_volume = adev_get_master_volume;
    adev->hw_device.set_master_mute = adev_set_master_mute;
    adev->hw_device.get_master_mute = adev_get_master_mute;
    adev->hw_device.set_mode = adev_set_mode;
    adev->hw_device.set_mic_mute = adev_set_mic_mute;
    adev->hw_device.get_mic_mute = adev_get_mic_mute;
    adev->hw_device.set_parameters = adev_set_parameters;
    adev->hw_device.get_parameters = adev_get_parameters;
    adev->hw_device.get_input_buffer_size = adev_get_input_buffer_size;
    adev->hw_device.open_output_stream = adev_open_output_stream;
    adev->hw_device.close_output_stream = adev_close_output_stream;
    adev->hw_device.open_input_stream = adev_open_input_stream;
    adev->hw_device.close_input_stream = adev_close_input_stream;
    adev->hw_device.dump = adev_dump;

    adev->out_devices = AUDIO_DEVICE_OUT_SPEAKER;
    adev->in_devices = AUDIO_DEVICE_IN_BUILTIN_MIC & ~AUDIO_DEVICE_BIT_IN;

    *device = &adev->hw_device.common;

    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = adev_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "Audio HAL for Waydroid",
        .author = "The Android Open Source Project",
        .methods = &hal_module_methods,
    },
};

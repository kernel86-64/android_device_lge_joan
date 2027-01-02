/*
 * SPDX-FileCopyrightText: The Android Open Source Project
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Primary audio HAL for the LG V30 (joan) on the mainline sdm845 machine
 * driver: one q6asm playback frontend (MultiMedia1, PCM 0) and one capture
 * frontend (MultiMedia2, PCM 1). The frontend has to be routed to a backend
 * before the PCM can be opened, so routes are applied from mixer_paths.xml
 * while the stream is in standby and every device change goes through
 * standby. Volume is left to the framework (software gain).
 */

#define LOG_TAG "audio_hw_joan"
/* #define LOG_NDEBUG 0 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <sound/asound.h>
#include <audio_route/audio_route.h>
#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <system/audio.h>
#include <tinyalsa/asoundlib.h>

#include "qcril_am_bridge.h"

#define MIXER_XML_PATH "/vendor/etc/mixer_paths.xml"
#define CARD_NAME "LGV30"

#define PCM_PLAYBACK 0
#define PCM_CAPTURE 1
#define PCM_VOICE_RX 2 /* MultiMedia3 */
#define PCM_VOICE_TX 3 /* MultiMedia4 */

#define VOICE_SESSION_MMODE1 0
#define VOICE_SESSION_MMODE2 1
#define VOICE_SESSION_VOICE  2

#define VOICE_VSID_MMODE1   0x11C05000U
#define VOICE_VSID_MMODE2   0x11DC5000U
#define VOICE_VSID_VOICE1   0x10C01000U
#define VOICE_VSID_VOICE2   0x10DC1000U
#define VOICE_VSID_VOLTE    0x10C02000U

#define VOICE_CALL_INACTIVE 1
#define VOICE_CALL_ACTIVE   2

#define VOICE_RX_PORT_SLIMBUS_0 0
#define VOICE_RX_PORT_TERT_MI2S 1

#define SAMPLE_RATE 48000
#define OUT_PERIOD_SIZE 960 /* 20 ms */
#define OUT_PERIOD_COUNT 6  /* 120 ms ring: absorbs GLINK/CPU jitter without long throttle waves */
#define IN_PERIOD_SIZE 960
#define IN_PERIOD_COUNT 6

#define PCM_OPEN_RETRIES 10
#define PCM_OPEN_WAIT_US 20000

#define PROP_QUAD_DAC    "persist.vendor.audio.joan.quad_dac"
#define PROP_DAC_FILTER  "persist.vendor.audio.joan.dac_filter"
#define PROP_DAC_TYPE    "persist.vendor.audio.joan.dac_type"
#define PROP_DAC_VOLUME  "persist.vendor.audio.joan.dac_volume"
#define PROP_HAPTIC_GAIN "persist.vendor.audio.joan.haptic_gain"

#define HAPTICS_DEV_PATH     "/dev/dw7800_haptics"
#define HAPTICS_DECIMATION   6 /* 48 kHz -> 8 kHz */
#define HAPTICS_SILENT_LIMIT 3 /* ~60 ms of silence -> auto-stop */
#define HAPTICS_DEFAULT_GAIN 3.5f

struct joan_audio_device {
    struct audio_hw_device hw_device;

    pthread_mutex_t lock; /* lock order: device, then stream */
    int card;
    int ctl_fd;
    struct audio_route *ar;
    time_t route_retry_after;
    int wake_pipe[2];
    pthread_t monitor_thread;
    bool monitor_running;
    bool monitor_stop;
    audio_mode_t mode;
    bool mic_mute;
    bool quad_dac;
    int dac_filter; /* 0..7, default 4 (Apodizing Fast) */
    int dac_type;   /* -1 = Auto (impedance), 0 = Normal, 1 = High-Z, 2 = AUX */
    int dac_volume; /* 0..24 (-24..0 dB), default 18 (-6 dB) */
    const char *out_path; /* route applied for the active output, or NULL */
    const char *in_path;
    bool voice_active;
    struct pcm *voice_rx_pcm;
    struct pcm *voice_tx_pcm;
    const char *voice_rx_path;
    const char *voice_tx_path;
    audio_devices_t voice_out_device;
    int voice_rx_port_idx;
    bool out_routing_explicit;
    float voice_volume;
    int voice_session;
    int vsid_state_mmode1;
    int vsid_state_mmode2;
    void *qcril_am;
    struct joan_stream_out *outputs;
    struct joan_stream_in *inputs;
};

struct joan_stream_out {
    struct audio_stream_out stream;

    pthread_mutex_t lock;
    struct joan_audio_device *dev;
    struct pcm_config config;
    struct pcm *pcm;
    audio_devices_t devices;
    audio_channel_mask_t channel_mask;
    bool has_haptic;
    int haptic_fd;
    float haptic_scale;
    float haptic_gain;
    unsigned int haptic_silent_periods;
    bool haptic_active;
    bool standby;
    bool downmix;
    uint64_t frames_written;
    uint64_t frames_presented; /* last presentation position reported */
    struct joan_stream_out *next;
};

struct joan_stream_in {
    struct audio_stream_in stream;

    pthread_mutex_t lock;
    struct joan_audio_device *dev;
    struct pcm_config config;
    struct pcm *pcm;
    audio_devices_t devices;
    audio_source_t source;
    bool standby;
    bool upmix_mono;
    uint64_t frames_read;
    struct joan_stream_in *next;
};

static const struct pcm_config out_config_default = {
    .channels = 2,
    .rate = SAMPLE_RATE,
    .period_size = OUT_PERIOD_SIZE,
    .period_count = OUT_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
    /*
     * Pre-buffer 2 periods (40 ms) before starting Q6ASM so cold starts out of
     * standby (e.g. notification playback waking mediaserver) do not underrun
     * on the very first period and trigger back-to-back AudioFlinger throttling.
     */
    .start_threshold = OUT_PERIOD_SIZE * 2,
    .avail_min = OUT_PERIOD_SIZE,
};

static const struct pcm_config in_config_default = {
    .channels = 1,
    .rate = SAMPLE_RATE,
    .period_size = IN_PERIOD_SIZE,
    .period_count = IN_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
    .start_threshold = 1,
};

#define WIRED_OUT_DEVICES (AUDIO_DEVICE_OUT_WIRED_HEADSET | \
                           AUDIO_DEVICE_OUT_WIRED_HEADPHONE | \
                           AUDIO_DEVICE_OUT_LINE)

static int do_out_standby(struct joan_stream_out *out);
static void haptics_close(struct joan_stream_out *out);
static int do_in_standby(struct joan_stream_in *in);
static int start_voice_call_locked(struct joan_audio_device *adev);
static void set_mixer_int(struct mixer *mixer, const char *name, int value);

static int find_card(void)
{
    char line[256];
    FILE *f = fopen("/proc/asound/cards", "r");
    int card = -1;

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        int n;
        char id[64];

        if (sscanf(line, " %d [%63[^] ]", &n, id) == 2 && !strcmp(id, CARD_NAME)) {
            card = n;
            break;
        }
    }
    fclose(f);
    return card;
}

static void wake_monitor(struct joan_audio_device *adev)
{
    if (adev->wake_pipe[1] >= 0) {
        char c = 1;
        (void)TEMP_FAILURE_RETRY(write(adev->wake_pipe[1], &c, 1));
    }
}

static bool card_ctl_alive_locked(struct joan_audio_device *adev)
{
    int pver = 0;

    if (adev->ctl_fd < 0)
        return false;
    return ioctl(adev->ctl_fd, SNDRV_CTL_IOCTL_PVERSION, &pver) == 0;
}

/*
 * Tear down every open ALSA fd on the disconnected sound card immediately so
 * kernel snd_card_disconnect_sync() unblocks and the resurrected card can bind.
 * Caller holds adev->lock; held_out / held_in indicate any stream lock already
 * held by the current thread to avoid self-deadlock.
 */
static void invalidate_card_locked(struct joan_audio_device *adev,
                                   struct joan_stream_out *held_out,
                                   struct joan_stream_in *held_in)
{
    if (!adev->ar && adev->ctl_fd < 0 && !adev->voice_rx_pcm && !adev->voice_tx_pcm)
        return;

    ALOGW("sound card %d disconnected; releasing all ALSA handles", adev->card);

    for (struct joan_stream_out *out = adev->outputs; out; out = out->next) {
        if (out != held_out)
            pthread_mutex_lock(&out->lock);
        if (out->pcm) {
            pcm_close(out->pcm);
            out->pcm = NULL;
        }
        haptics_close(out);
        out->standby = true;
        if (out != held_out)
            pthread_mutex_unlock(&out->lock);
    }

    for (struct joan_stream_in *in = adev->inputs; in; in = in->next) {
        if (in != held_in)
            pthread_mutex_lock(&in->lock);
        if (in->pcm) {
            pcm_close(in->pcm);
            in->pcm = NULL;
        }
        in->standby = true;
        in->upmix_mono = false;
        if (in != held_in)
            pthread_mutex_unlock(&in->lock);
    }

    if (adev->voice_rx_pcm) {
        pcm_close(adev->voice_rx_pcm);
        adev->voice_rx_pcm = NULL;
    }
    if (adev->voice_tx_pcm) {
        pcm_close(adev->voice_tx_pcm);
        adev->voice_tx_pcm = NULL;
    }
    adev->voice_active = false;
    adev->out_path = NULL;
    adev->in_path = NULL;
    adev->voice_rx_path = NULL;
    adev->voice_tx_path = NULL;

    if (adev->ar) {
        audio_route_free(adev->ar);
        adev->ar = NULL;
    }
    if (adev->ctl_fd >= 0) {
        close(adev->ctl_fd);
        adev->ctl_fd = -1;
    }
    adev->card = -1;
    adev->route_retry_after = 0;
    wake_monitor(adev);
}

static int resolve_auto_dac_type(struct mixer *mixer, audio_devices_t devices)
{
    struct mixer_ctl *ctl_l = mixer_get_ctl_by_name(mixer, "HPHL Impedance");
    struct mixer_ctl *ctl_r = mixer_get_ctl_by_name(mixer, "HPHR Impedance");
    int zl = ctl_l ? mixer_ctl_get_value(ctl_l, 0) : 0;
    int zr = ctl_r ? mixer_ctl_get_value(ctl_r, 0) : 0;
    int z = zl > zr ? zl : zr;

    if (devices & AUDIO_DEVICE_OUT_LINE)
        return 2; /* AUX */
    if (z <= 0 || z > 100000)
        return 0; /* Normal fallback if unmeasured/floating */
    if (z >= 600)
        return 2; /* AUX */
    if (z >= 50)
        return 1; /* High Impedance (2 Vrms HiFi2) */
    return 0;     /* Normal (1 Vrms HiFi1) */
}

static void apply_dac_settings_locked(struct joan_audio_device *adev, audio_devices_t devices)
{
    struct mixer *mixer;
    int hw_type;

    if (adev->card < 0)
        return;
    mixer = mixer_open(adev->card);
    if (!mixer)
        return;
    hw_type = adev->dac_type < 0 ? resolve_auto_dac_type(mixer, devices) : adev->dac_type;
    if (adev->dac_filter >= 0)
        set_mixer_int(mixer, "Headphone Digital Filter", adev->dac_filter);
    set_mixer_int(mixer, "Headphone Type", hw_type);
    if (adev->dac_volume >= 0)
        set_mixer_int(mixer, "Headphone Analog Volume", adev->dac_volume);
    mixer_close(mixer);
}

static int ensure_routes_locked(struct joan_audio_device *adev,
                                struct joan_stream_out *held_out,
                                struct joan_stream_in *held_in)
{
    struct timespec now;
    char ctl_path[64];
    int ctl_fd, sub = 1;
    int card;

    if (adev->ar) {
        if (card_ctl_alive_locked(adev))
            return 0;
        invalidate_card_locked(adev, held_out, held_in);
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -ENODEV;
    if (now.tv_sec < adev->route_retry_after)
        return -ENODEV;
    adev->route_retry_after = now.tv_sec + 1;

    /* The ADSP and its codec can appear after audioserver has booted. Do
     * not bind a different card at index zero or make this a permanent
     * failure. A later stream write/read will retry without blocking boot.
     */
    card = find_card();
    if (card < 0)
        return -ENODEV;

    snprintf(ctl_path, sizeof(ctl_path), "/dev/snd/controlC%d", card);
    ctl_fd = open(ctl_path, O_RDONLY | O_CLOEXEC);
    if (ctl_fd < 0)
        return -ENODEV;
    /* Required so snd_ctl_poll() registers on ctl->change_sleep for disconnect wakeup */
    (void)ioctl(ctl_fd, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &sub);

    adev->ar = audio_route_init(card, MIXER_XML_PATH);
    if (!adev->ar) {
        close(ctl_fd);
        return -ENODEV;
    }
    adev->card = card;
    adev->ctl_fd = ctl_fd;
    apply_dac_settings_locked(adev, adev->outputs ? adev->outputs->devices : AUDIO_DEVICE_NONE);
    ALOGI("audio routes ready on card %d", card);
    if (adev->qcril_am)
        qcril_am_bridge_notify_audio_ready(adev->qcril_am);
    wake_monitor(adev);
    return 0;
}

static int ensure_routes(struct joan_audio_device *adev)
{
    return ensure_routes_locked(adev, NULL, NULL);
}

/*
 * Zero-CPU watcher thread: blocks in poll() on wake_pipe[0] and ctl_fd
 * (events = 0 so normal EPOLLIN kctl events stay filtered in-kernel and only
 * EPOLLERR/EPOLLNVAL on snd_card_disconnect() wakes userspace). Immediately
 * releases all dead ALSA fds to unblock kernel snd_card_disconnect_sync(), and
 * automatically restores an active voice call once the card re-registers.
 */
static void *card_monitor_loop(void *arg)
{
    struct joan_audio_device *adev = arg;

    for (;;) {
        struct pollfd pfds[2];
        int nfds = 1;
        int timeout_ms = -1;
        int rc;

        pthread_mutex_lock(&adev->lock);
        if (adev->monitor_stop) {
            pthread_mutex_unlock(&adev->lock);
            break;
        }
        pfds[0].fd = adev->wake_pipe[0];
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;

        if (adev->ctl_fd >= 0) {
            pfds[1].fd = adev->ctl_fd;
            pfds[1].events = 0; /* wake only on POLLERR | POLLHUP | POLLNVAL */
            pfds[1].revents = 0;
            nfds = 2;
        } else if (adev->mode == AUDIO_MODE_IN_CALL && !adev->voice_active) {
            timeout_ms = 200;
        }
        pthread_mutex_unlock(&adev->lock);

        rc = TEMP_FAILURE_RETRY(poll(pfds, nfds, timeout_ms));
        if (rc < 0)
            continue;

        if (pfds[0].revents & POLLIN) {
            char drain[32];
            while (read(adev->wake_pipe[0], drain, sizeof(drain)) > 0) {
            }
        }

        pthread_mutex_lock(&adev->lock);
        if (adev->monitor_stop) {
            pthread_mutex_unlock(&adev->lock);
            break;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) &&
            adev->ctl_fd == pfds[1].fd) {
            invalidate_card_locked(adev, NULL, NULL);
        }
        if (adev->mode == AUDIO_MODE_IN_CALL && !adev->voice_active) {
            adev->route_retry_after = 0;
            if (ensure_routes_locked(adev, NULL, NULL) == 0) {
                ALOGI("restoring active voice call after sound card recovery");
                start_voice_call_locked(adev);
            }
        }
        pthread_mutex_unlock(&adev->lock);
    }
    return NULL;
}

static const char *output_path(audio_devices_t devices, audio_mode_t mode, bool quad_dac)
{
    if (devices & WIRED_OUT_DEVICES)
        return (quad_dac && mode != AUDIO_MODE_IN_CALL && mode != AUDIO_MODE_IN_COMMUNICATION)
                   ? "headphones-hifi"
                   : "headphones";
    if (devices & AUDIO_DEVICE_OUT_EARPIECE)
        return "earpiece";
    return "speaker";
}

static const char *voice_rx_path_for(audio_devices_t devices)
{
    if (devices & WIRED_OUT_DEVICES)
        return "voice-headphones";
    if (devices & AUDIO_DEVICE_OUT_SPEAKER)
        return "voice-speaker";
    return "voice-earpiece";
}

static const char *voice_tx_path_for(audio_devices_t devices)
{
    if (devices & AUDIO_DEVICE_OUT_WIRED_HEADSET)
        return "voice-headset-mic";
    return "voice-main-mic";
}

static int voice_rx_port_idx_for(audio_devices_t devices)
{
    if (devices & WIRED_OUT_DEVICES)
        return VOICE_RX_PORT_SLIMBUS_0;
    if (devices & AUDIO_DEVICE_OUT_SPEAKER)
        return VOICE_RX_PORT_TERT_MI2S;
    return VOICE_RX_PORT_SLIMBUS_0;
}

/*
 * wcd934x sizes the SLIMbus capture stream from the TX ports a path enables,
 * so the path has to match the channel count the PCM is opened with.
 */
static const char *input_path(audio_devices_t devices, unsigned int channels)
{
    if ((devices & AUDIO_DEVICE_IN_WIRED_HEADSET) == AUDIO_DEVICE_IN_WIRED_HEADSET)
        return "headset-mic";
    if (channels == 2)
        return "dual-mic";
    return "main-mic";
}

/* Must be called with the device lock held. */
static void set_out_route(struct joan_audio_device *adev, const char *path)
{
    if (adev->out_path == path || !adev->ar)
        return;
    if (adev->out_path)
        audio_route_reset_path(adev->ar, adev->out_path);
    adev->out_path = path;
    if (adev->voice_rx_path)
        audio_route_apply_path(adev->ar, adev->voice_rx_path);
    if (path)
        audio_route_apply_path(adev->ar, path);
    audio_route_update_mixer(adev->ar);
    ALOGV("output route: %s", path ? path : "none");
}

static void set_in_route(struct joan_audio_device *adev, const char *path)
{
    if (adev->in_path == path || !adev->ar)
        return;
    if (adev->in_path)
        audio_route_reset_path(adev->ar, adev->in_path);
    adev->in_path = path;
    if (adev->voice_tx_path)
        audio_route_apply_path(adev->ar, adev->voice_tx_path);
    if (path)
        audio_route_apply_path(adev->ar, path);
    audio_route_update_mixer(adev->ar);
    ALOGV("input route: %s", path ? path : "none");
}

static struct pcm *open_pcm(int card, int device, unsigned int flags, struct pcm_config *config)
{
    struct pcm *pcm = NULL;
    int i;

    for (i = 0; i < PCM_OPEN_RETRIES; i++) {
        errno = 0;
        pcm = pcm_open(card, device, flags, config);
        if (pcm && pcm_is_ready(pcm))
            return pcm;
        int err = errno;
        ALOGE("cannot open pcm %d,%d: %s", card, device, pcm ? pcm_get_error(pcm) : "?");
        if (pcm)
            pcm_close(pcm);
        pcm = NULL;
        if (err == ENODEV || err == ENOENT)
            break;
        usleep(PCM_OPEN_WAIT_US);
    }
    return NULL;
}

static int update_voice_routing_locked(struct joan_audio_device *adev, audio_devices_t devices);

/* ---------------------------------------------------------------- output */

static void haptics_close(struct joan_stream_out *out)
{
    if (out->haptic_fd >= 0) {
        close(out->haptic_fd);
        out->haptic_fd = -1;
    }
    out->haptic_active = false;
    out->haptic_silent_periods = 0;
}

static float read_haptic_gain_prop(void)
{
    char prop[PROPERTY_VALUE_MAX];
    char *end = NULL;
    float gain;

    if (property_get(PROP_HAPTIC_GAIN, prop, "") <= 0)
        return HAPTICS_DEFAULT_GAIN;
    gain = strtof(prop, &end);
    if (end == prop || gain < 0.0f)
        return HAPTICS_DEFAULT_GAIN;
    if (gain > 4.0f)
        gain = 4.0f;
    return gain;
}

static int haptics_open_if_needed(struct joan_stream_out *out)
{
    if (out->haptic_fd >= 0)
        return out->haptic_fd;
    out->haptic_fd = open(HAPTICS_DEV_PATH, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (out->haptic_fd < 0)
        ALOGW("cannot open %s: %s", HAPTICS_DEV_PATH, strerror(errno));
    return out->haptic_fd;
}

/* Must be called with device and stream locks held. */
static int do_out_standby(struct joan_stream_out *out)
{
    struct joan_audio_device *adev = out->dev;

    haptics_close(out);
    if (!out->standby) {
        if (out->pcm) {
            pcm_close(out->pcm);
            out->pcm = NULL;
        }
        haptics_close(out);
        out->standby = true;
        set_out_route(adev, NULL);
    }
    return 0;
}

static void standby_other_outputs_locked(struct joan_audio_device *adev,
                                         struct joan_stream_out *except)
{
    for (struct joan_stream_out *out = adev->outputs; out; out = out->next) {
        if (out == except)
            continue;
        pthread_mutex_lock(&out->lock);
        do_out_standby(out);
        pthread_mutex_unlock(&out->lock);
    }
}

static int start_output(struct joan_stream_out *out)
{
    struct joan_audio_device *adev = out->dev;
    const char *path;

    if (ensure_routes_locked(adev, out, NULL) != 0)
        return -ENODEV;

    standby_other_outputs_locked(adev, out);

    path = output_path(out->devices, adev->mode, adev->quad_dac);
    if (!strcmp(path, "headphones-hifi") && adev->dac_type < 0)
        apply_dac_settings_locked(adev, out->devices);
    set_out_route(adev, path);
    out->pcm = open_pcm(adev->card, PCM_PLAYBACK, PCM_OUT | PCM_MONOTONIC, &out->config);
    if (!out->pcm) {
        set_out_route(adev, NULL);
        return -ENODEV;
    }
    out->downmix = !strcmp(path, "speaker");
    if (out->has_haptic)
        out->haptic_gain = read_haptic_gain_prop();
    out->standby = false;
    return 0;
}

static uint32_t out_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct joan_stream_out *)stream)->config.rate;
}

static int out_set_sample_rate(struct audio_stream *stream __unused, uint32_t rate __unused)
{
    return -ENOSYS;
}

static size_t out_get_buffer_size(const struct audio_stream *stream)
{
    const struct joan_stream_out *out = (const struct joan_stream_out *)stream;

    return out->config.period_size *
           audio_stream_out_frame_size((const struct audio_stream_out *)stream);
}

static audio_channel_mask_t out_get_channels(const struct audio_stream *stream)
{
    return ((const struct joan_stream_out *)stream)->channel_mask;
}

static audio_format_t out_get_format(const struct audio_stream *stream __unused)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int out_set_format(struct audio_stream *stream __unused, audio_format_t format __unused)
{
    return -ENOSYS;
}

static int out_standby(struct audio_stream *stream)
{
    struct joan_stream_out *out = (struct joan_stream_out *)stream;

    pthread_mutex_lock(&out->dev->lock);
    pthread_mutex_lock(&out->lock);
    do_out_standby(out);
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_unlock(&out->dev->lock);
    return 0;
}

static int out_dump(const struct audio_stream *stream __unused, int fd __unused)
{
    return 0;
}

static int out_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct joan_stream_out *out = (struct joan_stream_out *)stream;
    struct joan_audio_device *adev = out->dev;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    char value[32];

    if (!parms)
        return -ENOMEM;
    if (str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_ROUTING, value, sizeof(value)) >= 0) {
        audio_devices_t devices = (audio_devices_t)strtoul(value, NULL, 0);

        pthread_mutex_lock(&adev->lock);
        pthread_mutex_lock(&out->lock);
        if (devices != AUDIO_DEVICE_NONE) {
            if (adev->mode != AUDIO_MODE_NORMAL && adev->mode != AUDIO_MODE_RINGTONE)
                adev->out_routing_explicit = true;
            if (devices != out->devices) {
                const char *path = output_path(devices, adev->mode, adev->quad_dac);

                /* the route can only change while the frontend is closed */
                if (!out->standby && (path != adev->out_path ||
                    (adev->voice_active && voice_tx_path_for(devices) != adev->voice_tx_path))) {
                    do_out_standby(out);
                } else if (!out->standby && path && !strcmp(path, "headphones-hifi")) {
                    /* Re-apply Auto-Impedance (e.g. late MBHC HEADPHONE -> LINEOUT/AUX) */
                    apply_dac_settings_locked(adev, devices);
                }
                out->devices = devices;
            }
        }
        pthread_mutex_unlock(&out->lock);
        if (devices != AUDIO_DEVICE_NONE &&
            (adev->mode == AUDIO_MODE_IN_CALL || adev->voice_active))
            update_voice_routing_locked(adev, devices);
        pthread_mutex_unlock(&adev->lock);
    }
    if (out->has_haptic) {
        float scale = 0.0f;
        if (str_parms_get_float(parms, "haptic_scale", &scale) >= 0) {
            if (scale < 0.0f)
                scale = 0.0f;
            else if (scale > 2.0f)
                scale = 2.0f;
            pthread_mutex_lock(&out->lock);
            out->haptic_scale = scale;
            pthread_mutex_unlock(&out->lock);
        }
    }
    str_parms_destroy(parms);
    return 0;
}

static char *out_get_parameters(const struct audio_stream *stream __unused,
                                const char *keys __unused)
{
    return strdup("");
}

static uint32_t out_get_latency(const struct audio_stream_out *stream)
{
    const struct joan_stream_out *out = (const struct joan_stream_out *)stream;

    return out->config.period_size * out->config.period_count * 1000 / out->config.rate;
}

static int out_set_volume(struct audio_stream_out *stream __unused, float left __unused,
                          float right __unused)
{
    return -ENOSYS;
}

static int write_speaker_pcm(struct joan_stream_out *out, const void *buffer, size_t bytes)
{
    const int16_t *src = buffer;
    int16_t mono[OUT_PERIOD_SIZE * 2];

    if (bytes % (2 * sizeof(int16_t)))
        return -EINVAL;

    /* The mono amplifier consumes one I2S slot. Feed the same L/R average
     * to both slots so right-panned audio is audible too. Keep unity gain
     * for centered audio and leave the caller's stereo buffer untouched.
     */
    while (bytes) {
        size_t chunk = bytes < sizeof(mono) ? bytes : sizeof(mono);
        size_t frames = chunk / (2 * sizeof(int16_t));
        int ret;

        for (size_t i = 0; i < frames; i++) {
            int16_t sample = ((int32_t)src[2 * i] + src[2 * i + 1]) / 2;

            mono[2 * i] = sample;
            mono[2 * i + 1] = sample;
        }
        ret = pcm_write(out->pcm, mono, chunk);
        if (ret)
            return ret;
        src += frames * 2;
        bytes -= chunk;
    }
    return 0;
}

static int write_haptic_and_audio_pcm(struct joan_stream_out *out, const void *buffer, size_t bytes)
{
    const int16_t *src = buffer;
    int16_t audio_buf[OUT_PERIOD_SIZE * 2];
    int8_t haptic_buf[OUT_PERIOD_SIZE / HAPTICS_DECIMATION + 1];

    if (bytes % (3 * sizeof(int16_t)))
        return -EINVAL;

    while (bytes) {
        size_t total_frames = bytes / (3 * sizeof(int16_t));
        size_t frames = total_frames < OUT_PERIOD_SIZE ? total_frames : OUT_PERIOD_SIZE;
        size_t h_samples = 0;
        int32_t peak = 0;
        float scale = out->haptic_scale * out->haptic_gain;
        int ret;

        for (size_t i = 0; i < frames; i++) {
            int16_t l = src[3 * i];
            int16_t r = src[3 * i + 1];

            if (out->downmix) {
                int16_t m = ((int32_t)l + r) / 2;
                audio_buf[2 * i] = m;
                audio_buf[2 * i + 1] = m;
            } else {
                audio_buf[2 * i] = l;
                audio_buf[2 * i + 1] = r;
            }
        }

        /* Decimate 48 kHz haptic channel by 6 -> 8 kHz s8 via boxcar average */
        for (size_t i = 0; i + HAPTICS_DECIMATION <= frames; i += HAPTICS_DECIMATION) {
            int32_t sum = 0;
            int32_t val;

            for (size_t k = 0; k < HAPTICS_DECIMATION; k++)
                sum += src[3 * (i + k) + 2];

            val = (int32_t)((sum / HAPTICS_DECIMATION) * scale) >> 8;
            if (val > 127)
                val = 127;
            else if (val < -127)
                val = -127;

            if (abs(val) > peak)
                peak = abs(val);
            haptic_buf[h_samples++] = (int8_t)val;
        }

        if (h_samples > 0) {
            if (peak > 1) {
                out->haptic_silent_periods = 0;
                out->haptic_active = true;
                if (haptics_open_if_needed(out) >= 0)
                    (void)write(out->haptic_fd, haptic_buf, h_samples);
            } else if (out->haptic_active) {
                out->haptic_silent_periods++;
                if (out->haptic_silent_periods >= HAPTICS_SILENT_LIMIT) {
                    haptics_close(out);
                } else if (out->haptic_fd >= 0) {
                    (void)write(out->haptic_fd, haptic_buf, h_samples);
                }
            }
        }

        ret = pcm_write(out->pcm, audio_buf, frames * 2 * sizeof(int16_t));
        if (ret)
            return ret;
        src += frames * 3;
        bytes -= frames * 3 * sizeof(int16_t);
    }
    return 0;
}

static ssize_t out_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
    struct joan_stream_out *out = (struct joan_stream_out *)stream;
    struct joan_audio_device *adev = out->dev;
    size_t frame_size = audio_stream_out_frame_size(stream);
    int ret = 0;

    pthread_mutex_lock(&out->lock);
    if (out->standby) {
        pthread_mutex_unlock(&out->lock);
        pthread_mutex_lock(&adev->lock);
        pthread_mutex_lock(&out->lock);
        if (out->standby)
            ret = start_output(out);
        pthread_mutex_unlock(&adev->lock);
    }

    if (ret == 0) {
        if (out->has_haptic)
            ret = write_haptic_and_audio_pcm(out, buffer, bytes);
        else
            ret = out->downmix ? write_speaker_pcm(out, buffer, bytes) :
                                 pcm_write(out->pcm, buffer, bytes);
    }
    if (ret == 0) {
        out->frames_written += bytes / frame_size;
    } else {
        ALOGE_IF(out->pcm, "pcm_write: %s", pcm_get_error(out->pcm));
        pthread_mutex_unlock(&out->lock);
        /* keep the mixer thread on time when the hardware is not there */
        usleep(bytes * 1000000ULL / frame_size / out_get_sample_rate(&stream->common));
        pthread_mutex_lock(&adev->lock);
        pthread_mutex_lock(&out->lock);
        do_out_standby(out);
        pthread_mutex_unlock(&adev->lock);
        out->frames_written += bytes / frame_size;
    }
    pthread_mutex_unlock(&out->lock);
    return bytes;
}

static int out_get_render_position(const struct audio_stream_out *stream __unused,
                                   uint32_t *dsp_frames __unused)
{
    return -ENOSYS;
}

/*
 * Always report a position. While the PCM is not running (standby, prepared
 * but not yet started, or recovering from an underrun) tinyalsa has no
 * timestamp, and returning an error makes AudioFlinger keep its last kernel
 * timestamp - on the first writes after standby that is one from the previous
 * playback, minutes old, and it reaches AudioTrack clients. Report the last
 * position at the current time instead: it does not move until the hardware
 * runs, which is also how AudioFlinger detects the start of the stream.
 */
static int out_get_presentation_position(const struct audio_stream_out *stream,
                                         uint64_t *frames, struct timespec *timestamp)
{
    struct joan_stream_out *out = (struct joan_stream_out *)stream;
    const unsigned int buffer_frames = out->config.period_size * out->config.period_count;
    unsigned int avail;

    pthread_mutex_lock(&out->lock);
    if (out->pcm && pcm_get_htimestamp(out->pcm, &avail, timestamp) == 0 &&
        avail <= buffer_frames) {
        uint64_t queued = buffer_frames - avail;

        /* never report a position older than one already reported */
        if (out->frames_written >= queued &&
            out->frames_written - queued >= out->frames_presented) {
            out->frames_presented = out->frames_written - queued;
            *frames = out->frames_presented;
            pthread_mutex_unlock(&out->lock);
            return 0;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, timestamp);
    *frames = out->frames_presented;
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_add_audio_effect(const struct audio_stream *stream __unused,
                                effect_handle_t effect __unused)
{
    return 0;
}

static int out_remove_audio_effect(const struct audio_stream *stream __unused,
                                   effect_handle_t effect __unused)
{
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *stream __unused,
                                        int64_t *timestamp __unused)
{
    return -ENOSYS;
}

/* ----------------------------------------------------------------- input */

static int do_in_standby(struct joan_stream_in *in)
{
    struct joan_audio_device *adev = in->dev;

    if (!in->standby) {
        if (in->pcm) {
            pcm_close(in->pcm);
            in->pcm = NULL;
        }
        in->standby = true;
        in->upmix_mono = false;
        set_in_route(adev, NULL);
    }
    return 0;
}

static void standby_other_inputs_locked(struct joan_audio_device *adev,
                                        struct joan_stream_in *except)
{
    for (struct joan_stream_in *in = adev->inputs; in; in = in->next) {
        if (in == except)
            continue;
        pthread_mutex_lock(&in->lock);
        do_in_standby(in);
        pthread_mutex_unlock(&in->lock);
    }
}

static int start_input(struct joan_stream_in *in)
{
    struct joan_audio_device *adev = in->dev;
    struct pcm_config cfg = in->config;
    const char *path;

    if (ensure_routes_locked(adev, NULL, in) != 0)
        return -ENODEV;

    standby_other_inputs_locked(adev, in);

    if (adev->voice_active) {
        /* Share the active 1-channel voice SLIMbus TX backend without altering AIF1_CAP ports */
        path = "voice-rec-mic";
        cfg.channels = 1;
        in->upmix_mono = (in->config.channels == 2);
    } else {
        path = input_path(in->devices, in->config.channels);
        if (!strcmp(path, "headset-mic")) {
            /* headset-mic enables 1 SLIM TX port (SLIM TX0); upmix mono for stereo clients */
            cfg.channels = 1;
            in->upmix_mono = (in->config.channels == 2);
        } else {
            in->upmix_mono = false;
        }
    }
    set_in_route(adev, path);
    in->pcm = open_pcm(adev->card, PCM_CAPTURE, PCM_IN | PCM_MONOTONIC, &cfg);
    if (!in->pcm) {
        set_in_route(adev, NULL);
        return -ENODEV;
    }
    in->standby = false;
    return 0;
}

static uint32_t in_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct joan_stream_in *)stream)->config.rate;
}

static int in_set_sample_rate(struct audio_stream *stream __unused, uint32_t rate __unused)
{
    return -ENOSYS;
}

static size_t in_get_buffer_size(const struct audio_stream *stream)
{
    const struct joan_stream_in *in = (const struct joan_stream_in *)stream;

    return in->config.period_size * in->config.channels * sizeof(int16_t);
}

static audio_channel_mask_t in_get_channels(const struct audio_stream *stream)
{
    const struct joan_stream_in *in = (const struct joan_stream_in *)stream;

    return audio_channel_in_mask_from_count(in->config.channels);
}

static audio_format_t in_get_format(const struct audio_stream *stream __unused)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int in_set_format(struct audio_stream *stream __unused, audio_format_t format __unused)
{
    return -ENOSYS;
}

static int in_standby(struct audio_stream *stream)
{
    struct joan_stream_in *in = (struct joan_stream_in *)stream;

    pthread_mutex_lock(&in->dev->lock);
    pthread_mutex_lock(&in->lock);
    do_in_standby(in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_unlock(&in->dev->lock);
    return 0;
}

static int in_dump(const struct audio_stream *stream __unused, int fd __unused)
{
    return 0;
}

static int in_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct joan_stream_in *in = (struct joan_stream_in *)stream;
    struct joan_audio_device *adev = in->dev;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    char value[32];

    if (!parms)
        return -ENOMEM;
    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&in->lock);
    if (str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_INPUT_SOURCE, value, sizeof(value)) >= 0)
        in->source = (audio_source_t)atoi(value);
    if (str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_ROUTING, value, sizeof(value)) >= 0) {
        audio_devices_t devices = (audio_devices_t)strtoul(value, NULL, 0);

        if (devices != AUDIO_DEVICE_NONE && devices != in->devices) {
            if (!in->standby &&
                input_path(devices, in->config.channels) != adev->in_path)
                do_in_standby(in);
            in->devices = devices;
        }
    }
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_unlock(&adev->lock);
    str_parms_destroy(parms);
    return 0;
}

static char *in_get_parameters(const struct audio_stream *stream __unused,
                               const char *keys __unused)
{
    return strdup("");
}

static int in_set_gain(struct audio_stream_in *stream __unused, float gain __unused)
{
    return 0;
}

static ssize_t in_read(struct audio_stream_in *stream, void *buffer, size_t bytes)
{
    struct joan_stream_in *in = (struct joan_stream_in *)stream;
    struct joan_audio_device *adev = in->dev;
    size_t frame_size = audio_stream_in_frame_size(stream);
    int ret = 0;

    pthread_mutex_lock(&in->lock);
    if (in->standby) {
        pthread_mutex_unlock(&in->lock);
        pthread_mutex_lock(&adev->lock);
        pthread_mutex_lock(&in->lock);
        if (in->standby)
            ret = start_input(in);
        pthread_mutex_unlock(&adev->lock);
    }

    if (ret == 0) {
        if (in->upmix_mono) {
            size_t mono_bytes = bytes / 2;
            ret = pcm_read(in->pcm, buffer, mono_bytes);
            if (ret == 0) {
                int16_t *samples = buffer;
                size_t frames = mono_bytes / sizeof(int16_t);
                for (size_t i = frames; i > 0; i--) {
                    int16_t s = samples[i - 1];
                    samples[2 * (i - 1)] = s;
                    samples[2 * (i - 1) + 1] = s;
                }
            }
        } else {
            ret = pcm_read(in->pcm, buffer, bytes);
        }
    }
    if (ret != 0) {
        ALOGE_IF(in->pcm, "pcm_read: %s", in->pcm ? pcm_get_error(in->pcm) : "");
        memset(buffer, 0, bytes);
        pthread_mutex_unlock(&in->lock);
        usleep(bytes * 1000000ULL / frame_size / in_get_sample_rate(&stream->common));
        pthread_mutex_lock(&adev->lock);
        pthread_mutex_lock(&in->lock);
        do_in_standby(in);
        pthread_mutex_unlock(&adev->lock);
    } else if (__atomic_load_n(&adev->mic_mute, __ATOMIC_RELAXED)) {
        memset(buffer, 0, bytes);
    }
    in->frames_read += bytes / frame_size;
    pthread_mutex_unlock(&in->lock);
    return bytes;
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in *stream __unused)
{
    return 0;
}

static int in_get_capture_position(const struct audio_stream_in *stream, int64_t *frames,
                                   int64_t *time)
{
    struct joan_stream_in *in = (struct joan_stream_in *)stream;
    struct timespec ts;
    unsigned int avail;
    int ret = -ENOSYS;

    pthread_mutex_lock(&in->lock);
    if (in->pcm && pcm_get_htimestamp(in->pcm, &avail, &ts) == 0) {
        *frames = in->frames_read + avail;
        *time = ts.tv_sec * 1000000000LL + ts.tv_nsec;
        ret = 0;
    }
    pthread_mutex_unlock(&in->lock);
    return ret;
}

static int in_add_audio_effect(const struct audio_stream *stream __unused,
                               effect_handle_t effect __unused)
{
    return 0;
}

static int in_remove_audio_effect(const struct audio_stream *stream __unused,
                                  effect_handle_t effect __unused)
{
    return 0;
}

/* ----------------------------------------------------------------- voice */

static void set_mixer_int(struct mixer *mixer, const char *name, int value)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, name);

    if (ctl)
        mixer_ctl_set_value(ctl, 0, value);
}

static int set_voice_kctl_int(struct joan_audio_device *adev, const char *name, int value)
{
    struct mixer *mixer;
    struct mixer_ctl *ctl;
    int ret;

    if (adev->card < 0)
        return -ENODEV;
    mixer = mixer_open(adev->card);
    if (!mixer)
        return -ENODEV;
    ctl = mixer_get_ctl_by_name(mixer, name);
    if (!ctl) {
        ALOGW("voice mixer control '%s' not found", name);
        mixer_close(mixer);
        return -ENOENT;
    }
    ret = mixer_ctl_set_value(ctl, 0, value);
    mixer_close(mixer);
    if (ret)
        ALOGE("failed to set '%s' = %d (%d)", name, value, ret);
    return ret;
}

static void apply_voice_volume_locked(struct joan_audio_device *adev)
{
    struct mixer *mixer;
    float vol = adev->voice_volume;

    if (adev->card < 0)
        return;
    if (vol < 0.0f)
        vol = 0.0f;
    if (vol > 1.0f)
        vol = 1.0f;

    mixer = mixer_open(adev->card);
    if (!mixer)
        return;

    if (adev->voice_out_device & WIRED_OUT_DEVICES) {
        int hp_vol = 54 + (int)(vol * 30.0f + 0.5f); /* -30..0 dB */
        set_mixer_int(mixer, "RX1 Digital Volume", hp_vol);
        set_mixer_int(mixer, "RX2 Digital Volume", hp_vol);
    } else if (adev->voice_out_device & AUDIO_DEVICE_OUT_SPEAKER) {
        int spk_vol = 2 + (int)(vol * 9.0f + 0.5f); /* 2..11 of 0..15 */
        set_mixer_int(mixer, "Speaker Playback Volume", spk_vol);
    } else {
        int ear_vol = 54 + (int)(vol * 34.0f + 0.5f); /* -30..+4 dB */
        set_mixer_int(mixer, "EAR PA Volume", 4);
        set_mixer_int(mixer, "RX0 Digital Volume", ear_vol);
    }

    mixer_close(mixer);
}

static void apply_voice_mic_mute_locked(struct joan_audio_device *adev)
{
    struct mixer *mixer;
    int gain = adev->mic_mute ? 0 : 84;

    if (adev->card < 0)
        return;
    mixer = mixer_open(adev->card);
    if (!mixer)
        return;
    set_mixer_int(mixer, "DEC6 Volume", gain);
    set_mixer_int(mixer, "DEC0 Volume", gain);
    mixer_close(mixer);
}

static void restore_default_volumes_locked(struct joan_audio_device *adev)
{
    struct mixer *mixer;

    if (adev->card < 0)
        return;
    mixer = mixer_open(adev->card);
    if (!mixer)
        return;
    set_mixer_int(mixer, "EAR PA Volume", 4);
    set_mixer_int(mixer, "RX0 Digital Volume", 84);
    set_mixer_int(mixer, "RX1 Digital Volume", 84);
    set_mixer_int(mixer, "RX2 Digital Volume", 84);
    set_mixer_int(mixer, "Speaker Playback Volume", 11);
    set_mixer_int(mixer, "DEC6 Volume", 84);
    set_mixer_int(mixer, "DEC0 Volume", 84);
    mixer_close(mixer);
}

static void set_voice_routes_locked(struct joan_audio_device *adev,
                                    const char *rx_path, const char *tx_path)
{
    if (!adev->ar)
        return;
    if (adev->voice_rx_path)
        audio_route_reset_path(adev->ar, adev->voice_rx_path);
    if (adev->voice_tx_path)
        audio_route_reset_path(adev->ar, adev->voice_tx_path);
    adev->voice_rx_path = rx_path;
    adev->voice_tx_path = tx_path;
    if (adev->out_path)
        audio_route_apply_path(adev->ar, adev->out_path);
    if (adev->in_path)
        audio_route_apply_path(adev->ar, adev->in_path);
    if (rx_path)
        audio_route_apply_path(adev->ar, rx_path);
    if (tx_path)
        audio_route_apply_path(adev->ar, tx_path);
    audio_route_update_mixer(adev->ar);
}

static void standby_all_streams_locked(struct joan_audio_device *adev)
{
    for (struct joan_stream_out *out = adev->outputs; out; out = out->next) {
        pthread_mutex_lock(&out->lock);
        do_out_standby(out);
        pthread_mutex_unlock(&out->lock);
    }
    for (struct joan_stream_in *in = adev->inputs; in; in = in->next) {
        pthread_mutex_lock(&in->lock);
        do_in_standby(in);
        pthread_mutex_unlock(&in->lock);
    }
}

static void stop_voice_call_locked(struct joan_audio_device *adev)
{
    bool was_active = adev->voice_active;
    bool had_routes = adev->voice_rx_path || adev->voice_tx_path;

    if (!was_active && !adev->voice_rx_pcm && !adev->voice_tx_pcm && !had_routes)
        return;

    ALOGI("stopping voice call");
    if (was_active)
        set_voice_kctl_int(adev, "Voice Call", 0);

    if (adev->voice_rx_pcm) {
        pcm_close(adev->voice_rx_pcm);
        adev->voice_rx_pcm = NULL;
    }
    if (adev->voice_tx_pcm) {
        pcm_close(adev->voice_tx_pcm);
        adev->voice_tx_pcm = NULL;
    }

    set_voice_routes_locked(adev, NULL, NULL);
    if (was_active || had_routes)
        restore_default_volumes_locked(adev);
    adev->voice_active = false;
}

static int start_voice_call_locked(struct joan_audio_device *adev)
{
    struct pcm_config rx_cfg = out_config_default;
    struct pcm_config tx_cfg = in_config_default;
    const char *rx_path;
    const char *tx_path;
    size_t silence_bytes;
    void *silence;
    int rx_port_idx;
    int ret;

    /*
     * Both wcd934x (SLIMbus stream enable) and tfa989x (speaker amp start)
     * only power up in SNDRV_PCM_TRIGGER_START, so the voice backend PCMs
     * must be started (not merely prepared) and kept running without XRUN
     * teardown for the duration of the call.
     */
    rx_cfg.start_threshold = 1;
    rx_cfg.stop_threshold = INT_MAX;
    tx_cfg.start_threshold = 1;
    tx_cfg.stop_threshold = INT_MAX;

    if (adev->voice_active)
        return 0;

    if (ensure_routes(adev) != 0) {
        ALOGE("voice call: audio routes not ready");
        return -ENODEV;
    }

    /* Put active media streams in standby so backend routing is clean */
    standby_all_streams_locked(adev);

    rx_path = voice_rx_path_for(adev->voice_out_device);
    tx_path = voice_tx_path_for(adev->voice_out_device);
    rx_port_idx = voice_rx_port_idx_for(adev->voice_out_device);

    ALOGI("starting voice call: dev=%#x rx=%s tx=%s session=%d",
          adev->voice_out_device, rx_path, tx_path, adev->voice_session);

    set_voice_routes_locked(adev, rx_path, tx_path);
    /* Program call volume and mic mute before starting backend PCMs to avoid 0 dB pop/leak */
    apply_voice_volume_locked(adev);
    apply_voice_mic_mute_locked(adev);

    adev->voice_rx_pcm = open_pcm(adev->card, PCM_VOICE_RX,
                                  PCM_OUT | PCM_MONOTONIC, &rx_cfg);
    if (!adev->voice_rx_pcm) {
        ALOGE("voice call: failed to open RX PCM");
        goto err;
    }
    if (pcm_prepare(adev->voice_rx_pcm) != 0) {
        ALOGE("voice call: failed to prepare RX PCM: %s",
              pcm_get_error(adev->voice_rx_pcm));
        goto err;
    }
    silence_bytes = rx_cfg.period_size * rx_cfg.channels * sizeof(int16_t);
    silence = calloc(1, silence_bytes);
    if (!silence || pcm_write(adev->voice_rx_pcm, silence, silence_bytes) != 0) {
        ALOGE("voice call: failed to start RX PCM: %s",
              pcm_get_error(adev->voice_rx_pcm));
        free(silence);
        goto err;
    }
    free(silence);

    adev->voice_tx_pcm = open_pcm(adev->card, PCM_VOICE_TX,
                                  PCM_IN | PCM_MONOTONIC, &tx_cfg);
    if (!adev->voice_tx_pcm) {
        ALOGE("voice call: failed to open TX PCM");
        goto err;
    }
    if (pcm_prepare(adev->voice_tx_pcm) != 0) {
        ALOGE("voice call: failed to prepare TX PCM: %s",
              pcm_get_error(adev->voice_tx_pcm));
        goto err;
    }
    if (pcm_start(adev->voice_tx_pcm) != 0) {
        ALOGE("voice call: failed to start TX PCM: %s",
              pcm_get_error(adev->voice_tx_pcm));
        goto err;
    }

    set_voice_kctl_int(adev, "Voice Session", adev->voice_session);
    set_voice_kctl_int(adev, "Voice Rx Port", rx_port_idx);
    ret = set_voice_kctl_int(adev, "Voice Call", 1);
    if (ret != 0) {
        ALOGE("voice call: failed to enable q6voice (%d)", ret);
        goto err;
    }

    adev->voice_active = true;
    adev->voice_rx_port_idx = rx_port_idx;
    return 0;

err:
    stop_voice_call_locked(adev);
    return -ENODEV;
}

static audio_devices_t sanitize_voice_out_device(audio_devices_t devices)
{
    if (devices & AUDIO_DEVICE_OUT_WIRED_HEADSET)
        return AUDIO_DEVICE_OUT_WIRED_HEADSET;
    if (devices & AUDIO_DEVICE_OUT_WIRED_HEADPHONE)
        return AUDIO_DEVICE_OUT_WIRED_HEADPHONE;
    if (devices & AUDIO_DEVICE_OUT_LINE)
        return AUDIO_DEVICE_OUT_LINE;
    if (devices & AUDIO_DEVICE_OUT_SPEAKER)
        return AUDIO_DEVICE_OUT_SPEAKER;
    return AUDIO_DEVICE_OUT_EARPIECE;
}

static int update_voice_routing_locked(struct joan_audio_device *adev,
                                       audio_devices_t devices)
{
    const char *new_rx_path;
    const char *new_tx_path;
    int new_rx_port_idx;

    if (devices == AUDIO_DEVICE_NONE)
        return 0;

    devices = sanitize_voice_out_device(devices);
    new_rx_path = voice_rx_path_for(devices);
    new_tx_path = voice_tx_path_for(devices);
    new_rx_port_idx = voice_rx_port_idx_for(devices);
    adev->voice_out_device = devices;

    if (!adev->voice_active)
        return 0;

    if (new_rx_path == adev->voice_rx_path &&
        new_tx_path == adev->voice_tx_path &&
        new_rx_port_idx == adev->voice_rx_port_idx)
        return 0;

    ALOGI("switching voice route to dev=%#x rx=%s tx=%s",
          devices, new_rx_path, new_tx_path);
    standby_all_streams_locked(adev);
    stop_voice_call_locked(adev);
    return start_voice_call_locked(adev);
}

/* ---------------------------------------------------------------- device */

static int adev_open_output_stream(struct audio_hw_device *dev, audio_io_handle_t handle __unused,
                                   audio_devices_t devices, audio_output_flags_t flags __unused,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out,
                                   const char *address __unused)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;
    struct joan_stream_out *out;

    *stream_out = NULL;
    if (config->sample_rate != SAMPLE_RATE || config->format != AUDIO_FORMAT_PCM_16_BIT ||
        (config->channel_mask != AUDIO_CHANNEL_OUT_STEREO &&
         config->channel_mask != AUDIO_CHANNEL_OUT_STEREO_HAPTIC_A)) {
        config->sample_rate = SAMPLE_RATE;
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        config->channel_mask = AUDIO_CHANNEL_OUT_STEREO_HAPTIC_A;
        return -EINVAL;
    }

    out = calloc(1, sizeof(*out));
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
    out->stream.get_presentation_position = out_get_presentation_position;

    pthread_mutex_init(&out->lock, NULL);
    out->dev = adev;
    out->config = out_config_default;
    out->devices = devices;
    out->channel_mask = config->channel_mask;
    out->has_haptic = (config->channel_mask & AUDIO_CHANNEL_HAPTIC_ALL) != 0;
    out->haptic_fd = -1;
    out->haptic_scale = 1.0f;
    out->haptic_gain = read_haptic_gain_prop();
    out->standby = true;

    pthread_mutex_lock(&adev->lock);
    out->next = adev->outputs;
    adev->outputs = out;
    pthread_mutex_unlock(&adev->lock);

    *stream_out = &out->stream;
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device *dev,
                                     struct audio_stream_out *stream)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;
    struct joan_stream_out *out = (struct joan_stream_out *)stream;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&out->lock);
    do_out_standby(out);
    pthread_mutex_unlock(&out->lock);
    for (struct joan_stream_out **pp = &adev->outputs; *pp; pp = &(*pp)->next) {
        if (*pp == out) {
            *pp = out->next;
            break;
        }
    }
    pthread_mutex_unlock(&adev->lock);
    pthread_mutex_destroy(&out->lock);
    free(out);
}

/* Device settings use the primary HAL so routing changes share the PCM lock.
 * Never flip the DAC pins under a running stream: the next write reopens it.
 */
static int vsid_to_session(uint32_t vsid)
{
    switch (vsid) {
    case VOICE_VSID_MMODE1:
    case VOICE_VSID_VOICE1:
    case VOICE_VSID_VOLTE:
        return VOICE_SESSION_MMODE1;
    case VOICE_VSID_MMODE2:
    case VOICE_VSID_VOICE2:
        return VOICE_SESSION_MMODE2;
    default:
        return -1;
    }
}

static void handle_vsid_params_locked(struct joan_audio_device *adev,
                                      struct str_parms *parms)
{
    char vsid_str[32];
    int call_state;
    unsigned long raw_vsid;
    uint32_t vsid;
    char *end = NULL;
    int sess;
    int desired = -1;

    if (str_parms_get_str(parms, "vsid", vsid_str, sizeof(vsid_str)) < 0 ||
        str_parms_get_int(parms, "call_state", &call_state) < 0)
        return;

    raw_vsid = strtoul(vsid_str, &end, 0);
    if (end == vsid_str || *end != '\0')
        return;

    vsid = (uint32_t)raw_vsid;
    ALOGI("voice call param: vsid=%#x (%u) call_state=%d (session=%d active=%d)",
          vsid, vsid, call_state, adev->voice_session, adev->voice_active);

    sess = vsid_to_session(vsid);
    if (sess == VOICE_SESSION_MMODE1)
        adev->vsid_state_mmode1 = call_state;
    else if (sess == VOICE_SESSION_MMODE2)
        adev->vsid_state_mmode2 = call_state;

    if (call_state == VOICE_CALL_ACTIVE && sess >= 0) {
        desired = sess;
    } else if (call_state == VOICE_CALL_INACTIVE) {
        if (adev->vsid_state_mmode1 == VOICE_CALL_ACTIVE)
            desired = VOICE_SESSION_MMODE1;
        else if (adev->vsid_state_mmode2 == VOICE_CALL_ACTIVE)
            desired = VOICE_SESSION_MMODE2;
    }

    if (desired >= 0 && desired != adev->voice_session) {
        adev->voice_session = desired;
        if (adev->voice_active) {
            int sret = set_voice_kctl_int(adev, "Voice Session", adev->voice_session);
            if (sret == 0) {
                apply_voice_volume_locked(adev);
                apply_voice_mic_mute_locked(adev);
            }
            ALOGI("voice call: switched active q6voice session -> %d (ret=%d)",
                  adev->voice_session, sret);
        }
    }
}

static void persist_int_prop(const char *prop, int val)
{
    char buf[16];

    snprintf(buf, sizeof(buf), "%d", val);
    property_set(prop, buf);
}

static int adev_set_parameters(struct audio_hw_device *dev, const char *kvpairs)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    int val, ret = 0;
    bool dac_changed = false;

    if (!parms)
        return -ENOMEM;
    pthread_mutex_lock(&adev->lock);
    handle_vsid_params_locked(adev, parms);
    if (str_parms_get_int(parms, "joan_quad_dac", &val) >= 0) {
        if (val != 0 && val != 1) {
            ret = -EINVAL;
            goto done;
        }
        if (adev->quad_dac != (bool)val) {
            ALOGI("quad_dac: %d -> %d", adev->quad_dac, val);
            for (struct joan_stream_out *out = adev->outputs; out; out = out->next) {
                pthread_mutex_lock(&out->lock);
                do_out_standby(out);
                pthread_mutex_unlock(&out->lock);
            }
            adev->quad_dac = val;
        }
        persist_int_prop(PROP_QUAD_DAC, val);
    }
    if (str_parms_get_int(parms, "joan_dac_filter", &val) >= 0) {
        if (val < 0 || val > 7) {
            ret = -EINVAL;
            goto done;
        }
        adev->dac_filter = val;
        persist_int_prop(PROP_DAC_FILTER, val);
        dac_changed = true;
    }
    if (str_parms_get_int(parms, "joan_dac_type", &val) >= 0) {
        if (val < -1 || val > 2) {
            ret = -EINVAL;
            goto done;
        }
        adev->dac_type = val;
        persist_int_prop(PROP_DAC_TYPE, val);
        dac_changed = true;
    }
    if (str_parms_get_int(parms, "joan_dac_volume", &val) >= 0) {
        if (val < 0 || val > 24) {
            ret = -EINVAL;
            goto done;
        }
        adev->dac_volume = val;
        persist_int_prop(PROP_DAC_VOLUME, val);
        dac_changed = true;
    }
    if (dac_changed && ensure_routes(adev) == 0)
        apply_dac_settings_locked(adev, adev->outputs ? adev->outputs->devices : AUDIO_DEVICE_NONE);
 done:
    pthread_mutex_unlock(&adev->lock);
    str_parms_destroy(parms);
    return ret;
}

static char *adev_get_parameters(const struct audio_hw_device *dev, const char *keys)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;
    struct str_parms *query = str_parms_create_str(keys);
    struct str_parms *reply = str_parms_create();
    struct mixer *mixer = NULL;
    char *result;

    if (!query || !reply) {
        if (query) str_parms_destroy(query);
        if (reply) str_parms_destroy(reply);
        return strdup("");
    }
    pthread_mutex_lock(&adev->lock);
    if (str_parms_has_key(query, "all_call_states")) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%u:%d,%u:%d,",
                 VOICE_VSID_MMODE1, adev->vsid_state_mmode1,
                 VOICE_VSID_MMODE2, adev->vsid_state_mmode2);
        str_parms_add_str(reply, "all_call_states", buf);
    }
    if (str_parms_has_key(query, "audio_mode"))
        str_parms_add_int(reply, "audio_mode", adev->mode);
    if (str_parms_has_key(query, "joan_quad_dac"))
        str_parms_add_int(reply, "joan_quad_dac", adev->quad_dac);
    if (str_parms_has_key(query, "joan_dac_available")) {
        bool available = false;
        if (!mixer && ensure_routes(adev) == 0)
            mixer = mixer_open(adev->card);
        if (mixer)
            available = mixer_get_ctl_by_name(mixer, "Headphone Mode") != NULL;
        str_parms_add_int(reply, "joan_dac_available", available);
    }
    if (str_parms_has_key(query, "joan_dac_filter"))
        str_parms_add_int(reply, "joan_dac_filter", adev->dac_filter);
    if (str_parms_has_key(query, "joan_dac_type"))
        str_parms_add_int(reply, "joan_dac_type", adev->dac_type);
    if (str_parms_has_key(query, "joan_dac_volume"))
        str_parms_add_int(reply, "joan_dac_volume", adev->dac_volume);
    if (mixer)
        mixer_close(mixer);
    pthread_mutex_unlock(&adev->lock);
    result = str_parms_to_str(reply);
    str_parms_destroy(query);
    str_parms_destroy(reply);
    return result;
}

static int adev_init_check(const struct audio_hw_device *dev __unused)
{
    return 0;
}

static int adev_set_voice_volume(struct audio_hw_device *dev, float volume)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    adev->voice_volume = volume;
    if (adev->voice_active)
        apply_voice_volume_locked(adev);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_set_master_volume(struct audio_hw_device *dev __unused, float volume __unused)
{
    return -ENOSYS;
}

static int adev_get_master_volume(struct audio_hw_device *dev __unused, float *volume __unused)
{
    return -ENOSYS;
}

static int adev_set_master_mute(struct audio_hw_device *dev __unused, bool muted __unused)
{
    return -ENOSYS;
}

static int adev_get_master_mute(struct audio_hw_device *dev __unused, bool *muted __unused)
{
    return -ENOSYS;
}

static int adev_set_mode(struct audio_hw_device *dev, audio_mode_t mode)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    ALOGI("set_mode: %d -> %d", adev->mode, mode);
    if (mode == AUDIO_MODE_NORMAL || mode == AUDIO_MODE_RINGTONE)
        adev->out_routing_explicit = false;
    adev->mode = mode;
    for (struct joan_stream_out *out = adev->outputs; out; out = out->next) {
        pthread_mutex_lock(&out->lock);
        if (!out->standby &&
            output_path(out->devices, adev->mode, adev->quad_dac) != adev->out_path)
            do_out_standby(out);
        pthread_mutex_unlock(&out->lock);
    }
    if (mode == AUDIO_MODE_IN_CALL) {
        if (!adev->voice_active) {
            audio_devices_t dev_out = AUDIO_DEVICE_OUT_EARPIECE;
            if (adev->outputs) {
                if (adev->outputs->devices & WIRED_OUT_DEVICES)
                    dev_out = sanitize_voice_out_device(adev->outputs->devices);
                else if (adev->out_routing_explicit &&
                         (adev->outputs->devices & AUDIO_DEVICE_OUT_SPEAKER))
                    dev_out = AUDIO_DEVICE_OUT_SPEAKER;
            }
            adev->voice_out_device = dev_out;
            start_voice_call_locked(adev);
        }
        wake_monitor(adev);
    } else if (adev->voice_active) {
        stop_voice_call_locked(adev);
        adev->out_routing_explicit = false;
        wake_monitor(adev);
    }
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_set_mic_mute(struct audio_hw_device *dev, bool state)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    __atomic_store_n(&adev->mic_mute, state, __ATOMIC_RELAXED);
    if (adev->voice_active)
        apply_voice_mic_mute_locked(adev);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state)
{
    const struct joan_audio_device *adev = (const struct joan_audio_device *)dev;

    *state = __atomic_load_n(&adev->mic_mute, __ATOMIC_RELAXED);
    return 0;
}

static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev __unused,
                                         const struct audio_config *config)
{
    return IN_PERIOD_SIZE * audio_channel_count_from_in_mask(config->channel_mask) *
           sizeof(int16_t);
}

static int adev_open_input_stream(struct audio_hw_device *dev, audio_io_handle_t handle __unused,
                                  audio_devices_t devices, struct audio_config *config,
                                  struct audio_stream_in **stream_in,
                                  audio_input_flags_t flags __unused,
                                  const char *address __unused, audio_source_t source)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;
    struct joan_stream_in *in;
    unsigned int channels;

    *stream_in = NULL;
    channels = audio_channel_count_from_in_mask(config->channel_mask);
    if (config->sample_rate != SAMPLE_RATE || config->format != AUDIO_FORMAT_PCM_16_BIT ||
        (channels != 1 && channels != 2)) {
        config->sample_rate = SAMPLE_RATE;
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        config->channel_mask = AUDIO_CHANNEL_IN_MONO;
        return -EINVAL;
    }

    in = calloc(1, sizeof(*in));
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
    in->stream.get_capture_position = in_get_capture_position;

    pthread_mutex_init(&in->lock, NULL);
    in->dev = adev;
    in->config = in_config_default;
    in->config.channels = channels;
    in->devices = devices;
    in->source = source;
    in->standby = true;

    pthread_mutex_lock(&adev->lock);
    in->next = adev->inputs;
    adev->inputs = in;
    pthread_mutex_unlock(&adev->lock);

    *stream_in = &in->stream;
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device *dev, struct audio_stream_in *stream)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)dev;
    struct joan_stream_in *in = (struct joan_stream_in *)stream;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&in->lock);
    do_in_standby(in);
    pthread_mutex_unlock(&in->lock);
    for (struct joan_stream_in **pp = &adev->inputs; *pp; pp = &(*pp)->next) {
        if (*pp == in) {
            *pp = in->next;
            break;
        }
    }
    pthread_mutex_unlock(&adev->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

static int adev_dump(const audio_hw_device_t *device __unused, int fd __unused)
{
    return 0;
}

static int32_t joan_qcril_set_params(void *ctx, const char *kvpairs)
{
    struct audio_hw_device *dev = (struct audio_hw_device *)ctx;

    if (!dev || !kvpairs)
        return -EINVAL;
    return adev_set_parameters(dev, kvpairs);
}

static void joan_qcril_get_params(void *ctx, const char *keys,
                                  char *reply, size_t reply_len)
{
    struct audio_hw_device *dev = (struct audio_hw_device *)ctx;
    char *res;

    if (!dev || !reply || reply_len == 0)
        return;

    res = adev_get_parameters(dev, keys ? keys : "");
    if (res) {
        snprintf(reply, reply_len, "%s", res);
        free(res);
    } else {
        reply[0] = '\0';
    }
}

static int adev_close(hw_device_t *device)
{
    struct joan_audio_device *adev = (struct joan_audio_device *)device;
    bool monitor_running;
    void *qcril_am;

    pthread_mutex_lock(&adev->lock);
    adev->monitor_stop = true;
    monitor_running = adev->monitor_running;
    adev->monitor_running = false;
    wake_monitor(adev);
    pthread_mutex_unlock(&adev->lock);
    if (monitor_running)
        pthread_join(adev->monitor_thread, NULL);

    pthread_mutex_lock(&adev->lock);
    qcril_am = adev->qcril_am;
    adev->qcril_am = NULL;
    pthread_mutex_unlock(&adev->lock);
    if (qcril_am)
        qcril_am_bridge_stop(qcril_am);

    pthread_mutex_lock(&adev->lock);
    stop_voice_call_locked(adev);
    invalidate_card_locked(adev, NULL, NULL);
    pthread_mutex_unlock(&adev->lock);

    if (adev->wake_pipe[0] >= 0)
        close(adev->wake_pipe[0]);
    if (adev->wake_pipe[1] >= 0)
        close(adev->wake_pipe[1]);
    pthread_mutex_destroy(&adev->lock);
    free(adev);
    return 0;
}

static int adev_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
    struct joan_audio_device *adev;

    if (strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0)
        return -EINVAL;

    adev = calloc(1, sizeof(*adev));
    if (!adev)
        return -ENOMEM;

    adev->hw_device.common.tag = HARDWARE_DEVICE_TAG;
    adev->hw_device.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    adev->hw_device.common.module = (struct hw_module_t *)module;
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

    pthread_mutex_init(&adev->lock, NULL);
    adev->mode = AUDIO_MODE_NORMAL;
    adev->card = -1;
    adev->ctl_fd = -1;
    adev->wake_pipe[0] = -1;
    adev->wake_pipe[1] = -1;
    adev->quad_dac = property_get_int32(PROP_QUAD_DAC, 0) == 1;
    adev->dac_filter = property_get_int32(PROP_DAC_FILTER, 4);
    adev->dac_type = property_get_int32(PROP_DAC_TYPE, -1);
    adev->dac_volume = property_get_int32(PROP_DAC_VOLUME, 18);
    adev->voice_out_device = AUDIO_DEVICE_OUT_EARPIECE;
    adev->voice_volume = 0.8f;
    adev->voice_session = VOICE_SESSION_MMODE1;
    adev->vsid_state_mmode1 = VOICE_CALL_INACTIVE;
    adev->vsid_state_mmode2 = VOICE_CALL_INACTIVE;

    if (pipe2(adev->wake_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        adev->wake_pipe[0] = -1;
        adev->wake_pipe[1] = -1;
    }

    /*
     * Without a sound card (ADSP or codec not up) keep running with no
     * routes: the streams then play into the void at real-time pace
     * instead of failing audioserver, which would block boot.
     */
    if (ensure_routes(adev) != 0)
        ALOGW("audio card not ready; streams will retry route initialization");

    void *qcril_am = qcril_am_bridge_start(&adev->hw_device,
                                           joan_qcril_set_params,
                                           joan_qcril_get_params);

    pthread_mutex_lock(&adev->lock);
    adev->qcril_am = qcril_am;
    if (adev->wake_pipe[0] >= 0 &&
        pthread_create(&adev->monitor_thread, NULL, card_monitor_loop, adev) == 0)
        adev->monitor_running = true;
    pthread_mutex_unlock(&adev->lock);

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
        .name = "LG V30 audio HAL",
        .author = "The LineageOS Project",
        .methods = &hal_module_methods,
    },
};

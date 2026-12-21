/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Keep the wall clock across reboots on joan.
 *
 * The PM8998 RTC counts seconds but cannot be set from Linux (LG's boot
 * chain keeps it read-only), so it boots at 1970 plus uptime-since-reset.
 * Like Qualcomm's time_daemon, keep the difference between the wall clock
 * and the RTC in /data and apply it at boot; whenever the clock is set
 * (network time, the user), store the new difference.
 */

#define LOG_TAG "joan_timekeep"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/rtc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>

#define RTC_DEV "/dev/rtc0"
#define OFFSET_DIR "/data/vendor/time"
#define OFFSET_FILE OFFSET_DIR "/rtc_offset"
/* Anything before 2020-01-01T00:00:00Z is an unset clock. */
#define SANE_EPOCH 1577836800LL
/* Matches kernel KTIME_SEC_MAX (year 2262) and TIME_SETTOD_SEC_MAX (year 2232). */
#define KTIME_SEC_MAX_SAFE 9223372036LL
#define TIME_SETTOD_SEC_MAX_SAFE (KTIME_SEC_MAX_SAFE - 30LL * 365 * 24 * 3600)
/* Ignore <=1s integer RTC truncation jitter on suspend/resume timerfd wakeups. */
#define MIN_OFFSET_DELTA_SECS 2LL

static void sleep_ms(long ms)
{
    struct timespec req = {
        .tv_sec = ms / 1000,
        .tv_nsec = (ms % 1000) * 1000000L,
    };
    nanosleep(&req, NULL);
}

/*
 * Linux /dev/rtc0 enforces single-open exclusivity (RTC_DEV_BUSY -> -EBUSY).
 * When system_server sets the clock via SystemClockTime, it calls
 * settimeofday() (waking our timerfd immediately) and then opens /dev/rtc0
 * O_RDWR to attempt RTC_SET_TIME. Retry briefly on EBUSY/ENOENT/EACCES/EINTR
 * so concurrent opens or early ueventd node setup never drop an event.
 */
static int read_rtc(int64_t *secs, int max_retries, long retry_ms)
{
    struct rtc_time tm;
    struct tm t = {};
    int fd = -1;
    int ret;

    for (int attempt = 0; ; attempt++) {
        fd = open(RTC_DEV, O_RDONLY | O_CLOEXEC);
        if (fd >= 0)
            break;
        ret = -errno;
        if (attempt >= max_retries ||
            (ret != -EBUSY && ret != -ENOENT && ret != -EACCES && ret != -EINTR)) {
            return ret;
        }
        sleep_ms(retry_ms);
    }

    do {
        ret = ioctl(fd, RTC_RD_TIME, &tm);
    } while (ret < 0 && errno == EINTR);

    int saved_errno = errno;
    close(fd);
    if (ret < 0)
        return -saved_errno;

    t.tm_sec = tm.tm_sec;
    t.tm_min = tm.tm_min;
    t.tm_hour = tm.tm_hour;
    t.tm_mday = tm.tm_mday;
    t.tm_mon = tm.tm_mon;
    t.tm_year = tm.tm_year;
    *secs = (int64_t)timegm(&t);
    if (*secs < 0)
        return -EINVAL;
    return 0;
}

static int load_offset(int64_t *offset)
{
    int fd = open(OFFSET_FILE, O_RDONLY | O_CLOEXEC);
    char buf[64];
    char *end = NULL;
    ssize_t n;
    long long v;

    if (fd < 0)
        return -errno;
    do {
        n = read(fd, buf, sizeof(buf) - 1);
    } while (n < 0 && errno == EINTR);
    int saved_errno = errno;
    close(fd);
    if (n < 0)
        return -saved_errno;
    if (n == 0)
        return -EINVAL;

    buf[n] = '\0';
    errno = 0;
    v = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf || (*end != '\0' && *end != '\n'))
        return -EINVAL;
    if (v <= 0 || v >= TIME_SETTOD_SEC_MAX_SAFE)
        return -ERANGE;

    *offset = (int64_t)v;
    return 0;
}

static int save_offset(int64_t offset)
{
    const char tmp[] = OFFSET_FILE ".tmp";
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%lld\n", (long long)offset);
    if (len <= 0 || (size_t)len >= sizeof(buf))
        return -EINVAL;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        int err = -errno;
        ALOGE("cannot open %s: %s", tmp, strerror(errno));
        return err;
    }

    ssize_t written;
    do {
        written = write(fd, buf, (size_t)len);
    } while (written < 0 && errno == EINTR);

    if (written != (ssize_t)len || fsync(fd) < 0) {
        int err = -errno;
        ALOGE("cannot write/fsync %s: %s", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return err < 0 ? err : -EIO;
    }
    if (close(fd) < 0) {
        int err = -errno;
        ALOGE("cannot close %s: %s", tmp, strerror(errno));
        unlink(tmp);
        return err;
    }

    if (rename(tmp, OFFSET_FILE) < 0) {
        int err = -errno;
        ALOGE("cannot rename %s to %s: %s", tmp, OFFSET_FILE, strerror(errno));
        unlink(tmp);
        return err;
    }

    int dfd = open(OFFSET_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    return 0;
}

/* Arm a far-away absolute timer that is cancelled when the clock is set. */
static int arm_clock_watch(int tfd)
{
    struct itimerspec its = {};

#if LONG_MAX > INT32_MAX
    its.it_value.tv_sec = (time_t)KTIME_SEC_MAX_SAFE;
#else
    its.it_value.tv_sec = INT32_MAX;
#endif
    return timerfd_settime(tfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL);
}

int main(void)
{
    int64_t rtc = 0, saved_offset = 0;
    bool have_saved = false;
    struct timespec now;
    int ret, tfd;

    umask(0077);

    ret = read_rtc(&rtc, 50, 100);
    if (ret < 0) {
        ALOGE("cannot read %s: %s", RTC_DEV, strerror(-ret));
        return 1;
    }

    have_saved = (load_offset(&saved_offset) == 0);

    if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
        if (have_saved && saved_offset < TIME_SETTOD_SEC_MAX_SAFE - rtc) {
            int64_t restored = rtc + saved_offset;
            if (restored >= SANE_EPOCH &&
                (now.tv_sec < SANE_EPOCH || restored > (int64_t)now.tv_sec)) {
                struct timeval tv = { .tv_sec = (time_t)restored };

                if (settimeofday(&tv, NULL) < 0)
                    ALOGE("settimeofday(%lld): %s", (long long)restored, strerror(errno));
                else
                    ALOGI("restored the wall clock (rtc %lld + offset %lld = %lld)",
                          (long long)rtc, (long long)saved_offset, (long long)restored);
            }
        } else if (!have_saved && now.tv_sec >= SANE_EPOCH) {
            int64_t offset = (int64_t)now.tv_sec - rtc;
            if (offset > 0 && offset < TIME_SETTOD_SEC_MAX_SAFE &&
                save_offset(offset) == 0) {
                saved_offset = offset;
                have_saved = true;
                ALOGI("seeded rtc offset %lld at startup", (long long)offset);
            }
        }
    }

    tfd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
    if (tfd < 0 || arm_clock_watch(tfd) < 0) {
        ALOGE("timerfd: %s", strerror(errno));
        return 1;
    }

    for (;;) {
        uint64_t expirations;
        ssize_t n = read(tfd, &expirations, sizeof(expirations));

        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != ECANCELED) {
                ALOGE("timerfd read: %s", strerror(errno));
                return 1;
            }
        }
        if (arm_clock_watch(tfd) < 0) {
            ALOGE("arm_clock_watch: %s", strerror(errno));
            return 1;
        }

        /*
         * Read /dev/rtc0 first (may retry up to 500 ms on EBUSY while
         * system_server accesses it), then sample CLOCK_REALTIME immediately
         * afterwards so retry sleep does not skew (now.tv_sec - rtc).
         */
        ret = read_rtc(&rtc, 50, 10);
        if (ret < 0) {
            ALOGW("cannot read %s after clock update: %s", RTC_DEV, strerror(-ret));
            continue;
        }

        if (clock_gettime(CLOCK_REALTIME, &now) < 0 || now.tv_sec < SANE_EPOCH)
            continue;

        int64_t offset = (int64_t)now.tv_sec - rtc;
        if (offset <= 0 || offset >= TIME_SETTOD_SEC_MAX_SAFE)
            continue;

        /* Skip no-op / 1s jitter wakeups from timekeeping_resume() -> timerfd_resume(). */
        if (have_saved && llabs(offset - saved_offset) < MIN_OFFSET_DELTA_SECS)
            continue;

        if (save_offset(offset) == 0) {
            saved_offset = offset;
            have_saved = true;
            ALOGI("clock set; stored rtc offset %lld", (long long)offset);
        }
    }
}

// SPDX-FileCopyrightText: The LineageOS Project
// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "joan_adb_suspend"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <sys/socket.h>

#include <hardware_legacy/power.h>
#include <log/log.h>

#define UDC_STATE "/sys/devices/platform/soc@0/a800000.usb/udc/a800000.usb/state"
#define WAKE_LOCK "joan-adb-usb"

static int open_uevent_socket(void)
{
    struct sockaddr_nl addr = {
        .nl_family = AF_NETLINK,
        .nl_pid = 0,
        .nl_groups = 1,
    };
    int sz = 64 * 1024;
    int fd = socket(PF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                    NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return -1;

    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void sleep_ms(long ms)
{
    struct timespec req = {
        .tv_sec = ms / 1000,
        .tv_nsec = (ms % 1000) * 1000000L,
    };
    nanosleep(&req, NULL);
}

static void drain_uevents(int nl_fd)
{
    char buf[4096];
    while (TEMP_FAILURE_RETRY(recv(nl_fd, buf, sizeof(buf), 0)) > 0) {
    }
}

static void set_wake_lock(bool want, bool *held)
{
    if (want && !*held) {
        if (acquire_wake_lock(PARTIAL_WAKE_LOCK, WAKE_LOCK) == 0)
            *held = true;
        else
            ALOGE("Cannot acquire USB wake lock");
    } else if (!want && *held) {
        release_wake_lock(WAKE_LOCK);
        *held = false;
    }
}

int main(void)
{
    int nl_fd = open_uevent_socket();
    int udc_fd = -1;
    bool held = false;

    if (nl_fd < 0) {
        ALOGE("Cannot open uevent socket: %s", strerror(errno));
        return 1;
    }

    /*
     * Only run while the ADB FunctionFS service is ready. While dwc3 is in
     * USB_ROLE_HOST (OTG or DisplayPort Alt Mode), dwc3_gadget_exit() removes
     * the UDC sysfs node; release any held wake lock and sleep on netlink
     * uevents until dwc3_gadget_init() adds the UDC back.
     */
    for (;;) {
        if (udc_fd < 0) {
            set_wake_lock(false, &held);
            /*
             * Drain stale uevents accumulated while udc_fd was open before
             * trying open(), so any UDC add racing after a failed open()
             * still delivers a fresh uevent to wake poll().
             */
            drain_uevents(nl_fd);
            udc_fd = open(UDC_STATE, O_RDONLY | O_CLOEXEC);
            if (udc_fd < 0) {
                struct pollfd pfd = { .fd = nl_fd, .events = POLLIN };
                if (TEMP_FAILURE_RETRY(poll(&pfd, 1, -1)) < 0) {
                    ALOGE("uevent poll failed: %s", strerror(errno));
                    break;
                }
                drain_uevents(nl_fd);
                continue;
            }
        }

        char state[32];
        ssize_t count = TEMP_FAILURE_RETRY(pread(udc_fd, state, sizeof(state) - 1, 0));
        if (count <= 0) {
            int err = count < 0 ? errno : 0;
            close(udc_fd);
            udc_fd = -1;
            set_wake_lock(false, &held);
            if (err != ENODEV)
                sleep_ms(200);
            continue;
        }
        state[count] = '\0';

        /*
         * Keep the wake lock while the gadget is configured or in USB bus
         * suspend (host autosuspend): releasing it on "suspended" lets
         * SystemSuspend enter mem sleep and tear down dwc3/ADB. Release as
         * soon as the cable is detached ("not attached") or reset.
         */
        bool active = strcmp(state, "configured\n") == 0 ||
                      strcmp(state, "suspended\n") == 0;
        set_wake_lock(active, &held);

        /*
         * Poll only udc_fd while it is open so unrelated kernel uevents do
         * not wake this process. kernfs signals sysfs attribute removal with
         * POLLERR (and/or POLLHUP).
         */
        struct pollfd pfd = { .fd = udc_fd, .events = POLLPRI };
        if (TEMP_FAILURE_RETRY(poll(&pfd, 1, -1)) < 0) {
            ALOGE("poll failed: %s", strerror(errno));
            break;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            close(udc_fd);
            udc_fd = -1;
            set_wake_lock(false, &held);
        }
    }

    set_wake_lock(false, &held);
    if (udc_fd >= 0)
        close(udc_fd);
    close(nl_fd);
    return 1;
}

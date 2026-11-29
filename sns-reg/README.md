# Qualcomm Sensor Registry server on joan

The device tree builds this SNS_REG QMI server for the LG V30 H930DS / MSM8998,
LineageOS 24.0 (Android 17), mainline Linux 7.3. Updated 2026-11-29. It derives
from [msm8996-mainline/sns-reg](https://gitlab.com/msm8996-mainline/sns-reg),
but the Android integration here targets MSM8998's SLPI.

## Android integration

`Android.bp` builds `/vendor/bin/sns-reg` with libqrtr. `sns-reg.rc` starts
`vendor.sns-reg` as a core service under system:system before the SLPI requests
its registry. The current Android implementation in `main.c` reads:

- `/vendor/etc/sensors/sensor_def_common.conf`
- `/vendor/etc/sensors/sensor_def_variable.conf`

The device product supplies the joan global configuration at the variable
path. The old standalone `/etc/sns-reg.d/registry.conf` description does not
apply to this Android server. Without the required registry answers, SLPI's
Sensor Manager does not expose the expected IIO devices.

The complete path is SLPI/QRTR -> qcom-smgr IIO -> joan IIO sub-HAL -> AIDL
multihal -> Android SensorService. Six physical sensors register: pressure,
magnetic field, accelerometer, light, proximity and gyro. Accel/light/proximity
live events were observed in the current test session; registration alone is
not a sampling test for the other three.

A separate polling-thread constructor race in `../sensors/` previously aborted
the entire multihal with `Pure virtual function called!`; the fix delays thread
start until the sensor is fully constructed and stops it before teardown.
It is not an SNS_REG mapping error. The current observed boot has not repeated
that failure, but cold-start repetition and all-sensor tests remain open.

Build through the existing joan Android product and its retained out/cache;
inspect a dry run for the `sns-reg` target before compiling. See the main
[device README](../README.md) for firmware, power, reboot and SELinux limits.

## Upstream registry tools

The upstream SNS_REG project also provides generator/validator tools for
proprietary `sns.reg` registry formats and mapping QMI key groups. They are
not part of the Android `sns-reg` module here. This vendored subset has no
SConstruct, so the old `scons` / `scons tools` instructions do not apply to this
checkout. Use the upstream project when those standalone tools are needed;
the joan product directly supplies the two sensor_def files listed above.

# Joan DDR diagnostics

This work has not enabled 1804 MHz or fixed the reported transition failure.
The normal kernel ceiling remains 1555 MHz. The new kernel diagnostic parameter
is off by default and has only passed compiler syntax checks, not a real build
or device test. See the kernel's Documentation/admin-guide/joan-ddr-testing.rst.

## Capture requests on the existing kernel

Requires root ADB, AArch64 kprobes and tracefs. Run on the host:

```sh
python3 device/lge/joan/tools/ddr/capture-rpm.py \
    --serial YOUR_ADB_SERIAL --output /absolute/path/to/new-capture --seconds 30
```

The output directory must not already exist. The script snapshots the kernel,
battery, interconnect table and dmesg, records a private tracefs instance, and
removes only its own probes/instance. It never writes clock, regulator or
interconnect votes. Existing stability/Wi-Fi tracing remains untouched.
After a hang/disconnect, cleanup may be impossible; see metadata.json and
cleanup-stderr.txt. A kernel reboot removes the temporary probes/instance.

clock_req/clock_done show interconnect clock requests and returns.
rpm_req/rpm_done show the underlying SMD messages and returns, including
regulator traffic. Pair entries and returns by thread ID. MEM_CLK resource
0x326b6c63, ID 0, is BIMC; context 0 is active, context 1 is sleep. For bandwidth
payloads with bytes=8, value_lo contains only the low 32 bits. A zero return
acknowledges a request; it does not measure DDR frequency or memory integrity.

## Initial observations, 2026-12-01

The existing #43 boot left BIMC sync_state pending because early Venus probing
could not read firmware. The first 30-second passive trace had successful RPM
returns but no BIMC clock-change requests. A subsequent live Venus reprobe hung
the phone; no BIMC clock-change request was captured before the hang. This is
not evidence of an 1804-MHz failure. The phone was forcibly restarted and ADB
returned. Live Venus reprobe must not be used as a DDR test.

The boot configuration now blocks early Venus autoload and checks firmware
before the first explicit module load, rather than retrying a failed probe.
Separate the future high/high hold test from explicit downshift and active/sleep
asymmetry tests. Do not automatically lower a test request during log cleanup.

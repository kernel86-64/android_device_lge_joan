# Joan DDR diagnostics

The diagnostic kernel was built and installed as 7.3.0+ #44-k64 on
2026-12-01. The internal release stays 7.3.0+ for the installed modules; the
normal full-build defconfig still uses -k64 with matching rebuilt modules.
The ordinary DDR request ceiling remains 1555 MHz, test mode defaults to 0,0,
and no production 1804-MHz fix is claimed. Physical DDR frequency has not been
measured. See kernel-results-20261201.json and the kernel's
Documentation/admin-guide/joan-ddr-testing.rst.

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


## Diagnostic kernel results

Short and 60-second RAM-write tests completed with paired active/sleep
requests of 1804000 kHz, followed by acknowledged 1555000-kHz requests.
A separate test-only DTB disabled the unbound Venus device; all seven ICC
providers synchronized. The production DTS was unchanged. With graphics
stopped and temporary CPU policy maxima of 748800/979200 kHz, a 60-second
high-request hold returned to dynamic requests down to 312500 kHz without
hanging. These are RPM requests, not measured physical clock rates.

A 128-MiB known pattern was copied and checked with SHA-256 44 times at the
high request, without mismatches. Source and copy used 256 MiB in /dev tmpfs;
this is not a full physical-memory test. The temporary files were removed.

With graphics running, GPU hangs and a NULL-PC Oops occurred both before high
requests and during a later high hold, before its downshift. The latter case
failed and is recorded as such; it must not be reported as a successful GUI
stability test or a demonstrated DDR downshift failure.

After testing, CPU limits, test pair 0,0 and the standard DTB were restored;
Android booted with SurfaceFlinger and zygote running. The conservative
1555-MHz ceiling remains. GPU stability, actual DDR clock measurement and
active/sleep asymmetry testing remain open. No full Android build was run.

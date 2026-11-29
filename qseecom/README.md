# Joan TrustZone, RPMB and fingerprint integration

Canonical kernel-module sources live in `kmod/`: `qseecom_joan.ko` implements
`/dev/qseecom`, and `fpc1020_tee.ko` exposes sensor power/reset/IRQ sysfs at
`/sys/devices/virtual/input/lge_fingerprint`. Lineage external-module integration
builds both into the vendor module set. The separate developer /tmp or
`~/joan-7.3/qseecom_joan` working copy is not the product source.

## Stack and dependencies

- Kernel 7.3 exports `qcom_scm_qseecom_raw_call` for the QSEE protocol.
- `cma_heap.ko` and `ion_legacy.ko` supply the contiguous QSEECOM `BIT(27)` heap.
- In-tree `sg.ko` enables legacy UFS descriptor ioctl `0x5388` for the RPMB
  listener, using runtime PM around `ufshcd_query_descriptor_retry`.
- The vendor tree supplies unmodified qseecomd, QSEECom API and eight listener
  libraries plus legacy `gatekeeper.msm8998.so`/`fingerprint.msm8998.so`.
- Device AIDL wrappers expose hardware Gatekeeper V1 and fingerprint V5. The
  legacy fingerprint TA requires its user database under
  `/data/system/users/<uid>/fpdata`; do not move or delete that database.

The Android KeyMint service selected by the product is the AOSP reference
implementation. Legacy hardware Gatekeeper's use of the keymaster TA does not
mean that a hardware-backed Android KeyMint/attestation port is complete.

## Status and startup failure (2026-11-29)

The H930DS has successfully unlocked the existing PIN with ext4/FBE retained.
The later local test build starts all eight TZ listeners: RPMB, SSD, time, FS,
GPFS, QISL, SPL and GP_REQCANCEL. qseecomd has a main thread plus eight listener
threads. A registered service or listeners property alone is insufficient:
an earlier failed startup still advertised readiness and rejected a correct
PIN with Gatekeeper response status `-1000`. Restarting only qseecomd restored
unlock; security data was not reset.

The daemon drops to UID system before opening devices. Shell permission
changes can race ueventd node creation. A local fix adds ueventd ownership for
`/dev/qseecom` and the joan RPMB `/dev/sg1`, and waits for ION/QSEE/SG nodes before
starting qseecomd. Those changes are running in the local test build but are
not published in the pinned device code snapshot yet.

Fingerprint enrollment previously worked. The current handset reports hardware
unavailable after touch, with `FPC_ERROR_INPUT` and subsequent user-db load
errors. IRQ counts advance and all TZ listeners remain alive. A known
intermittent flex issue is suspected, not proven; IRQ activity cannot validate
SPI/image transfer. One HAL restart did not clear the observed fault. Do not
change templates, Gatekeeper or FBE data to diagnose it.

## Read-only diagnosis

Check qseecomd state, its task/fd list, listener registrations in dmesg,
`dumpsys fingerprint`, and FPC IRQ counts. No PIN needs to be sent over ADB.
Compare the error with the time of listener startup and credential unlock;
`HW_UNAVAILABLE` is a generic HAL error, not a physical self-test result.
Capture logs before restarting services so the initial failure is retained.
The current test phone boots without scratch/overlayfs; stale overrides are
not required by this stack.

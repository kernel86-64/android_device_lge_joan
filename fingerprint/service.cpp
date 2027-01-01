// SPDX-License-Identifier: Apache-2.0
//
// Hardware AIDL IFingerprint (V5) service wrapping LG/Qualcomm's TrustZone
// FPC1020 fingerprint.msm8998.so for LG V30 (joan).

#define LOG_TAG "android.hardware.biometrics.fingerprint-service.joan"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnSession.h>
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/properties.h>
#include <dlfcn.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <hardware/fingerprint.h>
#include <hardware/hardware.h>
#include <hardware/hw_auth_token.h>
#include <log/log.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace aidl::android::hardware::biometrics::fingerprint {

namespace {

constexpr const char* kFingerprintHalPath =
        "/vendor/lib64/hw/fingerprint.msm8998.so";
constexpr const char* kFpcHwResetPath =
        "/sys/devices/virtual/input/lge_fingerprint/hw_reset";
constexpr int kOpenMaxAttempts = 15;
constexpr int32_t kSensorId = 0;
constexpr int32_t kMaxEnrollmentsPerUser = 5;
constexpr uint32_t kEnrollTimeoutSec = 60;
constexpr int32_t kTimedLockoutThreshold = 5;
constexpr int32_t kPermanentLockoutThreshold = 20;
constexpr int64_t kTimedLockoutDurationMs = 30000;

int64_t now_monotonic_ms() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

bool wait_for_qseecomd() {
    char val[PROPERTY_VALUE_MAX] = {};
    for (int i = 0; i < 150; ++i) {
        property_get("vendor.sys.listeners.registered", val, "");
        if (strcmp(val, "true") == 0) {
            return true;
        }
        usleep(100000);
    }
    ALOGE("Timed out waiting for vendor.sys.listeners.registered=true");
    return false;
}

bool to_legacy_hat(
        const ::aidl::android::hardware::keymaster::HardwareAuthToken& in,
        hw_auth_token_t* out) {
    memset(out, 0, sizeof(*out));
    if (in.mac.size() != sizeof(out->hmac)) {
        return false;
    }
    out->version = HW_AUTH_TOKEN_VERSION;
    out->challenge = static_cast<uint64_t>(in.challenge);
    out->user_id = static_cast<uint64_t>(in.userId);
    out->authenticator_id = static_cast<uint64_t>(in.authenticatorId);
    out->authenticator_type =
            htobe32(static_cast<uint32_t>(in.authenticatorType));
    out->timestamp =
            htobe64(static_cast<uint64_t>(in.timestamp.milliSeconds));
    memcpy(out->hmac, in.mac.data(), sizeof(out->hmac));
    return true;
}

void to_aidl_hat(
        const hw_auth_token_t& in,
        ::aidl::android::hardware::keymaster::HardwareAuthToken* out) {
    out->challenge = static_cast<int64_t>(in.challenge);
    out->userId = static_cast<int64_t>(in.user_id);
    out->authenticatorId = static_cast<int64_t>(in.authenticator_id);
    out->authenticatorType = static_cast<
            ::aidl::android::hardware::keymaster::HardwareAuthenticatorType>(
            be32toh(in.authenticator_type));
    out->timestamp.milliSeconds =
            static_cast<int64_t>(be64toh(in.timestamp));
    out->mac.assign(in.hmac, in.hmac + sizeof(in.hmac));
}

std::pair<AcquiredInfo, int32_t> map_acquired(fingerprint_acquired_info_t info) {
    if (info >= FINGERPRINT_ACQUIRED_VENDOR_BASE) {
        return {AcquiredInfo::VENDOR,
                static_cast<int32_t>(info - FINGERPRINT_ACQUIRED_VENDOR_BASE)};
    }
    switch (info) {
        case FINGERPRINT_ACQUIRED_GOOD:
            return {AcquiredInfo::GOOD, 0};
        case FINGERPRINT_ACQUIRED_PARTIAL:
            return {AcquiredInfo::PARTIAL, 0};
        case FINGERPRINT_ACQUIRED_INSUFFICIENT:
            return {AcquiredInfo::INSUFFICIENT, 0};
        case FINGERPRINT_ACQUIRED_IMAGER_DIRTY:
            return {AcquiredInfo::SENSOR_DIRTY, 0};
        case FINGERPRINT_ACQUIRED_TOO_SLOW:
            return {AcquiredInfo::TOO_SLOW, 0};
        case FINGERPRINT_ACQUIRED_TOO_FAST:
            return {AcquiredInfo::TOO_FAST, 0};
        case FINGERPRINT_ACQUIRED_DETECTED:
            return {AcquiredInfo::START, 0};
        default:
            return {AcquiredInfo::UNKNOWN, 0};
    }
}

std::pair<Error, int32_t> map_error(fingerprint_error_t err) {
    if (err >= FINGERPRINT_ERROR_VENDOR_BASE) {
        return {Error::VENDOR,
                static_cast<int32_t>(err - FINGERPRINT_ERROR_VENDOR_BASE)};
    }
    switch (err) {
        case FINGERPRINT_ERROR_HW_UNAVAILABLE:
            return {Error::HW_UNAVAILABLE, 0};
        case FINGERPRINT_ERROR_UNABLE_TO_PROCESS:
            return {Error::UNABLE_TO_PROCESS, 0};
        case FINGERPRINT_ERROR_TIMEOUT:
            return {Error::TIMEOUT, 0};
        case FINGERPRINT_ERROR_NO_SPACE:
            return {Error::NO_SPACE, 0};
        case FINGERPRINT_ERROR_CANCELED:
            return {Error::CANCELED, 0};
        case FINGERPRINT_ERROR_UNABLE_TO_REMOVE:
            return {Error::UNABLE_TO_REMOVE, 0};
        default:
            return {Error::UNKNOWN, 0};
    }
}

struct UserLockoutState {
    int32_t failed_attempts = 0;
    int64_t lockout_until_ms = 0;
    bool permanent_lockout = false;
};

std::mutex g_lockout_mutex;
std::unordered_map<int32_t, UserLockoutState> g_user_lockout;

class JoanSession;

std::mutex g_active_session_lock;
std::weak_ptr<JoanSession> g_active_session;

class JoanCancellationSignal : public common::BnCancellationSignal {
 public:
    JoanCancellationSignal(std::weak_ptr<JoanSession> session, uint64_t op_token)
        : session_(std::move(session)), op_token_(op_token) {}

    ::ndk::ScopedAStatus cancel() override;

 private:
    std::weak_ptr<JoanSession> session_;
    uint64_t op_token_;
};

class JoanSession : public BnSession {
 public:
    JoanSession(int32_t sensor_id, int32_t user_id,
                std::shared_ptr<ISessionCallback> cb,
                fingerprint_device_t* dev)
        : sensor_id_(sensor_id),
          user_id_(user_id),
          cb_(std::move(cb)),
          dev_(dev) {
        cmd_thread_ = std::thread([this]() { cmdLoop(); });
        // Legacy fpctzapp TA strictly validates the path prefix
        // "/data/system/users/" and suffix "/fpdata/user.db[.bak]".
        // At boot, /data/vendor_de/0/fpdata (fingerprint_vendor_data_file)
        // is bind-mounted here so hal_fingerprint_default works in Enforcing.
        store_path_ =
                "/data/system/users/" + std::to_string(user_id_) + "/fpdata";
        mkdir(store_path_.c_str(), 0700);
        refreshActiveGroup(/*log_ok=*/true);
    }

    ~JoanSession() override {
        if (death_recipient_) {
            AIBinder_DeathRecipient_delete(death_recipient_);
            death_recipient_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(cmd_lock_);
            cmd_stop_ = true;
        }
        cmd_cv_.notify_all();
        if (cmd_thread_.joinable()) {
            cmd_thread_.join();
        }
    }

    struct DeathCookie {
        std::weak_ptr<JoanSession> session;
    };

    static void onBinderDied(void* cookie) {
        auto* dc = static_cast<DeathCookie*>(cookie);
        if (!dc) {
            return;
        }
        if (auto self = dc->session.lock()) {
            ALOGW("ISessionCallback binder died; closing fingerprint session");
            self->closeInternal(/*notify_client=*/false);
        }
    }

    static void onBinderUnlinked(void* cookie) {
        delete static_cast<DeathCookie*>(cookie);
    }

    bool isClosed() const {
        std::lock_guard<std::mutex> lk(lock_);
        return closed_;
    }

    void cancelOperation(uint64_t op_token) {
        {
            std::lock_guard<std::mutex> lk(lock_);
            if (closed_ || !cancellable_op_active_ ||
                active_op_token_ != op_token) {
                return;
            }
            cancellable_op_active_ = false;
            suppress_cancel_error_ = false;
        }
        if (dev_ && dev_->cancel) {
            int rc = dev_->cancel(dev_);
            if (rc != 0) {
                ALOGW("legacy cancel() returned %d", rc);
            }
        }
    }

    void handleNotify(const fingerprint_msg_t* msg) {
        if (!msg) {
            return;
        }
        std::shared_ptr<ISessionCallback> cb;
        {
            std::lock_guard<std::mutex> lk(lock_);
            if (closed_) {
                return;
            }
            cb = cb_;
        }
        if (!cb) {
            return;
        }

        switch (msg->type) {
            case FINGERPRINT_ERROR: {
                if (msg->data.error == FINGERPRINT_ERROR_CANCELED) {
                    std::lock_guard<std::mutex> lk(lock_);
                    cancellable_op_active_ = false;
                    if (suppress_cancel_error_) {
                        suppress_cancel_error_ = false;
                        return;
                    }
                } else {
                    std::lock_guard<std::mutex> lk(lock_);
                    cancellable_op_active_ = false;
                }
                if (msg->data.error == FINGERPRINT_ERROR_LOCKOUT) {
                    {
                        std::lock_guard<std::mutex> lk(g_lockout_mutex);
                        g_user_lockout[user_id_].lockout_until_ms =
                                now_monotonic_ms() + kTimedLockoutDurationMs;
                    }
                    cb->onLockoutTimed(kTimedLockoutDurationMs);
                    break;
                }
                auto [err, vendor] = map_error(msg->data.error);
                cb->onError(err, vendor);
                break;
            }
            case FINGERPRINT_ACQUIRED: {
                auto [info, vendor] =
                        map_acquired(msg->data.acquired.acquired_info);
                cb->onAcquired(info, vendor);
                break;
            }
            case FINGERPRINT_TEMPLATE_ENROLLING: {
                int32_t fid = static_cast<int32_t>(msg->data.enroll.finger.fid);
                int32_t remaining =
                        static_cast<int32_t>(msg->data.enroll.samples_remaining);
                {
                    std::lock_guard<std::mutex> lk(lock_);
                    if (fid != 0) {
                        known_enrolled_fids_.insert(fid);
                    }
                    if (remaining == 0) {
                        has_known_enrollments_ = true;
                        cancellable_op_active_ = false;
                    }
                }
                if (remaining == 0) {
                    // fpc_enroll notifies remaining==0 before updating [ctx+0xb0]
                    // via fpc_tee_get_template_db_id. Join fpc_worker and sync
                    // active group off-thread before notifying system_server so
                    // immediate getAuthenticatorId() gets the fresh TZ DB ID.
                    enqueueCmd([this, cb, fid]() {
                        if (isClosed()) {
                            return;
                        }
                        refreshActiveGroup(/*log_ok=*/false);
                        if (!isClosed()) {
                            cb->onEnrollmentProgress(fid, 0);
                        }
                    });
                } else {
                    cb->onEnrollmentProgress(fid, remaining);
                }
                break;
            }
            case FINGERPRINT_AUTHENTICATED: {
                uint32_t fid = msg->data.authenticated.finger.fid;
                if (fid != 0) {
                    {
                        std::lock_guard<std::mutex> lk(lock_);
                        cancellable_op_active_ = false;
                    }
                    {
                        std::lock_guard<std::mutex> lk(g_lockout_mutex);
                        auto& st = g_user_lockout[user_id_];
                        st.failed_attempts = 0;
                        st.lockout_until_ms = 0;
                    }
                    ::aidl::android::hardware::keymaster::HardwareAuthToken hat;
                    to_aidl_hat(msg->data.authenticated.hat, &hat);
                    cb->onAuthenticationSucceeded(static_cast<int32_t>(fid),
                                                  hat);
                } else {
                    bool permanent = false;
                    bool timed = false;
                    {
                        std::lock_guard<std::mutex> lk(g_lockout_mutex);
                        auto& st = g_user_lockout[user_id_];
                        st.failed_attempts++;
                        if (st.failed_attempts >= kPermanentLockoutThreshold) {
                            st.permanent_lockout = true;
                            permanent = true;
                        } else if (st.failed_attempts %
                                           kTimedLockoutThreshold ==
                                   0) {
                            st.lockout_until_ms = now_monotonic_ms() +
                                                  kTimedLockoutDurationMs;
                            timed = true;
                        }
                    }
                    uint64_t lockout_op_token = 0;
                    if (permanent || timed) {
                        std::lock_guard<std::mutex> lk(lock_);
                        lockout_op_token = active_op_token_;
                        cancellable_op_active_ = false;
                        suppress_cancel_error_ = true;
                    }
                    cb->onAuthenticationFailed();
                    if (permanent || timed) {
                        if (permanent) {
                            cb->onLockoutPermanent();
                        } else {
                            cb->onLockoutTimed(kTimedLockoutDurationMs);
                        }
                        // Never call dev_->cancel() on fpc_worker (self-join
                        // deadlock in fpc_worker_join_task); dispatch off-thread.
                        enqueueCmd([this, lockout_op_token]() {
                            {
                                std::lock_guard<std::mutex> lk(lock_);
                                if (closed_ ||
                                    active_op_token_ != lockout_op_token) {
                                    return;
                                }
                            }
                            if (dev_ && dev_->cancel) {
                                dev_->cancel(dev_);
                            }
                        });
                    }
                }
                break;
            }
            case FINGERPRINT_TEMPLATE_ENUMERATING: {
                std::vector<int32_t> done_ids;
                bool done = false;
                {
                    std::lock_guard<std::mutex> lk(lock_);
                    if (msg->data.enumerated.finger.fid != 0) {
                        enumerated_ids_.push_back(static_cast<int32_t>(
                                msg->data.enumerated.finger.fid));
                    }
                    if (msg->data.enumerated.remaining_templates == 0) {
                        done_ids.swap(enumerated_ids_);
                        known_enrolled_fids_.clear();
                        for (int32_t id : done_ids) {
                            known_enrolled_fids_.insert(id);
                        }
                        has_known_enrollments_ = true;
                        done = true;
                    }
                }
                if (done) {
                    cb->onEnrollmentsEnumerated(done_ids);
                }
                break;
            }
            case FINGERPRINT_TEMPLATE_REMOVED: {
                int32_t next_fid = -1;
                std::vector<int32_t> done_removed;
                bool done = false;
                {
                    std::lock_guard<std::mutex> lk(lock_);
                    if (msg->data.removed.finger.fid != 0) {
                        int32_t rfid = static_cast<int32_t>(
                                msg->data.removed.finger.fid);
                        removed_ids_.push_back(rfid);
                        known_enrolled_fids_.erase(rfid);
                    }
                    if (msg->data.removed.remaining_templates == 0) {
                        if (!pending_remove_ids_.empty()) {
                            next_fid = pending_remove_ids_.front();
                            pending_remove_ids_.pop_front();
                        } else {
                            done_removed.swap(removed_ids_);
                            done = true;
                        }
                    }
                }
                if (next_fid >= 0) {
                    // Dispatch next remove off fpc_worker to avoid self-join deadlock.
                    enqueueCmd([this, cb, next_fid]() {
                        if (isClosed() || !dev_ || !dev_->remove) {
                            return;
                        }
                        int rc = dev_->remove(dev_,
                                              static_cast<uint32_t>(user_id_),
                                              static_cast<uint32_t>(next_fid));
                        if (rc != 0) {
                            ALOGE("remove(%d) failed: %d", next_fid, rc);
                            if (!isClosed()) {
                                cb->onError(Error::UNABLE_TO_REMOVE, 0);
                            }
                        }
                    });
                } else if (done) {
                    enqueueCmd([this, cb, removed = std::move(done_removed)]() {
                        if (isClosed()) {
                            return;
                        }
                        refreshActiveGroup(/*log_ok=*/false);
                        if (!isClosed()) {
                            cb->onEnrollmentsRemoved(removed);
                        }
                    });
                }
                break;
            }
            default:
                ALOGW("Unhandled legacy fingerprint msg type=%d", msg->type);
                break;
        }
    }

    ::ndk::ScopedAStatus generateChallenge() override {
        if (!dev_ || !dev_->pre_enroll) {
            cb_->onError(Error::HW_UNAVAILABLE, 0);
            return ::ndk::ScopedAStatus::ok();
        }
        uint64_t challenge = dev_->pre_enroll(dev_);
        ALOGI("generateChallenge -> %llu",
              static_cast<unsigned long long>(challenge));
        cb_->onChallengeGenerated(static_cast<int64_t>(challenge));
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus revokeChallenge(int64_t challenge) override {
        if (dev_ && dev_->post_enroll) {
            int rc = dev_->post_enroll(dev_);
            if (rc != 0) {
                ALOGW("post_enroll() returned %d", rc);
            }
        }
        cb_->onChallengeRevoked(challenge);
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus enroll(
            const ::aidl::android::hardware::keymaster::HardwareAuthToken& hat,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        uint64_t token = nextOpToken(/*arm_cancel=*/false);
        *out = ::ndk::SharedRefBase::make<JoanCancellationSignal>(
                weak_self_, token);
        if (!dev_ || !dev_->enroll) {
            cb_->onError(Error::HW_UNAVAILABLE, 0);
            return ::ndk::ScopedAStatus::ok();
        }
        hw_auth_token_t legacy_hat;
        if (!to_legacy_hat(hat, &legacy_hat)) {
            ALOGE("enroll rejected: invalid HAT mac size %zu", hat.mac.size());
            cb_->onError(Error::UNABLE_TO_PROCESS, 0);
            return ::ndk::ScopedAStatus::ok();
        }
        armOpToken(token);
        int rc = dev_->enroll(dev_, &legacy_hat,
                              static_cast<uint32_t>(user_id_),
                              kEnrollTimeoutSec);
        if (rc != 0) {
            disarmOpToken(token);
            ALOGE("legacy enroll() failed: %d", rc);
            cb_->onError(Error::UNABLE_TO_PROCESS, 0);
        }
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus authenticate(
            int64_t operationId,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        uint64_t token = nextOpToken(/*arm_cancel=*/false);
        *out = ::ndk::SharedRefBase::make<JoanCancellationSignal>(
                weak_self_, token);
        if (!dev_ || !dev_->authenticate) {
            cb_->onError(Error::HW_UNAVAILABLE, 0);
            return ::ndk::ScopedAStatus::ok();
        }
        bool lockout_permanent = false;
        int64_t lockout_remaining_ms = 0;
        {
            std::lock_guard<std::mutex> lk(g_lockout_mutex);
            const auto& st = g_user_lockout[user_id_];
            if (st.permanent_lockout) {
                lockout_permanent = true;
            } else {
                int64_t now = now_monotonic_ms();
                if (st.lockout_until_ms > now) {
                    lockout_remaining_ms = st.lockout_until_ms - now;
                }
            }
        }
        if (lockout_permanent) {
            cb_->onLockoutPermanent();
            return ::ndk::ScopedAStatus::ok();
        }
        if (lockout_remaining_ms > 0) {
            cb_->onLockoutTimed(lockout_remaining_ms);
            return ::ndk::ScopedAStatus::ok();
        }
        armOpToken(token);
        int rc = dev_->authenticate(dev_, static_cast<uint64_t>(operationId),
                                    static_cast<uint32_t>(user_id_));
        if (rc != 0) {
            disarmOpToken(token);
            ALOGE("legacy authenticate() failed: %d", rc);
            cb_->onError(Error::UNABLE_TO_PROCESS, 0);
        }
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus detectInteraction(
            std::shared_ptr<common::ICancellationSignal>* out) override {
        uint64_t token = nextOpToken(/*arm_cancel=*/false);
        *out = ::ndk::SharedRefBase::make<JoanCancellationSignal>(
                weak_self_, token);
        cb_->onError(Error::UNABLE_TO_PROCESS, 0);
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus enumerateEnrollments() override {
        if (!dev_ || !dev_->enumerate) {
            cb_->onEnrollmentsEnumerated({});
            return ::ndk::ScopedAStatus::ok();
        }
        {
            std::lock_guard<std::mutex> lk(lock_);
            enumerated_ids_.clear();
        }
        int rc = dev_->enumerate(dev_);
        if (rc != 0) {
            ALOGE("legacy enumerate() failed: %d", rc);
            cb_->onError(Error::UNABLE_TO_PROCESS, 0);
        }
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus removeEnrollments(
            const std::vector<int32_t>& enrollmentIds) override {
        if (enrollmentIds.empty()) {
            cb_->onEnrollmentsRemoved({});
            return ::ndk::ScopedAStatus::ok();
        }
        if (!dev_ || !dev_->remove) {
            cb_->onError(Error::UNABLE_TO_REMOVE, 0);
            return ::ndk::ScopedAStatus::ok();
        }
        int32_t first_fid = 0;
        {
            std::lock_guard<std::mutex> lk(lock_);
            removed_ids_.clear();
            pending_remove_ids_.clear();
            first_fid = enrollmentIds[0];
            for (size_t i = 1; i < enrollmentIds.size(); ++i) {
                pending_remove_ids_.push_back(enrollmentIds[i]);
            }
        }
        int rc = dev_->remove(dev_, static_cast<uint32_t>(user_id_),
                              static_cast<uint32_t>(first_fid));
        if (rc != 0) {
            ALOGE("legacy remove(%d) failed: %d", first_fid, rc);
            cb_->onError(Error::UNABLE_TO_REMOVE, 0);
        }
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus getAuthenticatorId() override {
        uint64_t id = queryAuthenticatorId(/*force_refresh=*/false);
        cb_->onAuthenticatorIdRetrieved(static_cast<int64_t>(id));
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus invalidateAuthenticatorId() override {
        uint64_t id = queryAuthenticatorId(/*force_refresh=*/true);
        cb_->onAuthenticatorIdInvalidated(static_cast<int64_t>(id));
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus resetLockout(
            const ::aidl::android::hardware::keymaster::HardwareAuthToken&
                    hat) override {
        if (hat.mac.size() != sizeof(hw_auth_token_t::hmac)) {
            ALOGE("resetLockout rejected: invalid HAT mac size %zu",
                  hat.mac.size());
            cb_->onError(Error::UNABLE_TO_PROCESS, 0);
            return ::ndk::ScopedAStatus::ok();
        }
        {
            std::lock_guard<std::mutex> lk(g_lockout_mutex);
            g_user_lockout[user_id_] = {};
        }
        cb_->onLockoutCleared();
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus close() override {
        closeInternal(/*notify_client=*/true);
        return ::ndk::ScopedAStatus::ok();
    }

    void setWeakSelf(std::weak_ptr<JoanSession> self) {
        {
            std::lock_guard<std::mutex> lk(lock_);
            weak_self_ = self;
        }
        if (cb_ && cb_->asBinder().get()) {
            death_recipient_ =
                    AIBinder_DeathRecipient_new(&JoanSession::onBinderDied);
            if (death_recipient_) {
                AIBinder_DeathRecipient_setOnUnlinked(
                        death_recipient_, &JoanSession::onBinderUnlinked);
                auto* cookie = new DeathCookie{std::move(self)};
                binder_status_t st = AIBinder_linkToDeath(
                        cb_->asBinder().get(), death_recipient_, cookie);
                if (st != STATUS_OK) {
                    ALOGW("AIBinder_linkToDeath failed: %d", st);
                    // Per binder_ibinder.h, onBinderUnlinked deletes cookie
                    // even when AIBinder_linkToDeath fails.
                }
            }
        }
    }

    ::ndk::ScopedAStatus onPointerDown(int32_t, int32_t, int32_t, float,
                                       float) override {
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus onPointerUp(int32_t) override {
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus onUiReady() override {
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus authenticateWithContext(
            int64_t operationId, const common::OperationContext&,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        return authenticate(operationId, out);
    }

    ::ndk::ScopedAStatus enrollWithContext(
            const ::aidl::android::hardware::keymaster::HardwareAuthToken& hat,
            const common::OperationContext&,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        return enroll(hat, out);
    }

    ::ndk::ScopedAStatus detectInteractionWithContext(
            const common::OperationContext&,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        return detectInteraction(out);
    }

    ::ndk::ScopedAStatus onPointerDownWithContext(
            const PointerContext&) override {
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus onPointerUpWithContext(
            const PointerContext&) override {
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus onContextChanged(
            const common::OperationContext&) override {
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus onPointerCancelWithContext(
            const PointerContext&) override {
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus setIgnoreDisplayTouches(bool) override {
        return ::ndk::ScopedAStatus::ok();
    }

 private:
    void refreshActiveGroup(bool log_ok) {
        if (dev_ && dev_->set_active_group && !store_path_.empty()) {
            int rc = dev_->set_active_group(
                    dev_, static_cast<uint32_t>(user_id_), store_path_.c_str());
            if (rc != 0) {
                ALOGE("set_active_group(%d, %s) failed: %d", user_id_,
                      store_path_.c_str(), rc);
            } else if (log_ok) {
                ALOGI("set_active_group(%d, %s) ok", user_id_,
                      store_path_.c_str());
            }
        }
    }

    uint64_t queryAuthenticatorId(bool force_refresh) {
        bool zero_templates = false;
        {
            std::lock_guard<std::mutex> lk(lock_);
            if (has_known_enrollments_ && known_enrolled_fids_.empty()) {
                zero_templates = true;
            }
        }
        if (zero_templates) {
            return 0;
        }
        if (force_refresh) {
            refreshActiveGroup(/*log_ok=*/false);
        }
        if (dev_ && dev_->get_authenticator_id) {
            return dev_->get_authenticator_id(dev_);
        }
        return 0;
    }

    uint64_t nextOpToken(bool arm_cancel) {
        std::lock_guard<std::mutex> lk(lock_);
        uint64_t token = ++op_counter_;
        active_op_token_ = token;
        cancellable_op_active_ = arm_cancel;
        if (arm_cancel) {
            suppress_cancel_error_ = false;
        }
        return token;
    }

    void armOpToken(uint64_t token) {
        std::lock_guard<std::mutex> lk(lock_);
        if (!closed_ && active_op_token_ == token) {
            cancellable_op_active_ = true;
            suppress_cancel_error_ = false;
        }
    }

    void disarmOpToken(uint64_t token) {
        std::lock_guard<std::mutex> lk(lock_);
        if (active_op_token_ == token) {
            cancellable_op_active_ = false;
        }
    }

    void closeInternal(bool notify_client) {
        std::shared_ptr<ISessionCallback> cb;
        bool need_cancel = false;
        {
            std::lock_guard<std::mutex> lk(lock_);
            if (closed_) {
                return;
            }
            closed_ = true;
            need_cancel = cancellable_op_active_;
            cancellable_op_active_ = false;
            suppress_cancel_error_ = true;
            cb = cb_;
        }
        if (need_cancel && dev_ && dev_->cancel) {
            dev_->cancel(dev_);
        }
        if (notify_client && cb) {
            cb->onSessionClosed();
        }
    }

    void enqueueCmd(std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lk(cmd_lock_);
            if (cmd_stop_) {
                return;
            }
            cmd_queue_.push_back(std::move(fn));
        }
        cmd_cv_.notify_one();
    }

    void cmdLoop() {
        while (true) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lk(cmd_lock_);
                cmd_cv_.wait(lk, [&]() {
                    return cmd_stop_ || !cmd_queue_.empty();
                });
                if (cmd_stop_ && cmd_queue_.empty()) {
                    return;
                }
                fn = std::move(cmd_queue_.front());
                cmd_queue_.pop_front();
            }
            if (fn) {
                fn();
            }
        }
    }

    int32_t sensor_id_;
    int32_t user_id_;
    std::shared_ptr<ISessionCallback> cb_;
    fingerprint_device_t* dev_;
    std::string store_path_;
    std::weak_ptr<JoanSession> weak_self_;
    AIBinder_DeathRecipient* death_recipient_ = nullptr;

    mutable std::mutex lock_;
    bool closed_ = false;
    bool cancellable_op_active_ = false;
    bool suppress_cancel_error_ = false;
    uint64_t op_counter_ = 0;
    uint64_t active_op_token_ = 0;
    bool has_known_enrollments_ = false;
    std::unordered_set<int32_t> known_enrolled_fids_;
    std::vector<int32_t> enumerated_ids_;
    std::vector<int32_t> removed_ids_;
    std::deque<int32_t> pending_remove_ids_;

    std::mutex cmd_lock_;
    std::condition_variable cmd_cv_;
    std::deque<std::function<void()>> cmd_queue_;
    bool cmd_stop_ = false;
    std::thread cmd_thread_;
};

::ndk::ScopedAStatus JoanCancellationSignal::cancel() {
    if (auto session = session_.lock()) {
        session->cancelOperation(op_token_);
    }
    return ::ndk::ScopedAStatus::ok();
}

void legacy_notify_cb(const fingerprint_msg_t* msg) {
    std::shared_ptr<JoanSession> session;
    {
        std::lock_guard<std::mutex> lk(g_active_session_lock);
        session = g_active_session.lock();
    }
    if (session) {
        session->handleNotify(msg);
    }
}

class JoanFingerprint : public BnFingerprint {
 public:
    JoanFingerprint() = default;
    ~JoanFingerprint() override {
        if (dev_) {
            dev_->common.close(&dev_->common);
            dev_ = nullptr;
        }
        if (dso_) {
            dlclose(dso_);
            dso_ = nullptr;
        }
    }

    bool init() {
        if (!wait_for_qseecomd()) {
            return false;
        }
        dso_ = dlopen(kFingerprintHalPath, RTLD_NOW);
        if (!dso_) {
            ALOGE("dlopen(%s) failed: %s", kFingerprintHalPath, dlerror());
            return false;
        }
        auto* mod = reinterpret_cast<hw_module_t*>(
                dlsym(dso_, HAL_MODULE_INFO_SYM_AS_STR));
        if (!mod || !mod->methods || !mod->methods->open) {
            ALOGE("HAL_MODULE_INFO_SYM missing in %s", kFingerprintHalPath);
            return false;
        }
        hw_device_t* hw = nullptr;
        int rc = -1;
        for (int attempt = 1; attempt <= kOpenMaxAttempts; ++attempt) {
            hw = nullptr;
            rc = mod->methods->open(mod, FINGERPRINT_HARDWARE_MODULE_ID, &hw);
            if (rc == 0 && hw) {
                break;
            }
            ALOGW("fingerprint open() attempt %d/%d failed: %d", attempt,
                  kOpenMaxAttempts, rc);
            if (attempt < kOpenMaxAttempts) {
                int fd = open(kFpcHwResetPath, O_WRONLY | O_CLOEXEC);
                if (fd >= 0) {
                    static constexpr char kResetCmd[] = "reset";
                    (void)write(fd, kResetCmd, sizeof(kResetCmd) - 1);
                    close(fd);
                }
                useconds_t delay_us =
                        static_cast<useconds_t>(std::min(attempt * 500, 2000)) *
                        1000U;
                usleep(delay_us);
            }
        }
        if (rc != 0 || !hw) {
            ALOGE("fingerprint open() failed after %d attempts: %d",
                  kOpenMaxAttempts, rc);
            return false;
        }
        dev_ = reinterpret_cast<fingerprint_device_t*>(hw);
        rc = dev_->set_notify(dev_, legacy_notify_cb);
        if (rc != 0) {
            ALOGE("fingerprint set_notify() failed: %d", rc);
            return false;
        }
        ALOGI("Hardware TrustZone FPC1020 Fingerprint HAL ready");
        return true;
    }

    ::ndk::ScopedAStatus getSensorProps(
            std::vector<SensorProps>* out) override {
        common::CommonProps common_props;
        common_props.sensorId = kSensorId;
        common_props.sensorStrength = common::SensorStrength::STRONG;
        common_props.maxEnrollmentsPerUser = kMaxEnrollmentsPerUser;
        common_props.componentInfo = {
                {"fingerprintSensor", "fpc/fpc1020", "1.0", "", ""},
                {"matchingAlgorithm", "", "", "", "fpc/tz"},
        };

        SensorLocation loc;
        loc.display = "";

        SensorProps props;
        props.commonProps = std::move(common_props);
        props.sensorType = FingerprintSensorType::REAR;
        props.sensorLocations = {loc};
        props.supportsNavigationGestures = false;
        props.supportsDetectInteraction = false;
        props.halHandlesDisplayTouches = false;
        props.halControlsIllumination = false;

        *out = {std::move(props)};
        return ::ndk::ScopedAStatus::ok();
    }

    ::ndk::ScopedAStatus createSession(
            int32_t sensorId, int32_t userId,
            const std::shared_ptr<ISessionCallback>& cb,
            std::shared_ptr<ISession>* out) override {
        if (!cb) {
            return ::ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        std::shared_ptr<JoanSession> old_session;
        {
            std::lock_guard<std::mutex> lk(g_active_session_lock);
            old_session = std::move(session_);
            g_active_session.reset();
        }
        if (old_session && !old_session->isClosed()) {
            old_session->close();
        }
        auto session = ::ndk::SharedRefBase::make<JoanSession>(sensorId, userId,
                                                               cb, dev_);
        session->setWeakSelf(session);
        {
            std::lock_guard<std::mutex> lk(g_active_session_lock);
            session_ = session;
            g_active_session = session;
        }
        *out = session;
        ALOGI("createSession(sensorId=%d, userId=%d) ok", sensorId, userId);
        return ::ndk::ScopedAStatus::ok();
    }

 private:
    void* dso_ = nullptr;
    fingerprint_device_t* dev_ = nullptr;
    std::shared_ptr<JoanSession> session_;
};

}  // namespace
}  // namespace aidl::android::hardware::biometrics::fingerprint

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto svc = ::ndk::SharedRefBase::make<
            aidl::android::hardware::biometrics::fingerprint::JoanFingerprint>();
    if (!svc->init()) {
        ALOGE("Failed to initialize JoanFingerprint");
        return 1;
    }
    const std::string instance =
            std::string(aidl::android::hardware::biometrics::fingerprint::
                                IFingerprint::descriptor) +
            "/default";
    binder_status_t st =
            AServiceManager_addService(svc->asBinder().get(), instance.c_str());
    if (st != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", instance.c_str(), st);
        return 1;
    }
    ALOGI("Registered %s", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}

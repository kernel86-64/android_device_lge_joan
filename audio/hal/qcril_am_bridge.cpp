/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Minimal hwbinder client/callback bridge for Qualcomm's legacy
 * vendor.qti.hardware.radio.am@1.0::IQcRilAudio service.
 */

#define LOG_TAG "qcril_am_bridge"

#include "qcril_am_bridge.h"

#include <array>
#include <cerrno>
#include <map>
#include <mutex>
#include <string>

#include <android/hidl/base/1.0/BnHwBase.h>
#include <android/hidl/base/1.0/IBase.h>
#include <android/hidl/manager/1.0/IServiceManager.h>
#include <android/hidl/manager/1.0/IServiceNotification.h>
#include <android/hidl/manager/1.1/IServiceManager.h>
#include <hidl/HidlBinderSupport.h>
#include <hidl/HidlSupport.h>
#include <hidl/ServiceManagement.h>
#include <hidl/Status.h>
#include <hwbinder/IBinder.h>
#include <hwbinder/Parcel.h>
#include <hwbinder/ProcessState.h>
#include <log/log.h>

namespace {

using ::android::BAD_TYPE;
using ::android::BAD_VALUE;
using ::android::OK;
using ::android::sp;
using ::android::status_t;
using ::android::wp;
using ::android::hardware::hidl_array;
using ::android::hardware::hidl_string;
using ::android::hardware::hidl_vec;
using ::android::hardware::IBinder;
using ::android::hardware::Parcel;
using ::android::hardware::ProcessState;
using ::android::hardware::Return;
using ::android::hardware::Status;
using ::android::hardware::Void;
using ::android::hidl::base::V1_0::BnHwBase;
using ::android::hidl::base::V1_0::IBase;
using ::android::hidl::manager::V1_0::IServiceManager;
using ::android::hidl::manager::V1_0::IServiceNotification;

constexpr char kQcRilAudioDesc[] = "vendor.qti.hardware.radio.am@1.0::IQcRilAudio";
constexpr char kQcRilAudioCbDesc[] = "vendor.qti.hardware.radio.am@1.0::IQcRilAudioCallback";

constexpr uint32_t kTxQcRilAudioSetCallback = 1;
constexpr uint32_t kTxQcRilAudioSetError = 2;
constexpr int32_t kAudioStatusOk = 0;
constexpr uint32_t kTxQcRilAudioCbGetParameters = 1;
constexpr uint32_t kTxQcRilAudioCbSetParameters = 2;

/* Exact HIDL hashes extracted from vendor.qti.hardware.radio.am@1.0.so. */
constexpr std::array<uint8_t, 32> kQcRilAudioCbHash = {
    168, 233, 147, 48, 56, 170, 118, 91, 141, 87, 136, 192, 30, 141, 94, 199,
    172, 25, 99, 170, 30, 75, 28, 215, 86, 25, 20, 247, 212, 160, 150, 143,
};
constexpr std::array<uint8_t, 32> kIBaseHash = {
    236, 127, 215, 158, 208, 45, 250, 133, 188, 73, 148, 38, 173, 174, 62, 190,
    35, 239, 5, 36, 243, 205, 105, 87, 19, 147, 36, 184, 59, 24, 202, 76,
};

class QcRilAudioCallbackBase : public IBase {
public:
    Return<void> interfaceChain(interfaceChain_cb _hidl_cb) override {
        hidl_vec<hidl_string> chain(2);
        chain[0] = kQcRilAudioCbDesc;
        chain[1] = IBase::descriptor;
        _hidl_cb(chain);
        return Void();
    }

    Return<void> interfaceDescriptor(interfaceDescriptor_cb _hidl_cb) override {
        _hidl_cb(kQcRilAudioCbDesc);
        return Void();
    }

    Return<void> getHashChain(getHashChain_cb _hidl_cb) override {
        hidl_vec<hidl_array<uint8_t, 32>> chain(2);
        chain[0] = kQcRilAudioCbHash.data();
        chain[1] = kIBaseHash.data();
        _hidl_cb(chain);
        return Void();
    }
};

class BnQcRilAudioCallback : public BnHwBase {
public:
    BnQcRilAudioCallback(const sp<IBase> &impl,
                         void *ctx,
                         qcril_am_set_params_fn set_cb,
                         qcril_am_get_params_fn get_cb)
        : BnHwBase(impl, "vendor.qti.hardware.radio.am@1.0", "IQcRilAudioCallback"),
          mCtx(ctx),
          mSetCb(set_cb),
          mGetCb(get_cb) {}

    void detach() {
        std::lock_guard<std::mutex> lock(mLock);
        mCtx = nullptr;
        mSetCb = nullptr;
        mGetCb = nullptr;
    }

    void notifySlotReset(const std::string &slotName) {
        const char *kv = (slotName == "slot2")
                             ? "vsid=0x11DC5000;call_state=1"
                             : "vsid=0x11C05000;call_state=1";
        std::lock_guard<std::mutex> lock(mLock);
        if (mSetCb != nullptr) {
            mSetCb(mCtx, kv);
        }
    }

    status_t onTransact(uint32_t code,
                        const Parcel &data,
                        Parcel *reply,
                        uint32_t flags,
                        TransactCallback cb) override {
        if (code == kTxQcRilAudioCbGetParameters) {
            return handleGetParameters(data, reply, cb);
        }
        if (code == kTxQcRilAudioCbSetParameters) {
            return handleSetParameters(data, reply, cb);
        }
        return BnHwBase::onTransact(code, data, reply, flags, cb);
    }

private:
    static status_t readStringArg(const Parcel &data, const hidl_string **out_str) {
        if (!data.enforceInterface(kQcRilAudioCbDesc)) {
            return BAD_TYPE;
        }
        size_t parent = 0;
        const hidl_string *str = nullptr;
        status_t err = data.readBuffer(sizeof(*str), &parent,
                                       reinterpret_cast<const void **>(&str));
        if (err != OK || str == nullptr) {
            return err != OK ? err : BAD_VALUE;
        }
        err = ::android::hardware::readEmbeddedFromParcel(*str, data, parent, 0);
        if (err != OK) {
            return err;
        }
        *out_str = str;
        return OK;
    }

    status_t handleGetParameters(const Parcel &data, Parcel *reply, TransactCallback cb) {
        if (reply == nullptr) {
            return BAD_VALUE;
        }
        const hidl_string *keys = nullptr;
        status_t err = readStringArg(data, &keys);
        if (err != OK) {
            return err;
        }

        char buf[512] = {0};
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mGetCb != nullptr) {
                mGetCb(mCtx, keys->c_str(), buf, sizeof(buf));
            }
        }

        err = ::android::hardware::writeToParcel(Status::ok(), reply);
        if (err != OK) {
            return err;
        }
        hidl_string result(buf);
        size_t parent = 0;
        err = reply->writeBuffer(&result, sizeof(result), &parent);
        if (err != OK) {
            return err;
        }
        err = ::android::hardware::writeEmbeddedToParcel(result, reply, parent, 0);
        if (err != OK) {
            return err;
        }
        if (cb != nullptr) {
            cb(*reply);
        }
        return OK;
    }

    status_t handleSetParameters(const Parcel &data, Parcel *reply, TransactCallback cb) {
        if (reply == nullptr) {
            return BAD_VALUE;
        }
        const hidl_string *kvpairs = nullptr;
        status_t err = readStringArg(data, &kvpairs);
        if (err != OK) {
            return err;
        }

        int32_t ret = -EINVAL;
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mSetCb != nullptr) {
                ret = mSetCb(mCtx, kvpairs->c_str());
            }
        }

        err = ::android::hardware::writeToParcel(Status::ok(), reply);
        if (err != OK) {
            return err;
        }
        err = reply->writeInt32(ret);
        if (err != OK) {
            return err;
        }
        if (cb != nullptr) {
            cb(*reply);
        }
        return OK;
    }

    std::mutex mLock;
    void *mCtx;
    qcril_am_set_params_fn mSetCb;
    qcril_am_get_params_fn mGetCb;
};

static status_t sendSetError(const sp<IBinder> &binder, int32_t errorCode) {
    Parcel data;
    Parcel reply;
    status_t err = data.writeInterfaceToken(kQcRilAudioDesc);
    if (err == OK) {
        err = data.writeInt32(errorCode);
    }
    if (err == OK) {
        err = binder->transact(kTxQcRilAudioSetError, data, &reply, IBinder::FLAG_ONEWAY);
    }
    return err;
}

class QcRilAudioNotifier : public IServiceNotification {
public:
    explicit QcRilAudioNotifier(const sp<BnQcRilAudioCallback> &cbBinder)
        : mCbBinder(cbBinder) {}

    void detachAll() {
        std::map<std::string, SlotEntry> oldSlots;
        {
            std::lock_guard<std::mutex> lock(mBindersLock);
            mDetached = true;
            oldSlots.swap(mSlots);
        }
        for (auto &kv : oldSlots) {
            if (kv.second.binder != nullptr && kv.second.death != nullptr) {
                kv.second.binder->unlinkToDeath(kv.second.death);
            }
        }
    }

    void notifyAudioReady() {
        std::map<std::string, sp<IBinder>> snapshot;
        {
            std::lock_guard<std::mutex> lock(mBindersLock);
            for (const auto &kv : mSlots) {
                if (kv.second.binder != nullptr)
                    snapshot.emplace(kv.first, kv.second.binder);
            }
        }
        for (const auto &kv : snapshot) {
            status_t err = sendSetError(kv.second, kAudioStatusOk);
            ALOGI("qcril_am: setError(0) resync on %s -> %d", kv.first.c_str(), err);
        }
    }

    Return<void> onRegistration(const hidl_string &fqName,
                                const hidl_string &name,
                                bool preexisting) override {
        sp<IServiceManager> sm = ::android::hardware::defaultServiceManager();
        if (sm == nullptr) {
            ALOGE("qcril_am: defaultServiceManager unavailable for %s/%s",
                  fqName.c_str(), name.c_str());
            return Void();
        }
        Return<sp<IBase>> ret = sm->get(fqName, name);
        if (!ret.isOk()) {
            ALOGW("qcril_am: sm->get(%s/%s) failed: %s",
                  fqName.c_str(), name.c_str(), ret.description().c_str());
            return Void();
        }
        sp<IBase> base = ret;
        if (base == nullptr) {
            ALOGW("qcril_am: %s/%s returned null", fqName.c_str(), name.c_str());
            return Void();
        }
        sp<IBinder> binder = ::android::hardware::toBinder(base);
        if (binder == nullptr) {
            ALOGW("qcril_am: toBinder(%s/%s) returned null", fqName.c_str(), name.c_str());
            return Void();
        }

        std::string slot(name.c_str());
        sp<SlotDeathRecipient> death = new SlotDeathRecipient(this, slot);
        SlotEntry oldEntry;
        {
            std::lock_guard<std::mutex> lock(mBindersLock);
            if (mDetached) {
                return Void();
            }
            auto it = mSlots.find(slot);
            if (it != mSlots.end()) {
                oldEntry = it->second;
            }
            mSlots[slot] = {binder, death};
        }
        if (oldEntry.binder != nullptr && oldEntry.death != nullptr) {
            oldEntry.binder->unlinkToDeath(oldEntry.death);
        }
        binder->linkToDeath(death);
        bool detached = false;
        {
            std::lock_guard<std::mutex> lock(mBindersLock);
            if (mDetached) {
                mSlots.erase(slot);
                detached = true;
            }
        }
        if (detached) {
            binder->unlinkToDeath(death);
            return Void();
        }

        Parcel data;
        Parcel reply;
        status_t err = data.writeInterfaceToken(kQcRilAudioDesc);
        if (err == OK) {
            err = data.writeStrongBinder(mCbBinder);
        }
        if (err == OK) {
            err = binder->transact(kTxQcRilAudioSetCallback, data, &reply, IBinder::FLAG_ONEWAY);
        }
        status_t errSync = sendSetError(binder, kAudioStatusOk);
        ALOGI("qcril_am: setCallback on %s/%s (preexisting=%d) -> %d (resync=%d)",
              fqName.c_str(), name.c_str(), preexisting ? 1 : 0, err, errSync);
        return Void();
    }

private:
    class SlotDeathRecipient : public IBinder::DeathRecipient {
    public:
        SlotDeathRecipient(const wp<QcRilAudioNotifier> &owner, std::string slot)
            : mOwner(owner), mSlot(std::move(slot)) {}
        void binderDied(const wp<IBinder> &who) override {
            sp<QcRilAudioNotifier> owner = mOwner.promote();
            if (owner != nullptr) {
                owner->onSlotDied(mSlot, who);
            }
        }
    private:
        wp<QcRilAudioNotifier> mOwner;
        std::string mSlot;
    };

    struct SlotEntry {
        sp<IBinder> binder;
        sp<SlotDeathRecipient> death;
    };

    void onSlotDied(const std::string &slot, const wp<IBinder> &who) {
        bool matched = false;
        {
            std::lock_guard<std::mutex> lock(mBindersLock);
            auto it = mSlots.find(slot);
            if (it != mSlots.end() && wp<IBinder>(it->second.binder) == who) {
                mSlots.erase(it);
                matched = true;
            }
        }
        if (matched) {
            ALOGW("qcril_am: IQcRilAudio/%s died; resetting call state", slot.c_str());
            mCbBinder->notifySlotReset(slot);
        }
    }

    sp<BnQcRilAudioCallback> mCbBinder;
    std::mutex mBindersLock;
    bool mDetached = false;
    std::map<std::string, SlotEntry> mSlots;
};

struct BridgeState {
    sp<QcRilAudioCallbackBase> cbBase;
    sp<BnQcRilAudioCallback> cbBinder;
    sp<QcRilAudioNotifier> notifier;
};

}  // namespace

extern "C" void *qcril_am_bridge_start(void *ctx,
                                       qcril_am_set_params_fn set_cb,
                                       qcril_am_get_params_fn get_cb) {
    sp<IServiceManager> sm = ::android::hardware::defaultServiceManager();
    if (sm == nullptr) {
        ALOGW("qcril_am: defaultServiceManager unavailable");
        return nullptr;
    }

    ProcessState::self()->startThreadPool();

    auto *state = new BridgeState();
    state->cbBase = new QcRilAudioCallbackBase();
    state->cbBinder = new BnQcRilAudioCallback(state->cbBase, ctx, set_cb, get_cb);
    state->notifier = new QcRilAudioNotifier(state->cbBinder);

    Return<bool> registered = sm->registerForNotifications(kQcRilAudioDesc, "", state->notifier);
    if (!registered.isOk() || !static_cast<bool>(registered)) {
        ALOGW("qcril_am: registerForNotifications(%s) failed: %s",
              kQcRilAudioDesc, registered.isOk() ? "false" : registered.description().c_str());
        state->cbBinder->detach();
        delete state;
        return nullptr;
    }

    ALOGI("qcril_am: listening for %s instances", kQcRilAudioDesc);
    return state;
}

extern "C" void qcril_am_bridge_stop(void *handle) {
    auto *state = static_cast<BridgeState *>(handle);
    if (state == nullptr) {
        return;
    }
    sp<::android::hidl::manager::V1_1::IServiceManager> sm =
        ::android::hardware::defaultServiceManager1_1();
    if (sm != nullptr && state->notifier != nullptr) {
        (void)sm->unregisterForNotifications(kQcRilAudioDesc, "", state->notifier);
    }
    if (state->notifier != nullptr) {
        state->notifier->detachAll();
    }
    if (state->cbBinder != nullptr) {
        state->cbBinder->detach();
    }
    delete state;
}

extern "C" void qcril_am_bridge_notify_audio_ready(void *handle) {
    auto *state = static_cast<BridgeState *>(handle);
    if (state != nullptr && state->notifier != nullptr) {
        state->notifier->notifyAudioReady();
    }
}

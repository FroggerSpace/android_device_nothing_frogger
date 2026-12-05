#pragma once

#include <aidl/android/hardware/health/IHealth.h>
#include <aidl/android/hardware/health/IHealthInfoCallback.h>
#include <aidl/android/hardware/health/BnHealthInfoCallback.h>

#include <atomic>
#include <string>
#include <vector>

using aidl::android::hardware::health::BatteryStatus;
using aidl::android::hardware::health::HealthInfo;
using aidl::android::hardware::health::IHealthInfoCallback;
using aidl::android::hardware::health::IHealth;
using aidl::android::hardware::health::BnHealthInfoCallback;

using namespace std;

class ChargeStatusListener : public BnHealthInfoCallback {
  public:
    ndk::ScopedAStatus healthInfoChanged(const HealthInfo& info) override;

  private:
    BatteryStatus mStatus = BatteryStatus::UNKNOWN;
    bool usbChgActive = false;
    bool usingPps = false;
    atomic<bool> enableChgLimit{false};
    atomic<bool> loopRunning{false};
    string mTempSensor;

    void limitCharge();
    int get_charge_temp();
    int get_tzn(const string& sensor_name);
    int read_tz_temp(const string& sensor_name);
};

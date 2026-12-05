#define LOG_TAG "nt-charging-control"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>

#include <log/log.h>

#include "charging-control.h"

#define THERMAL_SYSFS "/sys/class/thermal/"

#define USB_CHG_ONLINE "/sys/class/power_supply/usb/online"
#define USB_CHG_TYPE "/sys/class/power_supply/usb/usb_type"
#define BATT_CURRENT_NOW "/sys/class/power_supply/battery/current_now"
#define BATT_TEMP "/sys/class/power_supply/battery/temp"

// Stock writes the charge current limit (mA) here; the sysfs node is the fallback.
static const char* const kScenarioFccNodes[] = {
        "/proc/charger/scenario_fcc",
        "/sys/class/qcom-battery/scenario_fcc",
};

#define CHG_LIMIT_INTERVAL_MS 1500
// Log a status line every this many iterations (about 30 s).
#define CHG_STATUS_LOG_EVERY 20

// Charge current table, from stock: the top entry is the uncapped value stock's
// thermal mitigation uses (atmc.json level 0), and the entries step down by the
// battery charger's qcom,thermal-mitigation-step from the stock DTB (500 mA).
#define CHG_CURR_MAX_MA 20000
#define CHG_CURR_STEP_MA 500

// Thresholds and caps from stock thermal configs: shell temperature for each
// thermal level from sltntc's thermal_status_model (up / down for hysteresis,
// in m°C), and the charge cap for that level from
// /vendor/etc/advance_thermal_mitigation/atmc.json default_scene.
struct ChgStep {
    int up;
    int down;
    int capMa;
};

// chg_pps: levels 2, 3, 4, 5, 7 and 12.
static const vector<ChgStep> kPpsSteps = {
        {31000, 29000, 10000}, {33000, 31000, 7000}, {35000, 33000, 4000},
        {37000, 35000, 2000},  {40000, 39000, 1600}, {49000, 47000, 0},
};

// chg_pd: levels 2, 3, 4, 7, 8 and 12.
static const vector<ChgStep> kPdSteps = {
        {31000, 29000, 6000}, {33000, 31000, 3000}, {35000, 33000, 2500},
        {40000, 39000, 1600}, {41000, 40000, 500},  {49000, 47000, 0},
};

static string read_line(const char* file) {
    ifstream input_file(file);
    string output;

    if (input_file.is_open()) getline(input_file, output);
    return output;
}

static int read_int(const char* file, int fallback) {
    string s = read_line(file);
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    return (s.empty() || end == s.c_str()) ? fallback : static_cast<int>(v);
}

static int write_value(const char* file, int value) {
    int fd = TEMP_FAILURE_RETRY(open(file, O_WRONLY));
    if (fd < 0) return -errno;

    string s = to_string(value);
    int ret = TEMP_FAILURE_RETRY(write(fd, s.c_str(), s.length())) < 0 ? -errno : 0;
    close(fd);
    return ret;
}

// Round a cap down to an entry of the charge current table.
static int to_table_ma(int capMa) {
    if (capMa >= CHG_CURR_MAX_MA) return CHG_CURR_MAX_MA;
    if (capMa <= 0) return 0;
    return (capMa / CHG_CURR_STEP_MA) * CHG_CURR_STEP_MA;
}

int ChargeStatusListener::get_tzn(const string& sensor_name) {
    DIR* tdir = opendir(THERMAL_SYSFS);
    if (!tdir) return -1;

    int found = -1;
    struct dirent* tdirent;
    while ((tdirent = readdir(tdir))) {
        int tzn;
        if (sscanf(tdirent->d_name, "thermal_zone%d", &tzn) != 1) continue;

        string type = read_line((string(THERMAL_SYSFS) + tdirent->d_name + "/type").c_str());
        if (type == sensor_name) {
            found = tzn;
            break;
        }
    }

    closedir(tdir);
    return found;
}

int ChargeStatusListener::read_tz_temp(const string& sensor_name) {
    int tzn = get_tzn(sensor_name);
    if (tzn < 0) return 0;

    string path = string(THERMAL_SYSFS) + "thermal_zone" + to_string(tzn) + "/temp";
    return read_int(path.c_str(), 0);
}

// Shell temperatures are simulated by sltntc from the board NTCs.
int ChargeStatusListener::get_charge_temp() {
    const char* sensor = "shell_front";
    int temp = read_tz_temp(sensor);
    if (temp <= 0) {
        sensor = "battery";
        temp = read_tz_temp(sensor);
    }

    if (mTempSensor != sensor) {
        if (strcmp(sensor, "shell_front") != 0)
            ALOGW("shell_front unavailable, using %s temperature", sensor);
        else
            ALOGI("Using %s temperature", sensor);
        mTempSensor = sensor;
    }
    return temp;
}

void ChargeStatusListener::limitCharge() {
    const char* node = nullptr;
    for (const char* n : kScenarioFccNodes) {
        if (access(n, W_OK) == 0) {
            node = n;
            break;
        }
    }
    if (!node) {
        ALOGE("No writable scenario_fcc node");
        loopRunning = false;
        return;
    }

    const vector<ChgStep>& steps = usingPps ? kPpsSteps : kPdSteps;
    ALOGI("Start charging limit process on %s, %s table", node, usingPps ? "PPS" : "PD");
    int level = 0;  // number of steps reached
    int lastLimit = -1;

    for (unsigned int iter = 0; enableChgLimit; iter++) {
        int temp = get_charge_temp();
        int prevLevel = level;

        while (level < static_cast<int>(steps.size()) && temp >= steps[level].up) level++;
        while (level > 0 && temp < steps[level - 1].down) level--;

        int limit = to_table_ma(level == 0 ? CHG_CURR_MAX_MA : steps[level - 1].capMa);
        if (limit != lastLimit) {
            ALOGI("%s %d, step %d -> %d, limit charging to %dmA (was %dmA)",
                  mTempSensor.c_str(), temp, prevLevel, level, limit, lastLimit);
            int ret = write_value(node, limit);
            if (ret == 0)
                lastLimit = limit;
            else
                ALOGE("Failed to write %d to %s: %s", limit, node, strerror(-ret));
        }

        if (iter % CHG_STATUS_LOG_EVERY == 0) {
            ALOGI("Status: %s %d, step %d, limit %dmA, node %s, ibat %duA, batt temp %d",
                  mTempSensor.c_str(), temp, level, lastLimit, read_line(node).c_str(),
                  read_int(BATT_CURRENT_NOW, 0), read_int(BATT_TEMP, 0));
        }

        this_thread::sleep_for(chrono::milliseconds(CHG_LIMIT_INTERVAL_MS));
    }

    // Leave charging uncapped for the next session.
    if (lastLimit != CHG_CURR_MAX_MA) {
        int ret = write_value(node, CHG_CURR_MAX_MA);
        if (ret != 0) ALOGE("Failed to reset %s: %s", node, strerror(-ret));
    }
    ALOGI("Stop charging limit process");
    loopRunning = false;
}

ndk::ScopedAStatus ChargeStatusListener::healthInfoChanged(const HealthInfo& info) {
    if (info.batteryStatus == mStatus) return ndk::ScopedAStatus::ok();

    mStatus = info.batteryStatus;
    ALOGI("Battery status changed: %d, batt temp %d, ibat %duA", static_cast<int>(mStatus),
          info.batteryTemperatureTenthsCelsius, info.batteryCurrentMicroamps);

    if (mStatus == BatteryStatus::CHARGING) {
        usbChgActive = read_int(USB_CHG_ONLINE, 0) > 0;
        string usbType = read_line(USB_CHG_TYPE);
        usingPps = usbChgActive && usbType.find("[PD_PPS]") != string::npos;
        ALOGI("%s charger connected, usb online %d, usb_type '%s'", usingPps ? "PPS" : "USB",
              usbChgActive, usbType.c_str());

        enableChgLimit = true;
        if (!loopRunning.exchange(true)) thread([this] { limitCharge(); }).detach();
    } else {
        enableChgLimit = false;
    }

    return ndk::ScopedAStatus::ok();
}

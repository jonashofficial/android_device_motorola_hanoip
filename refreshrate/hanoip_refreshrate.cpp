/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Event-driven smart refresh rate daemon for Motorola Moto G60 (hanoip).
 * - Respects user min_refresh_rate / peak_refresh_rate range from
 *   /data/system/users/0/settings_system.xml via inotify (ABX + XML).
 * - Idle / clock ticks / hands-free video: idleMode (60/90/120 Hz), 0% CPU in poll()
 * - Active touch / animation / game: activeMode (capped by peak_refresh_rate),
 *   returns to idleMode 1200ms after lift (tracked via CLOCK_MONOTONIC).
 * Toggleable via persist.hanoip.smart_rr (default: 1).
 */

#define LOG_TAG "hanoip_refreshrate"

#include <algorithm>
#include <binder/IBinder.h>
#include <binder/IServiceManager.h>
#include <binder/Parcel.h>
#include <cmath>
#include <cutils/properties.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <log/log.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utils/String16.h>
#include <vector>

using namespace android;

namespace {

constexpr int32_t kModeReset = -1;
constexpr int32_t kMode60Hz = 0;
constexpr int32_t kMode120Hz = 1;
constexpr int32_t kMode90Hz = 2;
constexpr int32_t kSfSetActiveModeCode = 1035;
constexpr int64_t kTouchDecayMs = 1200;
constexpr int64_t kGameCheckMs = 2000;
constexpr int64_t kDmsReassertMs = 150;
constexpr int64_t kMemGuardIntervalMs = 30000;

constexpr const char* kSettingsDir = "/data/system/users/0";
constexpr const char* kSettingsFile = "settings_system.xml";
constexpr const char* kSettingsPath = "/data/system/users/0/settings_system.xml";

// Android Binary XML (ABX) attribute token constants from BinaryXmlSerializer.java
constexpr uint8_t kAbxTokenAttrMask = 0x0f;
constexpr uint8_t kAbxTypeNull = 1 << 4;
constexpr uint8_t kAbxTypeString = 2 << 4;
constexpr uint8_t kAbxAttrNull = kAbxTokenAttrMask | kAbxTypeNull;
constexpr uint8_t kAbxAttrString = kAbxTokenAttrMask | kAbxTypeString;

int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

int32_t hzToMode(float hz) {
    if (hz <= 65.0f) return kMode60Hz;
    if (hz <= 95.0f) return kMode90Hz;
    return kMode120Hz;
}

int modeToHz(int32_t mode) {
    switch (mode) {
        case kMode60Hz: return 60;
        case kMode90Hz: return 90;
        case kMode120Hz: return 120;
        default: return 0;
    }
}

bool parseAbxSettingValue(const std::vector<uint8_t>& buf, const char* key,
                          bool& found, float& outVal) {
    const size_t keyLen = strlen(key);
    const size_t n = buf.size();
    for (size_t i = 0; i + 5 + keyLen < n; ++i) {
        if (buf[i] != kAbxAttrString) continue;
        const size_t klen = (static_cast<size_t>(buf[i + 3]) << 8) | buf[i + 4];
        if (klen != keyLen) continue;
        if (memcmp(buf.data() + i + 5, key, keyLen) != 0) continue;

        const size_t next = i + 5 + keyLen;
        if (next >= n) continue;
        const uint8_t tok = buf[next];
        if ((tok & kAbxTokenAttrMask) != kAbxTokenAttrMask) continue;

        if (tok == kAbxAttrNull) {
            found = false;
            return true;
        }
        if (tok == kAbxAttrString && next + 5 <= n) {
            const size_t vlen = (static_cast<size_t>(buf[next + 3]) << 8) | buf[next + 4];
            if (vlen > 0 && vlen < 64 && next + 5 + vlen <= n) {
                char num[64];
                memcpy(num, buf.data() + next + 5, vlen);
                num[vlen] = '\0';
                char* end = nullptr;
                const float parsed = strtof(num, &end);
                if (end != num && std::isfinite(parsed) && parsed > 0.0f) {
                    outVal = parsed;
                    found = true;
                } else {
                    found = false;
                }
                return true;
            }
        }
    }
    return false;
}

bool parsePlainXmlSettingValue(const std::vector<uint8_t>& buf, const char* key,
                               bool& found, float& outVal) {
    if (buf.empty()) return false;
    std::string text(reinterpret_cast<const char*>(buf.data()), buf.size());
    std::string needle = std::string("name=\"") + key + "\"";
    const size_t pos = text.find(needle);
    if (pos == std::string::npos) return false;

    const size_t tagEnd = text.find('>', pos);
    const size_t limit = (tagEnd == std::string::npos) ? text.size() : tagEnd;
    const size_t valPos = text.find("value=\"", pos);
    if (valPos == std::string::npos || valPos >= limit) {
        found = false;
        return true;
    }
    const size_t start = valPos + 7;
    const size_t end = text.find('"', start);
    if (end == std::string::npos || end > limit || end == start) {
        found = false;
        return true;
    }
    const std::string sub = text.substr(start, end - start);
    char* parseEnd = nullptr;
    const float parsed = strtof(sub.c_str(), &parseEnd);
    if (parseEnd != sub.c_str() && std::isfinite(parsed) && parsed > 0.0f) {
        outVal = parsed;
        found = true;
    } else {
        found = false;
    }
    return true;
}

void readRefreshRange(int32_t& idleMode, int32_t& activeMode) {
    idleMode = kMode60Hz;
    activeMode = kMode120Hz;

    int fd = open(kSettingsPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        static bool loggedErr = false;
        if (!loggedErr) {
            ALOGW("Cannot read %s (%s), defaulting to 60-120 Hz", kSettingsPath, strerror(errno));
            loggedErr = true;
        }
        return;
    }

    std::vector<uint8_t> buf;
    buf.reserve(32768);
    uint8_t chunk[8192];
    ssize_t n;
    while (buf.size() < 512 * 1024 && (n = read(fd, chunk, sizeof(chunk))) > 0) {
        buf.insert(buf.end(), chunk, chunk + n);
    }
    close(fd);

    if (buf.size() < 4) return;

    const bool isAbx = (memcmp(buf.data(), "ABX\0", 4) == 0);
    bool hasMin = false;
    bool hasPeak = false;
    float minHz = 60.0f;
    float peakHz = 120.0f;

    if (isAbx) {
        parseAbxSettingValue(buf, "min_refresh_rate", hasMin, minHz);
        parseAbxSettingValue(buf, "peak_refresh_rate", hasPeak, peakHz);
    } else {
        parsePlainXmlSettingValue(buf, "min_refresh_rate", hasMin, minHz);
        parsePlainXmlSettingValue(buf, "peak_refresh_rate", hasPeak, peakHz);
    }

    const float effMaxHz = hasPeak ? peakHz : 120.0f;
    const float effMinHz = std::min(hasMin ? minHz : 60.0f, effMaxHz);

    idleMode = hzToMode(effMinHz);
    activeMode = hzToMode(effMaxHz);
    if (modeToHz(idleMode) > modeToHz(activeMode)) {
        idleMode = activeMode;
    }
}

int openTouchscreen() {
    char path[64];
    char name[128];
    int fallbackFd = -1;

    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
            if (strstr(name, "ILITEK") != nullptr || strstr(name, "ilitek") != nullptr ||
                strstr(name, "touch") != nullptr || strstr(name, "Touch") != nullptr) {
                ALOGI("Opened touchscreen %s (%s)", path, name);
                if (fallbackFd >= 0) close(fallbackFd);
                return fd;
            }
        }

        unsigned long absBits[(ABS_MAX + sizeof(long) * 8) / (sizeof(long) * 8)] = {0};
        if (fallbackFd < 0 && ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0) {
            if (absBits[ABS_MT_POSITION_X / (sizeof(long) * 8)] &
                (1UL << (ABS_MT_POSITION_X % (sizeof(long) * 8)))) {
                fallbackFd = fd;
                continue;
            }
        }
        close(fd);
    }

    if (fallbackFd >= 0) {
        ALOGI("Opened fallback multitouch input device");
    }
    return fallbackFd;
}

bool isSmartRrEnabled() {
    char val[PROPERTY_VALUE_MAX] = {0};
    property_get("persist.hanoip.smart_rr", val, "1");
    return val[0] != '0';
}

bool isGameActive() {
    char val[PROPERTY_VALUE_MAX] = {0};
    property_get("sys.hanoip.game_active", val, "0");
    return val[0] == '1';
}

class SfModeController {
  public:
    void invalidate() { mCurrentMode = -2; }

    void setMode(int32_t mode) {
        if (mode == mCurrentMode && mSf != nullptr && mSf->isBinderAlive()) {
            return;
        }
        if (mSf == nullptr || !mSf->isBinderAlive()) {
            sp<IServiceManager> sm = defaultServiceManager();
            if (sm == nullptr) return;
            mSf = sm->checkService(String16("SurfaceFlinger"));
            if (mSf == nullptr) return;
        }
        Parcel data, reply;
        data.writeInterfaceToken(String16("android.ui.ISurfaceComposer"));
        data.writeInt32(mode);
        status_t err = mSf->transact(kSfSetActiveModeCode, data, &reply, IBinder::FLAG_ONEWAY);
        if (err == OK) {
            mCurrentMode = mode;
        } else {
            ALOGW("SurfaceFlinger transact failed: %d, will reconnect", err);
            mSf.clear();
            mCurrentMode = -2;
        }
    }

  private:
    sp<IBinder> mSf;
    int32_t mCurrentMode = -2;
};

struct UiMemTarget {
    const char* cmdline;
    const char* memoryLowBytes;
};

constexpr UiMemTarget kUiMemTargets[] = {
    {"com.android.systemui", "268435456"},
    {"com.android.launcher3", "167772160"},
    {"/system/bin/surfaceflinger", "67108864"},
    {"/vendor/bin/hw/android.hardware.graphics.composer@2.4-service", "33554432"},
};

bool readSmallFile(const char* path, char* buf, size_t cap, ssize_t* outLen = nullptr) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    if (outLen) *outLen = n;
    return true;
}

bool writeCgroupFile(const char* path, const char* value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const size_t len = strlen(value);
    const ssize_t n = write(fd, value, len);
    close(fd);
    return n == static_cast<ssize_t>(len);
}

void protectUiMemoryCgroups(std::vector<pid_t>& protectedPids) {
    DIR* dir = opendir("/proc");
    if (!dir) return;

    std::vector<pid_t> nextProtected;
    nextProtected.reserve(8);

    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char* endPtr = nullptr;
        long pidVal = strtol(ent->d_name, &endPtr, 10);
        if (pidVal <= 0 || !endPtr || *endPtr != '\0') continue;
        const pid_t pid = static_cast<pid_t>(pidVal);

        char path[256];
        char cmd[256];
        ssize_t cmdLen = 0;
        snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
        if (!readSmallFile(path, cmd, sizeof(cmd), &cmdLen)) continue;

        const UiMemTarget* match = nullptr;
        for (const auto& t : kUiMemTargets) {
            if (strcmp(cmd, t.cmdline) == 0) {
                match = &t;
                break;
            }
        }
        if (!match) continue;

        if (std::find(protectedPids.begin(), protectedPids.end(), pid) != protectedPids.end()) {
            nextProtected.push_back(pid);
            continue;
        }

        char cgBuf[512];
        snprintf(path, sizeof(path), "/proc/%d/cgroup", pid);
        if (!readSmallFile(path, cgBuf, sizeof(cgBuf))) continue;

        const char* cgRel = nullptr;
        char* savePtr = nullptr;
        for (char* line = strtok_r(cgBuf, "\n", &savePtr); line != nullptr;
             line = strtok_r(nullptr, "\n", &savePtr)) {
            if (strncmp(line, "0::", 3) == 0) {
                cgRel = line + 3;
                break;
            }
        }
        if (!cgRel || cgRel[0] != '/') continue;

        char lowPath[384];
        snprintf(lowPath, sizeof(lowPath), "/sys/fs/cgroup%s/memory.low", cgRel);
        const bool lowOk = writeCgroupFile(lowPath, match->memoryLowBytes);

        char swapCurPath[384];
        char swapMaxPath[384];
        char swapBuf[64];
        bool swapLocked = false;
        snprintf(swapCurPath, sizeof(swapCurPath), "/sys/fs/cgroup%s/memory.swap.current", cgRel);
        char swapCapStr[32] = "unchanged";
        if (readSmallFile(swapCurPath, swapBuf, sizeof(swapBuf))) {
            const uint64_t swapCur = strtoull(swapBuf, nullptr, 10);
            const uint64_t swapCap = ((swapCur + 4095ULL) / 4096ULL) * 4096ULL;
            snprintf(swapCapStr, sizeof(swapCapStr), "%llu",
                     static_cast<unsigned long long>(swapCap));
            snprintf(swapMaxPath, sizeof(swapMaxPath), "/sys/fs/cgroup%s/memory.swap.max", cgRel);
            swapLocked = writeCgroupFile(swapMaxPath, swapCapStr);
        }

        if (lowOk) {
            nextProtected.push_back(pid);
            ALOGI("Protected %s (pid=%d, cg=%s): memory.low=%s swap.max=%s",
                  match->cmdline, pid, cgRel, match->memoryLowBytes,
                  swapLocked ? swapCapStr : "unchanged");
        }
    }
    closedir(dir);
    protectedPids.swap(nextProtected);
}

}  // namespace

int main() {
    ALOGI("Starting hanoip smart refresh rate daemon");

    int tsFd = -1;
    for (int retry = 0; retry < 30 && tsFd < 0; retry++) {
        tsFd = openTouchscreen();
        if (tsFd < 0) sleep(1);
    }
    if (tsFd < 0) {
        ALOGE("Failed to open touchscreen input device, exiting");
        return 1;
    }

    int inotifyFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int watchWd = -1;
    if (inotifyFd >= 0) {
        watchWd = inotify_add_watch(inotifyFd, kSettingsDir, IN_MOVED_TO | IN_CLOSE_WRITE);
        if (watchWd < 0) {
            ALOGW("inotify_add_watch(%s) failed: %s", kSettingsDir, strerror(errno));
            close(inotifyFd);
            inotifyFd = -1;
        }
    }

    int32_t idleMode = kMode60Hz;
    int32_t activeMode = kMode120Hz;
    readRefreshRange(idleMode, activeMode);
    ALOGI("Refresh rate range: %d-%d Hz (modes %d-%d)",
          modeToHz(idleMode), modeToHz(activeMode), idleMode, activeMode);

    SfModeController sf;
    if (isSmartRrEnabled()) {
        sf.setMode(idleMode == activeMode ? activeMode : idleMode);
    }

    struct pollfd pfds[2] = {
        {.fd = tsFd, .events = POLLIN, .revents = 0},
        {.fd = inotifyFd, .events = POLLIN, .revents = 0},
    };
    const nfds_t nfds = (inotifyFd >= 0) ? 2 : 1;
    struct input_event evs[32];
    std::vector<pid_t> protectedUiPids;
    protectUiMemoryCgroups(protectedUiPids);

    int64_t idleDeadlineMs = -1;      // Active-to-idle deadline (CLOCK_MONOTONIC)
    int64_t reassertDeadlineMs = -1;  // Re-assert mode after DisplayManagerService policy push
    int64_t memGuardDeadlineMs = nowMs() + kMemGuardIntervalMs;

    while (true) {
        int64_t nextDeadlineMs = -1;
        if (idleDeadlineMs >= 0) nextDeadlineMs = idleDeadlineMs;
        if (reassertDeadlineMs >= 0 && (nextDeadlineMs < 0 || reassertDeadlineMs < nextDeadlineMs)) {
            nextDeadlineMs = reassertDeadlineMs;
        }
        if (memGuardDeadlineMs >= 0 && (nextDeadlineMs < 0 || memGuardDeadlineMs < nextDeadlineMs)) {
            nextDeadlineMs = memGuardDeadlineMs;
        }

        int timeoutMs = -1;
        if (nextDeadlineMs >= 0) {
            const int64_t rem = nextDeadlineMs - nowMs();
            timeoutMs = (rem > 0) ? static_cast<int>(rem) : 0;
        }

        int ret = poll(pfds, nfds, timeoutMs);
        if (ret < 0) {
            if (errno == EINTR) continue;
            ALOGE("poll() failed: %s", strerror(errno));
            usleep(100000);
            continue;
        }

        const int64_t now = nowMs();

        if (now >= memGuardDeadlineMs) {
            protectUiMemoryCgroups(protectedUiPids);
            memGuardDeadlineMs = now + kMemGuardIntervalMs;
        }

        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            alignas(struct inotify_event) char ibuf[4096];
            bool settingsChanged = false;
            ssize_t len;
            while ((len = read(inotifyFd, ibuf, sizeof(ibuf))) > 0) {
                for (char* ptr = ibuf; ptr < ibuf + len;) {
                    const auto* ev = reinterpret_cast<const struct inotify_event*>(ptr);
                    if (ev->len > 0 && strcmp(ev->name, kSettingsFile) == 0) {
                        settingsChanged = true;
                    }
                    ptr += sizeof(struct inotify_event) + ev->len;
                }
            }
            if (settingsChanged) {
                int32_t newIdle = idleMode;
                int32_t newActive = activeMode;
                readRefreshRange(newIdle, newActive);
                if (newIdle != idleMode || newActive != activeMode) {
                    idleMode = newIdle;
                    activeMode = newActive;
                    ALOGI("Refresh rate range updated: %d-%d Hz (modes %d-%d)",
                          modeToHz(idleMode), modeToHz(activeMode), idleMode, activeMode);
                }
                if (isSmartRrEnabled()) {
                    sf.invalidate();
                    if (idleMode == activeMode) {
                        sf.setMode(activeMode);
                        idleDeadlineMs = -1;
                    } else if (idleDeadlineMs < 0) {
                        sf.setMode(idleMode);
                    } else {
                        sf.setMode(activeMode);
                    }
                    reassertDeadlineMs = now + kDmsReassertMs;
                }
            }
        }

        if (!isSmartRrEnabled()) {
            if (pfds[0].revents & POLLIN) {
                while (read(tsFd, evs, sizeof(evs)) > 0) {}
            }
            sf.setMode(kModeReset);
            idleDeadlineMs = -1;
            reassertDeadlineMs = -1;
            continue;
        }

        if (pfds[0].revents & POLLIN) {
            bool hadTouch = false;
            ssize_t n;
            while ((n = read(tsFd, evs, sizeof(evs))) > 0) {
                const size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
                for (size_t i = 0; i < count; i++) {
                    if (evs[i].type == EV_ABS || evs[i].type == EV_KEY) {
                        hadTouch = true;
                    }
                }
            }
            if (hadTouch) {
                if (idleMode == activeMode) {
                    sf.setMode(activeMode);
                    idleDeadlineMs = -1;
                } else {
                    const bool wasIdle = (idleDeadlineMs < 0);
                    sf.setMode(activeMode);
                    idleDeadlineMs = now + ((wasIdle && isGameActive()) ? kGameCheckMs : kTouchDecayMs);
                }
            }
        }

        if (idleDeadlineMs >= 0 && now >= idleDeadlineMs) {
            if (idleMode == activeMode) {
                sf.setMode(activeMode);
                idleDeadlineMs = -1;
            } else if (isGameActive()) {
                sf.setMode(activeMode);
                idleDeadlineMs = now + kGameCheckMs;
            } else {
                sf.setMode(idleMode);
                idleDeadlineMs = -1;
            }
        }

        if (reassertDeadlineMs >= 0 && now >= reassertDeadlineMs) {
            reassertDeadlineMs = -1;
            sf.invalidate();
            if (idleMode == activeMode) {
                sf.setMode(activeMode);
            } else if (idleDeadlineMs >= 0) {
                sf.setMode(activeMode);
            } else {
                sf.setMode(idleMode);
            }
        }
    }

    if (inotifyFd >= 0) close(inotifyFd);
    close(tsFd);
    return 0;
}

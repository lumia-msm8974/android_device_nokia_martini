/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The 930 has no PMIC vibration motor. Its motor driver is enabled by PM8941
 * GPIO 8, which the timed_output vibrator of the kernel raises, and takes its
 * voltage from the LINEOUT2/LINEOUT4 differential pair of the WCD9320 codec: a
 * stream of constant samples on MultiMedia9, routed to SLIMbus RX1 and from
 * there to RX5 (LINEOUT2) and, inverted through RDAC7, LINEOUT4.
 *
 * Measured by the sound of the motor: the voltage goes down as the samples go up.
 * -0x2800, the start of the stock configuration, aims at 153 turns a second,
 * -0x1800, its steady level, at 139, silence or no stream at all at 117, and
 * 0x2800 stops it. The driver stops it as well, in 40 ms, when it is disabled.
 *
 * Samples take 100 ms to get there and the enable line none. So the length of
 * everything is up to the enable line, and the stream only sets the voltage: it
 * stays open for a while after a touch, ready with the one for the next start.
 */

#define LOG_TAG "VibratorMartini"

#include "Motor.h"

#include <android-base/properties.h>
#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <log/log.h>
#include <sched.h>
#include <tinyalsa/asoundlib.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

namespace {

using std::chrono::milliseconds;

constexpr unsigned kCard = 0;
constexpr unsigned kDevice = 35;  // MultiMedia9
constexpr unsigned kRate = 48000;
constexpr unsigned kChannels = 2;
constexpr unsigned kPeriodMs = 5;
/* With two the stream stops by itself */
constexpr unsigned kPeriodCount = 4;

constexpr char kEnable[] = "/sys/class/timed_output/vibrator/enable";

constexpr float kStartLevel = -0x2800;
constexpr float kFullLevel = -0x1800;
/* The slowest steady speed */
constexpr float kLowLevel = 0x1e00;

/* From the opening of the stream to its first sample at the motor */
constexpr int kWarmMs = 150;
/* A pulse without the stream has less voltage: it needs longer, up to a point */
constexpr int kColdMaxMs = 70;
int coldMs(int ms) {
    return std::max(ms, std::min(2 * ms - 5, kColdMaxMs));
}

/* How long the stream stays open after a vibration: touches come in groups */
int idleMs() {
    return ::android::base::GetIntProperty("persist.vendor.vibra.idle_ms", 10000, 0, 60000);
}
/* How often to look for sound on the same SLIMbus channel */
constexpr int kCheckMs = 100;
constexpr int kFadeMs = 20;

struct Ctl {
    const char* name;
    const char* value;
};

/* SLIM RX1 MUX is shared with the audio HAL (earpiece, headset): set, never cleared */
constexpr Ctl kRouteOn[] = {
        {"SLIM RX1 MUX", "AIF1_PB"},
        {"RX5 MIX1 INP1", "RX1"},
        {"RX5 HPF Switch", "1"},
        {"RDAC7 MUX", "DEM5_INV"},
        {"RX5 Digital Volume", "84"},  // 0 dB
        {"LINEOUT2 Volume", "12"},
        {"LINEOUT4 Volume", "12"},
        {"SLIMBUS_0_RX Audio Mixer MultiMedia9", "1"},
};
constexpr Ctl kRouteOff[] = {
        {"SLIMBUS_0_RX Audio Mixer MultiMedia9", "0"},
        {"RX5 MIX1 INP1", "ZERO"},
        {"RDAC7 MUX", "DEM6"},
        {"RX5 HPF Switch", "0"},
        {"RX5 Digital Volume", "0"},
        {"LINEOUT2 Volume", "0"},
        {"LINEOUT4 Volume", "0"},
};
/* Not ZERO while the earpiece or the headset play from the same channel */
constexpr const char* kSharedInputs[] = {"RX1 MIX1 INP1", "RX2 MIX1 INP1"};

class CodecMotor : public Motor {
  public:
    CodecMotor()
        : Motor({
                  .pulseMs = {{0.00f, 0}, {0.06f, 19}, {0.12f, 22}, {0.21f, 26}, {0.31f, 29},
                              {0.45f, 32}, {0.60f, 37}, {0.80f, 45}, {1.00f, 55}},
                  .magnitude = {{0.28f, 0.0f}, {0.41f, 0.19f}, {0.57f, 0.37f}, {0.70f, 0.56f},
                                {0.82f, 0.74f}, {1.00f, 1.0f}},
                  .brakeMs = 40,
                  .shortMs = 55,
                  .leadMs = 14,
          }),
          mThread(&CodecMotor::loop, this) {}

    bool play(uint16_t magnitude, int32_t ms, bool start) override {
        std::lock_guard<std::mutex> lock(mLock);
        const auto now = Clock::now();
        if (start) mStart = now;
        const bool pulse = magnitude == UINT16_MAX && ms <= shape.shortMs;
        mEnd = mStart + milliseconds(pulse && !mWarm ? coldMs(ms) : ms);
        if (!magnitude || mEnd <= now) {
            mEnd = now;
            return enable(0);
        }

        const float share = magnitude / float(UINT16_MAX);
        mLevel = pulse ? kStartLevel : kLowLevel + (kFullLevel - kLowLevel) * share;
        mWanted = true;
        mChanged.notify_one();
        return enable(std::chrono::ceil<milliseconds>(mEnd - now).count());
    }

    bool stop() override {
        std::lock_guard<std::mutex> lock(mLock);
        mEnd = Clock::now();
        return enable(0);
    }

  private:
    using Clock = std::chrono::steady_clock;

    bool enable(int ms) {
        if (!mEnableFd.ok()) mEnableFd.reset(open(kEnable, O_WRONLY | O_CLOEXEC));
        const std::string text = std::to_string(ms);
        if (mEnableFd.ok() &&
            pwrite(mEnableFd.get(), text.data(), text.size(), 0) == ssize_t(text.size()))
            return true;
        ALOGE("cannot write %s to %s: %s", text.c_str(), kEnable, strerror(errno));
        mEnableFd.reset();
        return false;
    }

    template <size_t N>
    void route(const Ctl (&ctls)[N]) {
        for (const Ctl& c : ctls) {
            struct mixer_ctl* ctl = mixer_get_ctl_by_name(mMixer, c.name);
            int ret = ctl ? 0 : -1;
            if (ctl && mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM) {
                ret = mixer_ctl_set_enum_by_string(ctl, c.value);
            } else if (ctl) {
                for (unsigned i = 0; i < mixer_ctl_get_num_values(ctl) && !ret; i++)
                    ret = mixer_ctl_set_value(ctl, i, atoi(c.value));
            }
            if (ret) ALOGE("cannot set %s to %s: %d", c.name, c.value, ret);
        }
    }

    /* A constant level has no place in what someone is listening to */
    bool shared() {
        return std::any_of(std::begin(kSharedInputs), std::end(kSharedInputs), [this](auto name) {
            struct mixer_ctl* ctl = mixer_get_ctl_by_name(mMixer, name);
            return ctl && mixer_ctl_get_value(ctl, 0) > 0;
        });
    }

    /* Keeps the motor driver at the voltage of the vibration, or of the start of the next one */
    void stream() {
        route(kRouteOn);
        struct pcm_config config = {};
        config.channels = kChannels;
        config.rate = kRate;
        config.format = PCM_FORMAT_S16_LE;
        config.period_size = kPeriodMs * kRate / 1000;
        config.period_count = kPeriodCount;
        config.start_threshold = config.period_size;
        struct pcm* pcm = pcm_open(kCard, kDevice, PCM_OUT, &config);
        bool playing = pcm && pcm_is_ready(pcm);
        if (!playing) ALOGE("cannot open PCM %u: %s", kDevice, pcm ? pcm_get_error(pcm) : "");

        std::vector<int16_t> buffer(config.period_size * kChannels);
        const auto idle = milliseconds(idleMs());
        int fade = kFadeMs;
        for (int ms = 0; playing && fade > 0; ms += kPeriodMs) {
            const bool leave = fade < kFadeMs || (ms % kCheckMs == 0 && shared());
            float level;
            {
                std::lock_guard<std::mutex> lock(mLock);
                const auto now = Clock::now();
                level = now < mEnd ? mLevel : kStartLevel;
                if (leave || now >= mEnd + idle) fade -= kPeriodMs;
                mWarm = ms >= kWarmMs && fade == kFadeMs;
                /* What came so far is served, what comes while the stream closes opens it again */
                if (fade == kFadeMs) mWanted = false;
            }
            std::fill(buffer.begin(), buffer.end(), int16_t(level * fade / kFadeMs));
            if (pcm_write(pcm, buffer.data(), buffer.size() * sizeof(buffer[0]))) {
                ALOGE("cannot write to PCM %u: %s", kDevice, pcm_get_error(pcm));
                playing = false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mLock);
            mWarm = false;
        }
        if (pcm) pcm_close(pcm);
        route(kRouteOff);
    }

    void loop() {
        const struct sched_param param = {.sched_priority = 2};
        if (sched_setscheduler(0, SCHED_FIFO, &param)) ALOGW("no realtime priority: %d", errno);
        std::unique_lock<std::mutex> lock(mLock);
        for (;;) {
            mChanged.wait(lock, [this] { return mWanted; });
            mWanted = false;
            lock.unlock();
            if (!mMixer) mMixer = mixer_open(kCard);
            if (!mMixer) {
                ALOGE("cannot open mixer %u", kCard);
            } else if (!shared()) {
                stream();
            }
            lock.lock();
            /* A vibration under way when the stream had to close goes on without it */
        }
    }

    std::mutex mLock;
    std::condition_variable mChanged;
    ::android::base::unique_fd mEnableFd;
    float mLevel = kStartLevel;
    bool mWarm = false;
    bool mWanted = false;
    Clock::time_point mStart;
    Clock::time_point mEnd;
    struct mixer* mMixer = nullptr; /* of the thread */
    std::thread mThread;
};

}  // namespace

std::unique_ptr<Motor> makeMotor() {
    return std::make_unique<CodecMotor>();
}

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl

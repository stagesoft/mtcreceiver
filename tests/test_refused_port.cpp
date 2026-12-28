/*
 * SPDX-FileCopyrightText: 2026 Stagelab Coop SCCL
 * SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
 *
 * A receiver whose port is refused (1amfwm7qc42). ALSA answers "busy" when
 * somebody else has already made the connection (cuems-midi-connector), RtMidi
 * throws from openPort, and the caller tries again with a new receiver. The
 * refused one must leave nothing behind: a checker thread that survives it reads
 * freed memory and holds the shared isTimecodeRunning down.
 *
 * The refusal is forced: this program answers snd_seq_subscribe_port itself.
 * Needs a real ALSA sequencer: run on a rig.
 */

#include "mtcreceiver.h"

#include <gtest/gtest.h>

#include <alsa/asoundlib.h>
#include <dlfcn.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <thread>
#include <vector>

namespace {

std::atomic<int> refusalsLeft{0};
std::atomic<int> refused{0};

long threadCount() {
    using It = std::filesystem::directory_iterator;
    return std::distance(It("/proc/self/task"), It());
}

std::unique_ptr<MtcReceiver> makeReceiver() {
    return std::make_unique<MtcReceiver>(MTCRECV_DEFAULT_API, "mtcrecv-test-refused");
}

class RefusedPort : public ::testing::Test {
protected:
    void SetUp() override {
        snd_seq_t* s = nullptr;
        if (snd_seq_open(&s, "default", SND_SEQ_OPEN_INPUT, 0) < 0)
            GTEST_SKIP() << "no ALSA sequencer here";
        snd_seq_close(s);
        if (RtMidiIn(RtMidi::LINUX_ALSA, "mtcrecv-test-ports").getPortCount() == 0)
            GTEST_SKIP() << "no readable MIDI port here";
        refused = 0;
        refusalsLeft = 0;
        MtcReceiver::resetStaticStateForTesting();
    }
    void TearDown() override {
        refusalsLeft = 0;
        MtcReceiver::resetStaticStateForTesting();
    }
};

}  // namespace

// librtmidi's calls land here: the executable's symbol comes first.
extern "C" int snd_seq_subscribe_port(snd_seq_t* seq, snd_seq_port_subscribe_t* sub) {
    if (refusalsLeft > 0) {
        --refusalsLeft;
        ++refused;
        return -EBUSY;
    }
    static auto real = reinterpret_cast<int (*)(snd_seq_t*, snd_seq_port_subscribe_t*)>(
        dlsym(RTLD_NEXT, "snd_seq_subscribe_port"));
    return real(seq, sub);
}

TEST_F(RefusedPort, ThrowsAndLeavesNoThread) {
    const long before = threadCount();
    refusalsLeft = 4;
    for (int i = 0; i < 4; ++i)
        EXPECT_THROW(makeReceiver(), std::exception);
    EXPECT_EQ(refused, 4);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the checker wakes every 20 ms
    EXPECT_EQ(threadCount(), before);
}

TEST_F(RefusedPort, TheNextReceiverKeepsTheTimecodeRunning) {
    refusalsLeft = 1;
    EXPECT_THROW(makeReceiver(), std::exception);
    ASSERT_EQ(refused, 1);

    // Take the memory that the refused receiver gave back. Without this the next
    // receiver gets the same block, and a checker left behind works on it as if
    // it were its own: the defect does not show. All ones reads as "checker on",
    // with a mutex that cannot be locked: a checker left behind ends the program.
    std::vector<std::unique_ptr<unsigned char[]>> taken;
    for (int i = 0; i < 8; ++i) {
        taken.emplace_back(new unsigned char[sizeof(MtcReceiver)]);
        std::memset(taken.back().get(), 0xFF, sizeof(MtcReceiver));
    }

    auto r = makeReceiver();
    ASSERT_TRUE(r->isPortOpen());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (r->isTimecodeRunning)
        GTEST_SKIP() << "timecode is arriving at port 0: it would mix with this test's own";

    // Real MTC, 25 fps: a quarter frame every 10 ms, and the receiver's own
    // checker leaves the flag up. A checker left by the refused receiver reads
    // freed memory: whatever it finds there, a crash included.
    MtcReceiver::setNetworkMode(true);  // 150 ms, as the players run
    const auto t0 = std::chrono::steady_clock::now();
    int samples = 0, down = 0;
    for (int n = 0; n < 200; ++n) {     // 2 s
        const int frame = (n / 8) * 2, f = frame % 25, sec = frame / 25;
        const int nibble[8] = {f & 15, f >> 4, sec & 15, sec >> 4, 0, 0, 0, 2 /* 25 fps */};
        std::vector<unsigned char> qf = {0xF1, static_cast<unsigned char>(((n % 8) << 4) | nibble[n % 8])};
        MtcReceiver::isTimecodeRunning = true;   // what midiCallback does with each message
        r->decodeQuarterFrameForTesting(qf);
        while (std::chrono::steady_clock::now() < t0 + std::chrono::milliseconds(10 * (n + 1))) {
            if (n >= 100) {             // the flag needs some frames to come up
                ++samples;
                if (!r->isTimecodeRunning) ++down;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    EXPECT_GT(samples, 100);
    EXPECT_EQ(down, 0) << "of " << samples;
    MtcReceiver::setNetworkMode(false);
}

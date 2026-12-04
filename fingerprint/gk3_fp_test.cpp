// SPDX-License-Identifier: Apache-2.0
#include "Core.h"
#include "Transport.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <thread>
#include <vector>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int) { g_stop = 1; }

int main(int argc, char** argv) {
    int target_captures = 3;
    if (argc >= 2) target_captures = std::atoi(argv[1]);
    if (target_captures <= 0) target_captures = 3;

    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);

    const gaokun3::SensorProfile* profile = gaokun3::Transport::detect();
    if (!profile) {
        std::cerr << "No fingerprint sensor detected on GPIO61/62\n";
        return 1;
    }
    std::cout << "Detected sensor: " << profile->name
              << " (" << profile->width << "x" << profile->height << ")\n";

    gaokun3::Transport transport(*profile);
    if (!transport.start()) {
        std::cerr << "transport.start() failed (is /dev/gaokun3_fpcmd present and firmware installed?)\n";
        return 2;
    }
    std::cout << "Sensor initialized! Place and lift your finger (" << target_captures << " times)...\n";

    gaokun3::Frames captured;
    bool wait_up = false;

    while (!g_stop && (int)captured.size() < target_captures) {
        uint8_t st = 0;
        if (!transport.status(&st)) {
            std::cerr << "transport.status() failed\n";
            break;
        }
        if (wait_up) {
            if (st == 0) {
                wait_up = false;
                std::cout << "Finger lifted. Place finger again...\n";
            } else {
                transport.discardPending();
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            continue;
        }
        if (st == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            continue;
        }

        Gaokun3Frame frame{};
        bool usable = false;
        if (!transport.capture(&frame, &usable)) {
            std::cerr << "transport.capture() failed\n";
            break;
        }
        wait_up = true;
        if (!usable) {
            std::cout << "Capture not usable (too light / noisy), lift and retry.\n";
            continue;
        }

        float cov = 0.0f, contrast = 0.0f;
        bool ok = gaokun3_quality_check(&frame, &cov, &contrast);
        std::printf("Capture #%zu: %ux%u quality_ok=%d coverage=%.2f contrast=%.2f",
                    captured.size() + 1, frame.width, frame.height, ok ? 1 : 0, cov, contrast);
        if (!captured.empty()) {
            float best = 0.0f;
            float sc = gaokun3::score(frame, captured, &best);
            std::printf("  match_vs_prev=%.1f (best_frame=%.1f)", sc, best);
        }
        std::printf("\n");
        std::fflush(stdout);
        captured.push_back(frame);
    }

    transport.stop();
    std::cout << "Done. Captured " << captured.size() << " usable frame(s).\n";
    return 0;
}

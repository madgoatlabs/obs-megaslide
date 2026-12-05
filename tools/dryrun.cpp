// Standalone dry-run for the C++ sequencer core -- prints the slide order in the
// SAME format as harness/sequencer.py so the two can be diffed. libobs-free.
//
// build:  clang++ -std=c++17 -I../src dryrun.cpp -o dryrun
// run:    ./dryrun <root> [--ticks N] [--deterministic] [--seed S]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "sequencer.hpp"

namespace fs = std::filesystem;

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <root> [--ticks N] [--deterministic] [--seed S]\n", argv[0]);
        return 2;
    }
    std::string root = argv[1];
    int ticks = 30;
    unsigned seed = 0;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--ticks") && i + 1 < argc) ticks = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--deterministic")) mega::DETERMINISTIC = true;
        else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) seed = (unsigned)std::atoi(argv[++i]);
    }
    mega::RNG.seed(seed);

    mega::Registry registry;
    mega::Warnings warnings;
    auto rootnode = mega::build(root, registry, warnings);
    fs::path rootbase = rootnode->path;

    int slot = 0;
    for (int tick = 1; tick <= ticks; ++tick) {
        auto images = rootnode->next_slide();
        if (images.empty()) {
            std::printf("[tick %3d] (nothing to show)\n", tick);
            continue;
        }
        bool burst = images.size() > 1;
        for (size_t i = 0; i < images.size(); ++i) {
            ++slot;
            std::error_code ec;
            std::string rel = fs::relative(images[i], rootbase, ec).string();
            char tag[64];
            if (burst) {
                std::snprintf(tag, sizeof(tag), "tick %3d  burst %zu/%zu", tick, i + 1, images.size());
            } else {
                std::snprintf(tag, sizeof(tag), "tick %3d", tick);
            }
            std::printf("[%-22s] slot %3d  %s\n", tag, slot, rel.c_str());
        }
    }

    for (auto &w : warnings) std::fprintf(stderr, "  ! %s\n", w.c_str());
    return 0;
}

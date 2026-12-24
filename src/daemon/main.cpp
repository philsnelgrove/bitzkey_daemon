// bitzkey_daemon: one Bitzkey world, run as a service, its interface served as a web page.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

#include "core/GpuBrains.hpp"
#include "core/Rules.hpp"
#include "core/Simulation.hpp"
#include "core/WorldFile.hpp"
#include "daemon/Api.hpp"
#include "daemon/Config.hpp"
#include "daemon/World.hpp"

using namespace bitzkey;
using namespace bitzkey::daemon;

namespace {
httplib::Server* running = nullptr;

// Memory free for new use, swap included, in bytes, where the system says (Linux); nullopt elsewhere. Swap counts:
// a save into swap is slow and makes the machine sluggish, but it is a save, and the daemon is not killed for it.
std::optional<std::uint64_t> memory_available() {
    std::ifstream info("/proc/meminfo");
    std::string key;
    std::uint64_t kb = 0;
    std::string unit;
    std::optional<std::uint64_t> available, swap;
    while (info >> key >> kb) {
        if (key == "MemAvailable:") available = kb * 1024;
        else if (key == "SwapFree:") swap = kb * 1024;
        std::getline(info, unit);  // the unit, where there is one
    }
    if (!available) return std::nullopt;
    return *available + swap.value_or(0);
}

extern "C" void stop(int) {
    if (running) running->stop();  // the world closes as main returns
}
}  // namespace

int main(int argc, char** argv) {
    Config config;
    config.data_dir = default_data_dir();
    std::string message;
    if (!parse_arguments(std::vector<std::string>(argv + 1, argv + argc), config, message)) {
        const bool asked = message.rfind("bitzkey_daemon", 0) == 0;  // --help or --version
        (asked ? std::cout : std::cerr) << message;
        return asked ? 0 : 2;
    }
    try {
        remove_stale_histories();  // left behind by an earlier version's runs
        // Think on the GPU where there is one, unless told otherwise; before the rules' defaults are taken.
        const bool gpu = config.gpu.value_or(true) && gpu::available();
        USE_GPU = gpu ? 1 : 0;
        if (config.gpu.value_or(false) && !gpu) std::cerr << "bitzkey_daemon: no GPU found; thinking on the CPU\n";
        rules::defaults();

        // The world as the daemon last stopped, carried on, and kept again as it stops: deploys and restarts lose nothing.
        const auto kept = config.data_dir / "worlds" / ("autosave" + std::string(WORLD_SUFFIX));
        Simulation::Settings first;  // a new world, and the setup's starting values: with the sea, as the desktop's
        first.width = DEFAULT_WIDTH;
        first.height = DEFAULT_HEIGHT;
        first.ocean = DEFAULT_OCEAN;
        World world(first, !config.start_paused && !std::filesystem::exists(kept), config.data_dir);
        try {
            if (world.resume(kept, !config.start_paused)) {
                auto lock = world.lock();
                std::cout << "bitzkey_daemon: carrying on the world kept at turn " << world.simulation().turn() << std::endl;
            }
        } catch (const std::exception& error) {  // a fresh world rather than none
            std::cerr << "bitzkey_daemon: couldn't carry on the kept world (" << error.what() << "); starting afresh\n";
            auto lock = world.lock();
            world.play(!config.start_paused);
        }
        httplib::Server server;
        install_routes(server, world, config.web_dir);
        if (!server.bind_to_port(config.host, config.port)) {
            std::cerr << "bitzkey_daemon: can't listen on " << config.host << ":" << config.port << "\n";
            return 1;
        }
        running = &server;
        std::signal(SIGINT, stop);
        std::signal(SIGTERM, stop);
        std::cout << "bitzkey_daemon " << BITZKEY_VERSION << ": serving http://" << config.host << ":" << config.port
                  << "/  (data in " << config.data_dir.string() << ")" << std::endl;
        {
            auto lock = world.lock();
            if (!world.simulation().gpu_status().empty()) std::cout << "  " << world.simulation().gpu_status() << std::endl;
        }
        world.worker().resume();  // a worker when it last stopped: a worker again

        // Kept now and then as it runs, not only as it stops: a crash, a power cut or a stop killed for taking too long
        // (a big world's save can) then loses hours, not days. Saving copies the whole world in memory first, so a save
        // is skipped, and said so, when less than one and a half times the last kept world is free, memory and swap together: better a late save
        // than the daemon killed for want of memory.
        std::mutex keeper_mutex;
        std::condition_variable keeper_wake;
        bool keeper_done = false;
        std::thread keeper;
        if (config.keep_every > 0) {
            const auto every = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::duration<double, std::ratio<3600>>(config.keep_every));
            keeper = std::thread([&] {
                std::unique_lock wait(keeper_mutex);
                while (!keeper_wake.wait_for(wait, every, [&] { return keeper_done; })) {
                    wait.unlock();
                    try {
                        std::error_code missing;
                        const auto last = std::filesystem::file_size(kept, missing);
                        const auto free = memory_available();
                        if (!missing && free && *free < last + last / 2) {
                            std::cout << "bitzkey_daemon: not keeping the world now: " << *free / (1u << 20) << " MB free (memory and swap), about "
                                      << (last + last / 2) / (1u << 20) << " MB needed" << std::endl;
                        } else {
                            world.keep(kept);
                            auto lock = world.lock();
                            std::cout << "bitzkey_daemon: kept the world at turn " << world.simulation().turn() << std::endl;
                        }
                    } catch (const std::exception& error) {
                        std::cerr << "bitzkey_daemon: couldn't keep the world: " << error.what() << "\n";
                    }
                    wait.lock();
                }
            });
        }
        server.listen_after_bind();
        running = nullptr;
        {
            std::lock_guard done(keeper_mutex);
            keeper_done = true;
        }
        keeper_wake.notify_all();
        if (keeper.joinable()) keeper.join();  // a save under way finishes before the last one
        std::cout << "bitzkey_daemon: stopping" << std::endl;
        if (world.worker().on()) {  // its brains handed back to its main service first, while it waits
            std::cout << "bitzkey_daemon: handing the brains back to the main service" << std::endl;
            world.worker().stop(false, std::chrono::seconds(20));
        }
        try {
            world.keep(kept);
            std::cout << "bitzkey_daemon: kept the world, to carry on when it next starts" << std::endl;
        } catch (const std::exception& error) {
            std::cerr << "bitzkey_daemon: couldn't keep the world: " << error.what() << "\n";
        }
    } catch (const std::exception& error) {
        std::cerr << "bitzkey_daemon: " << error.what() << "\n";
        return 1;
    }
    return 0;
}

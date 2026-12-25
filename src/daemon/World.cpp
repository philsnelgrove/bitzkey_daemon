#include "daemon/World.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <fstream>
#include <iterator>
#include <stdexcept>

#include "core/WorldFile.hpp"

namespace bitzkey::daemon {

namespace {
// How long after a viewer last looked the world keeps making snapshots for them.
constexpr auto SNAPSHOT_INTEREST = std::chrono::seconds(60);
}  // namespace

namespace {
constexpr auto MAX_TURN_SLICE = std::chrono::milliseconds(25);  // at full speed, the longest the lock is held at once

// A new world's settings, its plants given their head start (PREGROWTH_TURNS).
Simulation::Settings head_started(Simulation::Settings settings) {
    settings.pregrowth = PREGROWTH_TURNS;
    return settings;
}
}

World::World(Simulation::Settings settings, bool playing, const std::filesystem::path& data_dir)
    : pool_(std::make_unique<Pool>(data_dir / "workers.json")), worker_(std::make_unique<Worker>(data_dir / "worker.json")),
      simulation_(std::make_unique<Simulation>(head_started(settings))), settings_(head_started(std::move(settings))),
      probe_([this](const std::function<void(Simulation&)>& look) {
          auto held = lock();
          look(*simulation_);
      }),
      playing_(playing) {
    paths_ = {data_dir / "catalog.json", data_dir / "exports", data_dir / "reports", data_dir / "worlds"};
    std::filesystem::create_directories(data_dir);
    adopt_pool();
    thread_ = std::thread([this] { run(); });
}

void World::adopt_pool() {
    pool_->adopt(*simulation_);
    simulation_->on_turn = [this](const Simulation& turned) { probe_.after_turn(turned); };  // watched tracks follow it
    probe_.on_rules = [this] {  // its restarts keep them, and the page sees them
        rules_ = rules::changed(rules::current());
        ++version_;
    };
    touch();
}

World::~World() {
    stopping_ = true;
    snapshot_changed_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void World::set_publisher(Publisher publisher) {
    std::lock_guard lock(mutex_);
    publisher_ = std::move(publisher);
}

std::optional<World::Snapshot> World::fresh_snapshot() {
    std::lock_guard lock(snapshot_mutex_);
    if (!snapshot_.state || snapshot_.version != version_) return std::nullopt;
    return snapshot_;
}

World::Snapshot World::next_snapshot(std::uint64_t after, std::chrono::milliseconds limit) {
    viewed();
    std::unique_lock lock(snapshot_mutex_);
    snapshot_changed_.wait_for(lock, limit, [&] { return stopping_ || (snapshot_.state && snapshot_.version > after); });
    return snapshot_;
}

void World::publish() {
    // Only while viewed lately: a world nobody watches isn't packed up every turn.
    const auto since = std::chrono::steady_clock::now().time_since_epoch() - std::chrono::steady_clock::duration(last_viewed_.load());
    if (!publisher_ || since > SNAPSHOT_INTEREST) return;
    {
        std::lock_guard lock(snapshot_mutex_);
        if (snapshot_.state && snapshot_.version == version_) return;
    }
    Snapshot made = publisher_(*this);
    made.version = version_;
    {
        std::lock_guard lock(snapshot_mutex_);
        snapshot_ = std::move(made);
    }
    snapshot_changed_.notify_all();
}

void World::play(bool on) {
    playing_ = on && !simulation_->ended() && !worker_->on();
    touch();
}

void World::set_speed(int speed) {
    speed_ = std::max(0, std::min(static_cast<int>(TURN_INTERVALS.size()) - 1, speed));
    touch();
}

bool World::step() {
    playing_ = false;
    const int before = simulation_->turn();
    simulation_->advance();
    touch();
    return simulation_->turn() != before;
}

void World::new_world(Simulation::Settings settings, rules::Values rules) {
    rules::apply(rules);  // the advanced rules hold for this world and its restarts
    settings = head_started(std::move(settings));
    auto made = std::make_unique<Simulation>(settings);  // may throw, leaving the present world as it is
    simulation_ = std::move(made);
    settings_ = std::move(settings);
    rules_ = std::move(rules);
    playing_ = true;
    ++world_number_;
    adopt_pool();
}

void World::restart() { new_world(settings_, rules_); }

void World::load_world(std::unique_ptr<Simulation> loaded) {
    simulation_ = std::move(loaded);
    rules_ = rules::changed(rules::current());  // the rules it brought, which its restarts keep
    playing_ = false;
    ++world_number_;
    adopt_pool();
}

int World::keep(const std::filesystem::path& path) {
    std::filesystem::create_directories(path.parent_path());
    auto partial = path;
    partial += ".partial";
    int turn = 0;
    {
        // Written straight to the file as it is made, its numbers spilled to disk meanwhile, not first built whole in
        // memory: a big world's save then needs little more memory than the world. The world waits while it is written.
        std::lock_guard lock(mutex_);
        try {
            WorldFile::save(*simulation_, partial);
        } catch (const std::exception& error) {
            throw std::runtime_error("couldn't write " + partial.string() + ": " + error.what());
        }
        turn = simulation_->turn();
    }
    std::filesystem::rename(partial, path);  // a save cut short leaves the last one whole
    return turn;
}

bool World::resume(const std::filesystem::path& path, bool playing) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    const std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::lock_guard lock(mutex_);  // its rules become the rules, so not while the world turns
    load_world(WorldFile::from_bytes(data));
    play(playing);
    return true;
}

void World::change_rules(rules::Values rules) {
    playing_ = false;
    rules::apply(rules);
    simulation_->rules_changed();
    rules_ = std::move(rules);
    ++version_;
}

void World::run() {
    using Clock = std::chrono::steady_clock;
    auto last_turn = Clock::now();
    while (!stopping_) {
        while (waiting_ > 0 && !stopping_) std::this_thread::sleep_for(std::chrono::microseconds(200));  // viewers first
        bool busy = false;
        try {
            std::lock_guard lock(mutex_);
            if (worker_->on()) playing_ = false;  // a worker thinks for another's world, not its own
            if (pool_->bound()) pool_->tend(*simulation_);
            if (playing_ && !simulation_->ended()) {
                const double interval = TURN_INTERVALS[static_cast<std::size_t>(speed_)];
                const auto now = Clock::now();
                if (interval <= 0) {  // as fast as possible, in slices, letting viewers in between
                    const auto start = now;
                    do {
                        simulation_->advance();
                    } while (!simulation_->ended() && Clock::now() - start < MAX_TURN_SLICE);
                    ++version_;
                    busy = true;
                } else if (std::chrono::duration<double>(now - last_turn).count() >= interval) {
                    simulation_->advance();
                    last_turn = now;
                    ++version_;
                }
                if (simulation_->ended()) {  // the run is over: it stops there, and viewers show its graph
                    playing_ = false;
                    ++version_;
                }
            }
            publish();  // for viewers, without the lock
        } catch (const std::exception& error) {  // the world pauses, and the daemon keeps serving it, rather than stop
            std::fprintf(stderr, "bitzkey_daemon: the world paused at turn %d: %s\n", simulation_->turn(), error.what());
            std::lock_guard lock(mutex_);
            playing_ = false;
            ++version_;
        }
        if (!busy) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        else std::this_thread::yield();
    }
}

}  // namespace bitzkey::daemon

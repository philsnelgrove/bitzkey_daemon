// Saving a world whole and loading it back: core/WorldFile.

#include <doctest/doctest.h>

#include <algorithm>
#include <stdexcept>
#include <vector>
#include <string>

#include "core/Rules.hpp"
#include "core/Simulation.hpp"
#include "core/WorldFile.hpp"

using namespace bitzkey;

TEST_CASE("a world loaded carries on exactly as it would have") {
    rules::apply(rules::current());  // the tests' own settings, held within the rules' limits as loading holds them
    Simulation world(Simulation::Settings{30, 30, 40, 5});
    for (int turn = 0; turn < 40; ++turn) world.advance();
    int skipping = 0;  // some with skips (BRAIN_SKIPS), saved and carried on as they are
    for (Bitzkey* agent : world.living()) {
        if (agent->brain && agent->brain->depth() > 1 && skipping < 3) agent->brain->start_skipping(), ++skipping;
    }
    int gened = 0;  // and some whose brain genes move their brain off intellect's shape (the open ceiling)
    for (Bitzkey* agent : world.living()) {
        if (!agent->brain || gened >= 2) continue;
        agent->dna.depth_gene = static_cast<std::int8_t>(gened == 0 ? 2 : -1), agent->dna.width_gene = static_cast<std::int8_t>(gened == 0 ? -1 : 2);
        const auto [depth, width] = brain_shape(agent->dna);
        agent->brain = std::make_shared<Brain>(agent->brain->resized(depth, width));
        agent->derive();  // its hunger, by its new brain's size
        ++gened;
    }
    const auto skipping_in = [](const Simulation& one) {
        const std::vector<Bitzkey*> living = one.living();
        return std::count_if(living.begin(), living.end(), [](const Bitzkey* agent) { return agent->brain && agent->brain->skips; });
    };
    const std::string data = WorldFile::bytes(world);
    const auto loaded = WorldFile::from_bytes(data);
    CHECK(WorldFile::bytes(*loaded) == data);  // every Bitzkey, brain, seed and tuft as it was
    CHECK(loaded->turn() == world.turn());
    CHECK(skipping_in(*loaded) == skipping_in(world));  // a birth's flip may have given some skips already
    CHECK(skipping_in(*loaded) >= skipping);
    {
        const std::vector<Bitzkey*> before = world.living(), after = loaded->living();
        REQUIRE(before.size() == after.size());
        long long genes = 0;
        for (std::size_t at = 0; at < before.size(); ++at) {
            CHECK(after[at]->dna == before[at]->dna);  // brain genes and all
            genes += before[at]->dna.depth_gene != 0;
            if (after[at]->brain) CHECK(std::pair{after[at]->brain->depth(), after[at]->brain->width()} == brain_shape(after[at]->dna));
        }
        CHECK(genes >= gened);
    }
    for (int turn = 0; turn < 30; ++turn) {
        world.advance();
        loaded->advance();
    }
    {
        std::vector<std::pair<std::string, std::string>> mine, theirs;
        Simulation::each_count(world, [&mine](const char* name, const auto& count) { mine.emplace_back(name, std::string(reinterpret_cast<const char*>(&count), sizeof count)); });
        Simulation::each_count(*loaded, [&theirs](const char* name, const auto& count) { theirs.emplace_back(name, std::string(reinterpret_cast<const char*>(&count), sizeof count)); });
        for (std::size_t at = 0; at < mine.size(); ++at) if (mine[at].second != theirs[at].second) MESSAGE("DIFFERS " << mine[at].first);
    }
    CHECK(WorldFile::bytes(*loaded) == WorldFile::bytes(world));
}

TEST_CASE("whose the wish-word an animal last heard was is saved, so it learns it as fast after a load") {
    Simulation world(Simulation::Settings{30, 30, 40, 5});
    world.advance();
    const std::vector<Bitzkey*> living = world.living();
    REQUIRE(living.size() >= 2);
    living[0]->wish_heard_group = 1, living[1]->wish_heard_group = 2;  // another dialect, another species (see DIALECT_LEARN)
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(world));
    const std::vector<Bitzkey*> after = loaded->living();
    CHECK(after[0]->wish_heard_group == 1);
    CHECK(after[1]->wish_heard_group == 2);
}

TEST_CASE("the probe's counts are saved with the world, carried on at a load, and set to zero by a reset") {
    rules::apply(rules::current());
    Simulation world(Simulation::Settings{30, 30, 60, 5});
    for (int turn = 0; turn < 60; ++turn) world.advance();
    const auto bytes_of = [](Simulation& simulation) {
        std::vector<std::string> all;
        Simulation::each_count(simulation, [&all](const char*, const auto& count) {
            all.emplace_back(reinterpret_cast<const char*>(&count), sizeof count);
        });
        return all;
    };
    const auto zero = [](const std::vector<std::string>& all) {
        return std::all_of(all.begin(), all.end(), [](const std::string& one) { return std::all_of(one.begin(), one.end(), [](char c) { return c == 0; }); });
    };
    REQUIRE_FALSE(zero(bytes_of(world)));  // something was counted
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(world));
    CHECK(bytes_of(*loaded) == bytes_of(world));  // carried on, not started again
    loaded->reset_counts();
    CHECK(zero(bytes_of(*loaded)));
    CHECK(WorldFile::from_bytes(WorldFile::bytes(*loaded))->turn() == world.turn());  // the rest of the world as it was
}

TEST_CASE("a world brings its rules, but not how this computer runs it") {
    rules::Values values = {{"CORPSE_TURNS", 60}, {"USE_GPU", 0}};
    rules::apply(values);
    Simulation world(Simulation::Settings{20, 20, 10, 2});
    const std::string data = WorldFile::bytes(world);
    rules::apply({{"USE_GPU", 1}});
    WorldFile::from_bytes(data);
    CHECK(rules::current().at("CORPSE_TURNS") == 60);
    CHECK(rules::current().at("USE_GPU") == 1);
    rules::apply({});
}

TEST_CASE("what isn't a world says so") {
    CHECK_THROWS_WITH_AS(WorldFile::from_bytes("not a world at all"), "This isn't a Bitzkey world file.", std::runtime_error);
    Simulation world(Simulation::Settings{20, 20, 10, 2});
    const std::string data = WorldFile::bytes(world);
    CHECK_THROWS_WITH_AS(WorldFile::from_bytes(std::string_view(data).substr(0, data.size() - 4)), "The world file is cut short.",
                         std::runtime_error);
}

TEST_CASE("the census forgets turns older than the graph covers") {
    const int covered = GRAPH_TURNS;
    GRAPH_TURNS = 10;
    Census census;
    std::vector<bool> forgot;
    for (int turn = 0; turn < 15; ++turn) forgot.push_back(census.record(turn, {turn}));
    GRAPH_TURNS = covered;
    CHECK(census.snapshots().front().turn == 4);
    CHECK(census.snapshots().size() == 11);
    CHECK(std::count(forgot.begin(), forgot.end(), true) == 4);
}

TEST_CASE("a world forgets the genomes and deaths from before its graph, and saves and loads from where they start") {
    rules::apply(rules::current());
    const int covered = GRAPH_TURNS;
    GRAPH_TURNS = 5;
    Simulation::Settings settings{20, 20, 30, 4};
    settings.year_length = 8;  // short lives
    Simulation world(settings);
    for (int turn = 0; turn < 10; ++turn) world.advance();
    for (const auto& agent : world.agents()) {  // the first Bitzkeys starve
        agent->hunger = 100;
        agent->health = 1e-6;
    }
    for (int turn = 0; turn < 200; ++turn) world.take_turn();  // on past the world's end
    GRAPH_TURNS = covered;
    const int start = world.census().snapshots().front().turn;
    CHECK(start == world.turn() - 5);
    CHECK(world.lineage_first() > 0);
    CHECK(!world.remembered(world.lineage_first() - 1));
    for (const Death& death : world.deaths_so_far()) CHECK(death.turn >= start);
    for (const Census::Snapshot& snapshot : world.census().snapshots()) {
        for (const int identifier : snapshot.identifiers) CHECK(world.remembered(identifier));
    }
    const std::string data = WorldFile::bytes(world);
    const auto loaded = WorldFile::from_bytes(data);
    CHECK(loaded->lineage_first() == world.lineage_first());
    CHECK(WorldFile::bytes(*loaded) == data);
}

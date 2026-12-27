// Disasters (see DROUGHT_YEARS): droughts, crevasses that fill into rivers, and tremors that close them.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "core/Brain.hpp"
#include "core/Simulation.hpp"
#include "core/WorldFile.hpp"

using namespace bitzkey;

namespace {

Dna of(Species species, Terrain terrain) { return with_terrain(encode_dna(species, {}), terrain); }

// A short year, so a crevasse fills in a few turns; and no disasters by chance.
struct ShortYear {
    int year = YEAR_LENGTH, day = DAY_LENGTH;
    double drought = DROUGHT_YEARS, crevasse = CREVASSE_YEARS, tremor = TREMOR_YEARS;
    ShortYear() {
        YEAR_LENGTH = 48;
        DROUGHT_YEARS = CREVASSE_YEARS = TREMOR_YEARS = 0.0;
    }
    ~ShortYear() {
        YEAR_LENGTH = year;
        DAY_LENGTH = day;
        DROUGHT_YEARS = drought;
        CREVASSE_YEARS = crevasse;
        TREMOR_YEARS = tremor;
    }
};

Simulation land(int population = 0) {
    Simulation::Settings settings{40, 40, population, 7};
    return Simulation(settings);
}

}  // namespace

TEST_CASE("a crevasse swallows all on it, lets only flyers in, and fills into a slow river") {
    const ShortYear year;
    Simulation world = land();
    Bitzkey& doomed = world.add_agent(of(Species::Grazer, Terrain::Terrestrial), 10, 0);  // its top row lies where asked
    Bitzkey& beside = world.add_agent(of(Species::Grazer, Terrain::Terrestrial), 20, 5);
    const Simulation::Disaster& opened = world.open_crevasse(10, 0, 40);
    CHECK(opened.kind == "crevasse");
    CHECK(opened.length == 40);
    CHECK(opened.squares >= 40);  // a square a row at least, more where it steps aside
    CHECK(opened.lost == 1);
    CHECK_FALSE(doomed.alive());
    CHECK(beside.alive());
    CHECK(world.crevasse_at(10, 0));
    CHECK_FALSE(world.suits(Terrain::Terrestrial, {10, 0}));
    CHECK(world.suits(Terrain::Avian, {10, 0}));
    CHECK(world.grass_at(10, 0) == 0);
    // Every row is cut.
    for (int y = 0; y < world.height(); ++y) {
        int across = 0;
        for (int x = 0; x < world.width(); ++x) across += world.rift_at(x, y);
        CHECK(across >= 1);
    }
    for (int turn = 0; turn < YEAR_LENGTH; ++turn) world.take_turn();
    CHECK(world.river_at(10, 0));
    CHECK(world.suits(Terrain::Terrestrial, {10, 0}));
    CHECK_FALSE(world.suits(Terrain::Aquatic, {10, 0}));
    CHECK(world.slowness(10, 0) == RIVER_SLOW);
}

TEST_CASE("a river waters hot land beside it as the sea does") {
    const ShortYear year;
    Simulation world = land();
    int hot = -1;
    for (int y = 0; y < world.height() && hot < 0; ++y) hot = zone_temperature(y, world.height()) == Hot ? y : -1;
    REQUIRE(hot >= 0);
    CHECK_FALSE(world.watered(13, hot));
    world.open_crevasse(10, 0, 40);
    for (int turn = 0; turn <= YEAR_LENGTH; ++turn) world.take_turn();  // a river from the turn it fills, its banks watered from the next
    int watered = 0;
    for (int x = 0; x < world.width(); ++x) watered += world.watered(x, hot);
    CHECK(watered > 0);
}

TEST_CASE("a tremor closes every crevasse and river on all in it, and fells its share of trees within a day") {
    const ShortYear year;
    Simulation world = land();
    world.open_crevasse(10, 0, 40);
    for (int turn = 0; turn < YEAR_LENGTH; ++turn) world.take_turn();
    REQUIRE(world.river_at(10, 0));
    Bitzkey& swimmer = world.add_agent(of(Species::Grazer, Terrain::Terrestrial), 10, 0);
    int plants = 0;
    for (int x = 25; x < 35; ++x) {
        world.add_agent(of(Species::Plant, Terrain::Terrestrial), x, 20);
        ++plants;
    }
    const auto alive_plants = [&] {
        int count = 0;
        for (const Bitzkey* agent : world.living()) count += agent->species == Species::Plant;
        return count;
    };
    const int before = alive_plants();
    const int squares = world.rift_squares();
    const Simulation::Disaster& quake = world.tremor(0.5);
    CHECK(quake.closed == squares);
    CHECK(quake.lost == 1);
    CHECK_FALSE(swimmer.alive());
    CHECK(world.rift_squares() == 0);
    CHECK_FALSE(world.rift_at(10, 0));
    for (int turn = 0; turn < DAY_LENGTH; ++turn) world.take_turn();
    const int fell = world.disasters().back().plants;  // its share, less any that died some other way first
    CHECK(fell > 0);
    CHECK(fell <= before / 2 + 1);
    CHECK(alive_plants() <= before - fell);
}

TEST_CASE("a drought lasts a month and parches only dry land: its share of the grass there, seeds wait, plants wither") {
    const ShortYear year;
    Simulation world = land();
    Simulation rained = land();  // the same world with no drought, to measure against
    const int month = std::max(1, YEAR_LENGTH / 12);  // the world sets the year from its settings
    for (int x = 0; x < 20; ++x) {
        world.add_agent(of(Species::Plant, Terrain::Terrestrial), x * 2, 20);
        rained.add_agent(of(Species::Plant, Terrain::Terrestrial), x * 2, 20);
    }
    int dry_plants = 0;
    for (const Bitzkey* agent : world.living()) dry_plants += agent->species == Species::Plant && !world.near_water(agent->x, agent->y);
    const int start = world.turn();
    const Simulation::Disaster& drought = world.start_drought(0.9);
    CHECK(drought.share == doctest::Approx(0.9));
    CHECK(world.drought_ends() == start + month);
    CHECK(world.drought_share() == doctest::Approx(0.9));
    const int doomed = world.drought_doomed();
    CHECK(std::abs(doomed - dry_plants * 0.9) <= 0.5);  // only those on dry land
    world.clear_grass();
    rained.clear_grass();
    for (int turn = 0; turn < month; ++turn) {
        world.take_turn();
        rained.take_turn();
    }
    CHECK_FALSE(world.in_drought());
    CHECK(world.drought_share() == 0.0);
    const auto dry_grass = [](const Simulation& on) {
        int tufts = 0;
        for (int y = 0; y < on.height(); ++y) {
            for (int x = 0; x < on.width(); ++x) tufts += on.near_water(x, y) ? 0 : on.grass_at(x, y);
        }
        return tufts;
    };
    CHECK(dry_grass(rained) > 0);
    CHECK(dry_grass(world) < dry_grass(rained) / 3);  // about a tenth grew
    CHECK(world.disasters().back().plants > 0);  // its share, less any that died some other way first
    CHECK(world.disasters().back().plants <= doomed);
    CHECK(world.drought_doomed() == 0);  // all within the month
    const int before = dry_grass(world);
    for (int turn = 0; turn < 10; ++turn) world.take_turn();
    CHECK(dry_grass(world) > before);  // and it grows again
}

TEST_CASE("disasters refuse a share out of bounds") {
    const ShortYear year;
    Simulation world = land();
    CHECK_THROWS_AS(world.start_drought(0.95), std::invalid_argument);
    CHECK_THROWS_AS(world.tremor(0.05), std::invalid_argument);
    CHECK_THROWS_AS(world.open_crevasse(1, 99), std::invalid_argument);
    CHECK(world.disasters().empty());
}

TEST_CASE("crevasses, rivers and a drought are saved with the world") {
    const ShortYear year;
    Simulation world = land();
    world.add_agent(of(Species::Plant, Terrain::Terrestrial), 30, 30);
    world.open_crevasse(5, 3, 20);
    world.start_drought(0.5);
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(world));
    CHECK(loaded->rift_squares() == world.rift_squares());
    CHECK(loaded->crevasse_at(5, 3));
    CHECK(loaded->drought_ends() == world.drought_ends());
    CHECK(loaded->drought_doomed() == world.drought_doomed());
    REQUIRE(loaded->disasters().size() == 2);
    CHECK(loaded->disasters()[0].kind == "crevasse");
    CHECK(loaded->disasters()[0].squares == world.disasters()[0].squares);
    CHECK(loaded->disasters()[1].share == doctest::Approx(0.5));
}

TEST_CASE("a disaster left to chance draws apart from the world's own draws, the same each time") {
    const ShortYear year;
    Simulation first = land(), second = land();
    const Simulation::Disaster a = first.open_crevasse(), b = second.open_crevasse();
    CHECK(a.x == b.x);
    CHECK(a.y == b.y);
    CHECK(a.length == b.length);
    CHECK(a.length >= first.height() / 4);
    CHECK(first.digest() == second.digest());
}

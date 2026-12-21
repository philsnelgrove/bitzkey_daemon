// The simulation's rules, ported from the Python tests' key cases.

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <numeric>
#include <set>

#include "core/PyFormat.hpp"
#include <nlohmann/json.hpp>

#include "core/Exchange.hpp"
#include "core/Insights.hpp"
#include "core/Simulation.hpp"
#include "core/WorldFile.hpp"

using namespace bitzkey;

namespace {

// The tests were written before the dark dimmed sight: they see as in their own hours unless one says otherwise.
const bool unhindered_sight = (OFF_HOURS_SIGHT = 1.0, true);

Simulation world(int size = 12, int seed = 3) {
    Simulation simulation(Simulation::Settings{size, size, 0, static_cast<std::uint64_t>(seed)});
    simulation.clear_grass();
    return simulation;
}

// A genome with some of its dot and ring bits flipped, and of its social background.
Dna flipped(Dna dna, std::uint64_t bits, std::uint32_t social = 0) { return {dna.bits ^ bits, dna.social ^ social}; }

}  // namespace

// Grazers' infancy and gestation as long as other animals', for tests of the rule for all of them; restored after.
struct GrazersAsOthers {
    double infancy = GRAZER_INFANCY, gestation = GRAZER_GESTATION;
    GrazersAsOthers() { GRAZER_INFANCY = GRAZER_GESTATION = 1.0; }
    ~GrazersAsOthers() {
        GRAZER_INFANCY = infancy;
        GRAZER_GESTATION = gestation;
    }
};

TEST_CASE("a seeded world replays exactly") {
    Simulation first(Simulation::Settings{40, 40, 60, 11});
    Simulation second(Simulation::Settings{40, 40, 60, 11});
    for (int turn = 0; turn < 40; ++turn) {
        first.advance();
        second.advance();
    }
    REQUIRE(first.agents().size() == second.agents().size());
    for (std::size_t index = 0; index < first.agents().size(); ++index) {
        CHECK(first.agents()[index]->hunger == second.agents()[index]->hunger);
        CHECK(first.agents()[index]->x == second.agents()[index]->x);
    }
}

TEST_CASE("random populations spawn in groups sharing a genome: grazers by Grazer group, the rest three to five") {
    BIOME_GROUPS = 0;  // the population alone, without the biomes' groups
    for (const int population : {3, 7, 90, 101}) {
        Simulation simulation(Simulation::Settings{50, 50, population, static_cast<std::uint64_t>(population)});
        std::map<Dna, int> groups;
        std::map<Species, int> kinds;
        for (const auto& agent : simulation.agents()) {
            groups[agent->dna] += 1;
            kinds[agent->species] += 1;
        }
        INFO("population " << population << ": plants " << kinds[Species::Plant] << ", grazers " << kinds[Species::Grazer]
                           << ", omnivores " << kinds[Species::Omnivore] << ", predators " << kinds[Species::Predator]);
        CHECK(static_cast<int>(simulation.agents().size()) <= population);  // each where there is room: a large group may run out
        CHECK(static_cast<int>(simulation.agents().size()) >= population - std::max(5, population / 10));  // the draws shift with the brain's shape
        for (const auto& [dna, count] : groups) {
            const bool grazers = static_cast<Species>(decode_body(dna)[SpeciesTrait]) == Species::Grazer;
            if (grazers) CHECK(count <= GRAZER_SPAWN_GROUP + 2);  // or the rest, rather than leave a group too small
            else if (decode_body(dna)[SpeciesTrait] != 0) CHECK(count <= 5);  // plants may share a genome between groups
        }
    }
    BIOME_GROUPS = 2;
}

TEST_CASE("bodies set health pools, metabolism, stomachs and lifespans") {
    Simulation simulation = world();
    const Bitzkey& small = simulation.add_agent(encode_dna(Species::Grazer), 1, 1);
    const Bitzkey& large = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 2, 2);
    CHECK(small.max_health == 60);
    CHECK(large.max_health == 150);
    CHECK(small.metabolism == doctest::Approx(1.6));
    CHECK(large.metabolism == doctest::Approx(0.6));
    CHECK(small.stomach == doctest::Approx(0.5));
    CHECK(large.stomach == doctest::Approx(2.0));
    CHECK(small.lifespan == doctest::Approx(3 * 360));    // three years
    CHECK(large.lifespan == doctest::Approx(30 * 360));   // thirty years
    // fifteen years halfway between, rising steadily either side
    CHECK(simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 4, 4).lifespan == doctest::Approx((3 + 12 * 6.0 / 7) * 360));
    CHECK(simulation.add_agent(encode_dna(Species::Grazer, {{"size", 4}}), 5, 5).lifespan == doctest::Approx((15 + 15 * 1.0 / 7) * 360));
    CHECK(small.steps == 2);  // grazers move half as far again, rounded up
    const Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"speed", 7}}), 3, 3);
    CHECK(predator.steps == 4);
}

TEST_CASE("litters: small bodies and a high litter trait make more young, for every species alike") {
    const std::array<std::pair<int, int>, 2> fecund = {std::pair{7, 0}, std::pair{7, 0}};
    const std::array<std::pair<int, int>, 2> sparse = {std::pair{0, 7}, std::pair{0, 7}};
    CHECK(litter_size(fecund) == 12);  // twice the usual, for the smallest
    CHECK(litter_size(sparse) == 1);
    const double small_litters = SMALL_LITTERS;
    SMALL_LITTERS = 1.0;
    CHECK(litter_size(fecund) == 6);
    SMALL_LITTERS = small_litters;
}

TEST_CASE("the mother carries her young for a gestation set by her size, then gives birth around her") {
    const GrazersAsOthers as_others;  // the rule for all animals, grazers among them
    CHECK(std::vector<int>{gestation(0), gestation(1), gestation(4), gestation(7)} == std::vector<int>{10, 16, 33, 50});
    const double damage = CLIMATE_DAMAGE;
    CLIMATE_DAMAGE = 0;
    const double newborn_food = NEWBORN_FOOD;
    NEWBORN_FOOD = 0;  // the full litter, whatever energy is given
    const double plants_per_grazer = PLANTS_PER_GRAZER;
    PLANTS_PER_GRAZER = 0;  // no plants about: breeding left to the rest
    Simulation::Settings settings{30, 30, 0, 3};
    settings.body_mutation = 0;  // the young the size of their parents
    Simulation simulation(settings);
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}});  // the smallest: ten turns, twelve young
    Bitzkey& first = simulation.add_agent(dna, 15, 15);
    Bitzkey& second = simulation.add_agent(dna, 15, 16);
    simulation.index_cells();
    simulation.breed(first, second);
    CHECK((first.womb.size() == 12 && first.due_turn == 10 && simulation.agents().size() == 2));
    CHECK(second.womb.empty());  // the parent that chose to breed carries them
    CHECK_FALSE(first.can_breed());
    simulation.give_birth(first);
    CHECK((simulation.agents().size() == 14 && first.womb.empty() && !first.due_turn));
    int at_home = 0;
    for (std::size_t index = 2; index < simulation.agents().size(); ++index) {
        const Bitzkey& child = *simulation.agents()[index];
        const int reach = std::max(std::abs(child.x - first.x), std::abs(child.y - first.y));
        CHECK((reach <= BIRTH_REACH && child.generation == 1));
        at_home += reach == 0;
    }
    CHECK(at_home == 9);  // her own square first: nine more of the smallest fit beside her
    simulation.die(first, "killed");
    CLIMATE_DAMAGE = damage;
    NEWBORN_FOOD = newborn_food;
    PLANTS_PER_GRAZER = plants_per_grazer;
}

TEST_CASE("young die with the mother carrying them") {
    Simulation simulation(Simulation::Settings{12, 12, 0, 3});
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}});
    Bitzkey& first = simulation.add_agent(dna, 5, 5);
    Bitzkey& second = simulation.add_agent(dna, 5, 6);
    simulation.index_cells();
    simulation.breed(first, second);
    CHECK_FALSE(first.womb.empty());
    simulation.die(first, "killed");
    CHECK((first.womb.empty() && !first.due_turn && simulation.agents().size() == 2));
}

TEST_CASE("size counts strongly in strength and toughness, and plants' thorns come from weapons") {
    Simulation simulation = world();
    const Bitzkey& target = simulation.add_agent(encode_dna(Species::Grazer), 1, 1);
    const Bitzkey& brute = simulation.add_agent(encode_dna(Species::Predator, {{"strength", 7}}), 2, 2);
    const Bitzkey& giant = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}}), 3, 3);
    CHECK(Simulation::damage(giant, target) == doctest::Approx(Simulation::damage(brute, target)));
    const Bitzkey& thorny = simulation.add_agent(encode_dna(Species::Plant, {{"weapons", 4}, {"strength", 0}}), 5, 5);
    const Bitzkey& strong = simulation.add_agent(encode_dna(Species::Plant, {{"weapons", 4}, {"strength", 7}}), 6, 6);
    CHECK(Simulation::damage(thorny, target) == Simulation::damage(strong, target));
    const Bitzkey& full = simulation.add_agent(encode_dna(Species::Plant, {{"weapons", 7}, {"size", 7}}), 7, 7);
    CHECK(Simulation::damage(full, target) == doctest::Approx(15));
}

TEST_CASE("loyalty draws an animal to its herd") {
    std::array<double, 2> odds{};
    for (const int loyal : {0, 1}) {
        Simulation simulation = world();
        Bitzkey& loner = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 1}}), 2, 2);
        simulation.add_agent(loner.dna, 6, 2);  // four cells off: far enough from its herd to herd
        simulation.index_cells();
        loner.mind[Loyalty] = 7.0 * loyal;
        simulation.think(loner);
        odds[static_cast<std::size_t>(loyal)] = loner.odds[Herd];
    }
    CHECK(odds[1] > odds[0]);
}

TEST_CASE("the most dominant willing partner is chosen, and crowding troubles the dominant less") {
    Simulation simulation = world();
    for (int x = 0; x < 12; ++x) {
        for (int y = 0; y < 12; ++y) simulation.grass_cell(x, y) = 3;
    }
    Bitzkey& suitor = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    Bitzkey& first = simulation.add_agent(suitor.dna, 5, 6);
    Bitzkey& second = simulation.add_agent(suitor.dna, 6, 5);
    simulation.index_cells();
    for (Bitzkey* dominant : {&first, &second}) {
        first.mind[Dominance] = second.mind[Dominance] = 0.0;
        dominant->mind[Dominance] = 7.0;
        CHECK(simulation.sense(suitor).situation.mate == dominant);
    }
    Simulation::Situation crowded;
    crowded.rivalry = 1.0;
    std::array<double, 2> comfort{};
    for (const int dominant : {0, 1}) {
        suitor.mind[Dominance] = 7.0 * dominant;
        comfort[static_cast<std::size_t>(dominant)] = simulation.comfort(suitor, crowded);
    }
    CHECK(comfort[0] == doctest::Approx(3 * comfort[1]));  // 1.5 times the unease, against half
}

TEST_CASE("trust sets how far off an alert is heeded and how much is taken in") {
    Simulation simulation = world();
    Bitzkey& lookout = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 2, 2);
    Bitzkey& near = simulation.add_agent(lookout.dna, 3, 2);
    Bitzkey& far = simulation.add_agent(lookout.dna, 2, 9);  // seven cells off
    const Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator), 9, 9);
    near.mind[Trust] = far.mind[Trust] = 1.0;  // heeds herd-mates up to twice its sight times 1/7 off: 6.6 cells
    simulation.index_cells();
    simulation.alert(lookout, hunter);
    CHECK(near.alarm == hunter.identifier);
    CHECK_FALSE(far.alarm.has_value());

    const Dna bright = encode_dna(Species::Grazer, {{"empathy", 7}, {"intellect", 7}, {"sight", 1}, {"trust", 7}});
    Bitzkey& actor = simulation.add_agent(bright, 8, 2);
    actor.has_last_senses = true;
    Bitzkey& watcher = simulation.add_agent(bright, 8, 4);
    simulation.index_cells();
    simulation.witness(actor, -1.0);
    CHECK(watcher.reward == doctest::Approx(-SOCIAL_MOOD * 1.5));  // half as much again
}

TEST_CASE("kinship shuns herd-mates and partners of another social background") {
    Simulation simulation = world();
    Bitzkey& clannish = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    const Bitzkey& stranger = simulation.add_agent(flipped(clannish.dna, 0, 0xFE000000U), 5, 6);  // its social background a quarter apart
    clannish.mind[Kinship] = 7.0;
    CHECK_FALSE(Simulation::willing(clannish, stranger));
    CHECK_FALSE(simulation.herd_mate(clannish, stranger));
    clannish.mind[Tolerance] = 7.0;  // tolerance widens it
    CHECK(Simulation::willing(clannish, stranger));
    clannish.mind[Tolerance] = clannish.mind[Kinship] = 0.0;
    CHECK(Simulation::willing(clannish, stranger));
}

TEST_CASE("the arena keeps only the first outside things in its order") {
    Simulation simulation = world();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    simulation.add_agent(encode_dna(Species::Predator), 5, 7);
    simulation.grass_cell(5, 6) = 1;
    simulation.index_cells();
    const double habituation = HABITUATION;
    HABITUATION = 0.0;  // the same senses twice, not got used to
    const Senses plain = simulation.sense(grazer).senses;
    REQUIRE(plain[SenseGrassCloseness] > 0.0);
    REQUIRE(plain[SenseThreatCloseness] > 0.0);
    const double saved = ARENA_THINGS;
    ARENA_THINGS = 1;  // grass alone
    const Senses arena = simulation.sense(grazer).senses;
    ARENA_THINGS = saved;
    HABITUATION = habituation;
    CHECK(arena[SenseGrassCloseness] == plain[SenseGrassCloseness]);
    CHECK(arena[SenseThreatCloseness] == 0.0);
}

TEST_CASE("an animal gets used to what lingers, and a newcomer stands out") {
    Simulation simulation = world();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    simulation.grass_cell(5, 6) = 1;
    simulation.index_cells();
    const double first = simulation.sense(grazer).senses[SenseGrassCloseness];
    REQUIRE(first > 0.0);
    double later = first;
    for (int turn = 0; turn < 60; ++turn) later = simulation.sense(grazer).senses[SenseGrassCloseness];
    CHECK(later < first * 0.5);                                  // the grass, always there, has faded
    CHECK(later >= (1.0 - HABITUATION) * first - 1e-6);           // but never wholly
    simulation.add_agent(encode_dna(Species::Predator), 5, 7);
    simulation.index_cells();
    CHECK(simulation.sense(grazer).senses[SenseThreatCloseness] > later);  // the hunter, new, at full
}

TEST_CASE("struck soon after calling, an animal's call is taught the harm") {
    Simulation simulation = world();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    simulation.index_cells();
    const Senses senses = simulation.sense(grazer).senses;
    grazer.call = FirstCall;
    grazer.sounds = {-1, -1};
    Simulation::keep_habit(grazer, senses);  // the call remembered as it sensed it
    const int output = call_output(FirstCall);
    const double floor = LEARNING_FLOOR;
    LEARNING_FLOOR = 1.0;  // one that learns, whatever the tests' rules
    const double call_harm = CALL_HARM;
    CALL_HARM = 3.0;  // a harm well below what any fresh brain values a call at, so the lesson can only lower it
    const double before = grazer.brain->values(senses)[output];
    grazer.voiced_turn = simulation.turn();
    grazer.struck_turn = simulation.turn() + 2;  // soon after
    simulation.teach_call_harm(grazer);
    const double after = grazer.brain->values(senses)[output];
    CHECK(after < before);
    simulation.teach_call_harm(grazer);  // the same strike teaches once
    CHECK(grazer.brain->values(senses)[output] == after);
    grazer.struck_turn = simulation.turn() + CALL_HARM_TURNS + 1;  // struck too long after it called: nothing
    simulation.teach_call_harm(grazer);
    CHECK(grazer.brain->values(senses)[output] == after);
    LEARNING_FLOOR = floor;
    CALL_HARM = call_harm;
}
TEST_CASE("a parent that has come to prefer quiet hushes its calling young, one that has not leaves it be") {
    GrazersAsOthers infancy;  // grazers with a childhood
    const double feeble_youth = FEEBLE_YOUTH, floor = LEARNING_FLOOR;
    FEEBLE_YOUTH = 0.1;  // young are infants for a tenth of their lives, as in a world
    LEARNING_FLOOR = 1.0;  // one that learns, whatever the tests' rules
    Simulation simulation = world();
    Bitzkey& parent = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    Bitzkey& young = simulation.add_agent(encode_dna(Species::Grazer), 5, 6);
    young.mother = parent.identifier;
    young.age = 0;
    REQUIRE(young.infant());
    simulation.index_cells();
    young.last_senses = simulation.sense(young).senses;
    young.last_call = FirstCall;
    young.last_sounds = {-1, -1};
    const int output = call_output(FirstCall);
    young.brain->output_biases[output] = 5.0;  // it likes its call, well above any hush
    const double before = young.brain->values(young.last_senses)[output];
    parent.quiet_wish = -0.5;  // it would rather call: no hush
    simulation.hushed_by_parent(young, 0.05);
    CHECK(young.brain->values(young.last_senses)[output] == before);
    parent.quiet_wish = 0.8;  // it would rather keep quiet
    simulation.hushed_by_parent(young, 0.05);
    CHECK(young.brain->values(young.last_senses)[output] < before);
    FEEBLE_YOUTH = feeble_youth;
    LEARNING_FLOOR = floor;
}

TEST_CASE("memory brings an animal back to where it fed and warns it where it was struck") {
    Simulation simulation = world();
    Bitzkey& eater = simulation.add_agent(encode_dna(Species::Grazer, {{"memory", 7}}), 5, 5);
    simulation.grass_cell(5, 5) = 1;
    simulation.index_cells();
    Simulation::Situation nothing;
    simulation.act(eater, Eat, nothing);
    REQUIRE(eater.food_memory.has_value());
    CHECK((eater.food_memory->x == 5 && eater.food_memory->y == 5 && eater.food_memory->turn == simulation.turn()));

    Bitzkey& grazer = simulation.add_agent(eater.dna, 5, 9);
    grazer.food_memory = Place{5, 5, simulation.turn() - 10};
    simulation.index_cells();
    Simulation::Sensed sensed = simulation.sense(grazer);
    CHECK(sensed.senses[SenseFoodRemembered] == doctest::Approx(1 - 10.0 / MEMORY_TURNS));
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Revisit) != sensed.options.end());
    simulation.act(grazer, Revisit, sensed.situation);
    CHECK((grazer.x == 5 && grazer.y == 7 && grazer.last_action == "revisited"));
    grazer.mind[Memory] = 0.0;  // no memory: nothing to go back to
    sensed = simulation.sense(grazer);
    CHECK(sensed.senses[SenseFoodRemembered] == 0.0);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Revisit) == sensed.options.end());

    grazer.mind[Memory] = 7.0;
    const Bitzkey& striker = simulation.add_agent(encode_dna(Species::Predator), 5, 8);
    simulation.index_cells();
    simulation.struck(grazer, striker);
    CHECK(simulation.sense(grazer).senses[SenseDangerRemembered] == 1.0);
}

TEST_CASE("resilience eases fright and loss, and moodiness sets how far experience moves the mind") {
    Simulation simulation = world();
    Bitzkey& fragile = simulation.add_agent(encode_dna(Species::Grazer, {{"resilience", 0}}), 3, 3);
    Bitzkey& hardy = simulation.add_agent(encode_dna(Species::Grazer, {{"resilience", 7}}), 8, 8);
    for (Bitzkey* animal : {&fragile, &hardy}) {
        simulation.experience(*animal, 3);  // wounded
        animal->seen_failure = 1.0;
    }
    CHECK(fragile.mind[Fear] == doctest::Approx(3 * hardy.mind[Fear]));  // 1.5 times the fright, against half
    simulation.take_turn();
    CHECK(fragile.seen_failure == doctest::Approx(std::pow(SOCIAL_MEMORY, 0.5)));
    CHECK(hardy.seen_failure == doctest::Approx(std::pow(SOCIAL_MEMORY, 1.5)));

    Bitzkey& steady = simulation.add_agent(encode_dna(Species::Predator, {{"moodiness", 0}}), 3, 8);
    Bitzkey& moody = simulation.add_agent(encode_dna(Species::Predator, {{"moodiness", 7}}), 8, 3);
    for (Bitzkey* animal : {&steady, &moody}) simulation.experience(*animal, 0);  // a kill
    CHECK(moody.mind[Aggression] == doctest::Approx(3 * steady.mind[Aggression]));
}

TEST_CASE("animals shun mates whose ring or dot differ too far, and tolerance widens that") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"size", 2}, {"fear", 3}});
    Bitzkey& animal = simulation.add_agent(dna, 1, 1);
    const Bitzkey& close = simulation.add_agent(flipped(dna, (0x08ULL << 56) ^ 0x10), 2, 2);
    const Bitzkey& ringed = simulation.add_agent(flipped(dna, 0x40ULL << 56), 3, 3);
    Bitzkey& strange = simulation.add_agent(flipped(dna, (0xFFULL << 56) ^ 0xFF), 4, 4);
    CHECK(Simulation::compatible(animal, close));
    CHECK_FALSE(Simulation::compatible(animal, ringed));
    animal.mind[Tolerance] = 7;
    CHECK(Simulation::willing(animal, strange));
    CHECK_FALSE(Simulation::compatible(animal, strange));  // but the stranger shuns it
    strange.mind[Tolerance] = 2;
    CHECK(Simulation::compatible(animal, strange));
}

TEST_CASE("predators hunt other kinds of predator only past their reluctance, and never their own") {
    Simulation simulation = world();
    Bitzkey& gentle = simulation.add_agent(encode_dna(Species::Predator, {{"empathy", 7}, {"tolerance", 7}, {"patience", 7}}), 1, 1);
    const Bitzkey& kin = simulation.add_agent(flipped(gentle.dna, 0xFFULL << 56), 2, 1);       // 25% apart: its kind
    const Bitzkey& stranger = simulation.add_agent(flipped(gentle.dna, 0xFFFFULL << 48), 3, 1);  // 50% apart
    CHECK(Simulation::same_kind(gentle, kin));
    CHECK_FALSE(Simulation::same_kind(gentle, stranger));
    gentle.hunger = 30;
    CHECK_FALSE(Simulation::is_prey(gentle, stranger));
    CHECK_FALSE(Simulation::is_prey(gentle, kin));
    gentle.own_rivalry = 0.8;  // reluctance worn down by RIVALRY_WEAR of 0.8, to 0.6
    gentle.in_want = true;     // as long as it is in want (see HOSTILITY_IN_WANT)
    CHECK_FALSE(Simulation::is_prey(gentle, stranger));
    gentle.hunger = 70;
    CHECK(Simulation::is_prey(gentle, stranger));
    gentle.in_want = false;  // well fed: crowding wears nothing down
    CHECK_FALSE(Simulation::is_prey(gentle, stranger));
    gentle.in_want = true;
    gentle.hunger = 99;
    CHECK_FALSE(Simulation::is_prey(gentle, kin));  // never its own kind
}

TEST_CASE("predators breed with their kind, and omnivores and predators prey on each other") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Predator, {{"tolerance", 0}});
    const Bitzkey& first = simulation.add_agent(dna, 1, 1);
    const Bitzkey& kin = simulation.add_agent(flipped(dna, 0xFFULL << 56), 2, 2);
    const Bitzkey& stranger = simulation.add_agent(flipped(dna, 0xFFFFULL << 48), 3, 3);
    CHECK(Simulation::willing(first, kin));
    CHECK_FALSE(Simulation::willing(first, stranger));
    const Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore), 4, 4);
    CHECK(Simulation::is_prey(omnivore, first));
    CHECK(Simulation::rival_weight(first, omnivore) == 0.0);
    CHECK(Simulation::rival_weight(omnivore, first) == 0.0);
}

TEST_CASE("a predator's weapons count three times, and the best-armed kill the largest grazer in three") {
    Simulation simulation = world();
    const Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}, {"armour", 7}}), 5, 5);
    const Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"strength", 7}, {"weapons", 7}}), 5, 6);
    const Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"strength", 7}, {"weapons", 7}}), 6, 5);
    CHECK(Simulation::damage(hunter, grazer) > Simulation::damage(omnivore, grazer));
    CHECK(3 * Simulation::damage(hunter, grazer) >= grazer.max_health);
    CHECK(2 * Simulation::damage(hunter, grazer) < grazer.max_health);
}

TEST_CASE("primal fear grows with the disparity, spares predators, and lasts while a hunter is in sight") {
    Simulation simulation = world();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 0}}), 5, 5);
    const Bitzkey& brute = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"strength", 7}, {"weapons", 7}}), 5, 8);
    const Bitzkey& weakling = simulation.add_agent(encode_dna(Species::Predator, {{"size", 0}}), 9, 9);
    CHECK(Simulation::disparity(grazer, brute) > 0.9);
    CHECK(Simulation::disparity(brute, grazer) == 0.0);
    CHECK(Simulation::disparity(grazer, brute) > Simulation::disparity(grazer, weakling));
    grazer.primal_fear = true;
    CHECK(simulation.primal_fear(grazer, &brute));
    CHECK_FALSE(simulation.primal_fear(grazer, nullptr));
    CHECK_FALSE(grazer.primal_fear);
}

TEST_CASE("predators see prey further, and their young are predators") {
    Simulation simulation = world();
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"sight", 0}}), 1, 1);
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"sight", 0}}), 1, 8);
    const Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 1, 5);
    simulation.index_cells();
    CHECK(simulation.sense(predator).situation.quarry == &grazer);
    CHECK(simulation.sense(omnivore).situation.quarry == nullptr);
    for (const Species species : {Species::Plant, Species::Grazer, Species::Omnivore, Species::Predator}) {
        const Dna made = predator_dna(encode_dna(species, {{"size", 5}}));
        CHECK(static_cast<Species>(decode_body(made)[SpeciesTrait]) == Species::Predator);
        CHECK(decode_body(made)[Size] == 5);
    }
    CHECK(predator_dna(encode_dna(Species::Predator)) == encode_dna(Species::Predator));
}

TEST_CASE("species evolve along the chain, and plants stay plants") {
    // (before, the species bit flipped, after)
    const std::array<std::tuple<Species, int, Species>, 8> expected = {{
        {Species::Plant, 0, Species::Plant}, {Species::Plant, 1, Species::Plant},
        {Species::Grazer, 0, Species::Omnivore}, {Species::Grazer, 1, Species::Predator},
        {Species::Omnivore, 0, Species::Predator}, {Species::Omnivore, 1, Species::Grazer},
        {Species::Predator, 0, Species::Predator}, {Species::Predator, 1, Species::Omnivore},
    }};
    for (const auto& [before, bit, after] : expected) {
        const Dna parent = encode_dna(before, {{"size", 3}});
        const Dna child = evolved(parent, flipped(parent, std::uint64_t{1} << (32 + bit)));
        CHECK(static_cast<Species>(decode_body(child)[SpeciesTrait]) == after);
        CHECK(decode_body(child)[Size] == 3);
    }
    CHECK(evolved(encode_dna(Species::Grazer), encode_dna(Species::Grazer)) == encode_dna(Species::Grazer));
}

TEST_CASE("a body is eaten a portion at a time, and gone with the last") {
    Simulation simulation = world();
    Bitzkey& corpse = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 1}}), 5, 5);  // two portions
    corpse.health = 0;
    simulation.die(corpse, "killed");
    CHECK(corpse.portions == 2);
    Bitzkey& first = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}}), 5, 6);
    Bitzkey& second = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}}), 4, 5);
    simulation.index_cells();
    first.hunger = second.hunger = 80;
    simulation.feast(first, corpse);
    const double meal = FRESH_KILL_MEALS * (KILL_MEAL + KILL_MEAL_FOR_SIZE * corpse.physique(Size));
    CHECK(first.hunger == doctest::Approx(std::max(0.0, 80 - meal / first.stomach)));  // a whole feast
    CHECK(corpse.portions == 1);
    CHECK(*corpse.died_turn == simulation.turn());
    simulation.feast(second, corpse);
    CHECK(corpse.portions == 0);
    CHECK(corpse.meat == 0.0);
    simulation.feast(first, corpse);
    CHECK(first.last_action == "sought a kill");
}

TEST_CASE("deaths are counted by species and cause, and rewound") {
    Simulation world_now(30, 30, 60, 4);
    for (int turn = 0; turn < 60; ++turn) world_now.advance();
    const auto total = [&] {
        int count = 0;
        for (const auto& causes : world_now.death_causes()) {
            for (const auto& [cause, n] : causes) count += n;
        }
        return count;
    };
    CHECK(total() == world_now.deaths());
    const std::vector<Death> deaths = world_now.deaths_so_far();
    CHECK(static_cast<int>(deaths.size()) == world_now.deaths());  // every death back to the start
    const auto lines = death_report_lines(deaths);
    CHECK(lines.front().rfind("CAUSE", 0) == 0);
    const auto starts = [&](std::string_view section) {
        return std::find_if(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(section, 0) == 0; });
    };
    CHECK(starts("ALL ")->ends_with(" " + std::to_string(world_now.deaths())));  // the total of totals
    CHECK(starts("WHO KILLED WHOM") != lines.end());
    CHECK(starts("THE DEADLIEST KILLERS") != lines.end());
    int killings = 0, counted = 0;
    for (const Death& death : deaths) killings += death.killer >= 0;
    for (auto line = starts("WHAT THE KILLERS WERE DOING") + 2; line != lines.end() && !line->empty(); ++line) {
        counted += std::stoi(line->substr(line->find_last_of(' ') + 1));
    }
    CHECK(counted == killings);
    CHECK(total() == world_now.deaths());
    CHECK(static_cast<int>(world_now.deaths_so_far().size()) == world_now.deaths());
    CHECK(death_report_lines(world_now.death_tally()) == lines);  // counted as they happened, the same as from them all
}

TEST_CASE("deaths are counted by age at death, in bands of days, the youngest first") {
    DeathTally tally;
    for (const int days : {0, 5, 9, 45, 400, 2000, -1}) tally.add({"starved", Species::Grazer, 1, -1, Species::Plant, "", days});
    tally.add({"killed", Species::Predator, 1, -1, Species::Plant, "", 100});
    const DeathReport report = death_report(tally);
    std::vector<std::pair<std::string, int>> rows;
    for (const DeathReport::Row& row : report.ages) rows.emplace_back(row.label, row.total);
    CHECK(rows == std::vector<std::pair<std::string, int>>{
                      {"under a day", 1}, {"1-9 days", 2}, {"30-89 days", 1}, {"90-179 days", 1}, {"1-2 years", 1}, {"over 2 years", 1}});
    CHECK(report.ages[3].counts[3] == 1);  // the predator
    const auto lines = death_report_lines(tally);
    CHECK(std::find(lines.begin(), lines.end(), "AGE AT DEATH, by species") != lines.end());
}

TEST_CASE("an animal's age at death is recorded in days") {
    Simulation simulation(Simulation::Settings{20, 20, 0, 1});
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    grazer.age = 3 * DAY_LENGTH + 1;
    grazer.health = 0;
    simulation.die(grazer, "starved");
    CHECK(simulation.deaths_so_far().back().age_days == 3);
}

TEST_CASE("deaths are kept whole only for the latest turns, and the tally keeps only the deadliest killers gone") {
    DeathTally tally;
    for (int killer = 0; killer < DEADLIEST + 5; ++killer) {
        for (int kill = 0; kill <= killer; ++kill) tally.add({"killed", Species::Grazer, 1, killer, Species::Predator, "hunting"});
    }
    tally.add({"starved", Species::Grazer, 1});
    CHECK((tally.killers == DEADLIEST + 5 && tally.whom[1][3] == (DEADLIEST + 5) * (DEADLIEST + 6) / 2));
    tally.let_go([](int identifier) { return identifier == 0; });  // the least deadly still alive
    CHECK(tally.by_killer.size() == static_cast<std::size_t>(DEADLIEST + 1));
    CHECK((tally.by_killer.contains(0) && !tally.by_killer.contains(1) && tally.by_killer.contains(DEADLIEST + 4)));
    CHECK(tally.killers == DEADLIEST + 5);  // still counted
    CHECK((tally.causes.at("starved")[1] == 1 && tally.activities.at("hunting")[3] == tally.whom[1][3]));

    const double saved = CLIMATE_DAMAGE, starving = STARVING_DAMAGE;
    CLIMATE_DAMAGE = STARVING_DAMAGE = 0;  // a world that lasts, whatever the platform's chance
    Simulation world(Simulation::Settings{20, 20, 40, 3});
    for (int turn = 0; turn < RECENT_DEATH_TURNS + 50 && !world.ended(); ++turn) world.advance();
    CLIMATE_DAMAGE = saved;
    STARVING_DAMAGE = starving;
    REQUIRE(world.turn() > RECENT_DEATH_TURNS);
    for (const Death& death : world.deaths_so_far()) CHECK(death.turn >= world.turn() - RECENT_DEATH_TURNS);
    CHECK(death_report(world.death_tally()).all.total == world.deaths());  // yet every death counted
}

TEST_CASE("each death records its cause, its killer and what the killer was doing") {
    Simulation simulation = world();
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"strength", 7}}), 4, 4);
    Bitzkey& prey = simulation.add_agent(encode_dna(Species::Grazer, {{"weapons", 0}}), 4, 5);
    Bitzkey& starved = simulation.add_agent(encode_dna(Species::Grazer), 9, 9);
    simulation.index_cells();
    prey.health = 0.1;
    simulation.attack(hunter, prey, "hunting");
    const Death* killed = simulation.death_record(prey.identifier);
    REQUIRE(killed);
    CHECK((killed->cause == "killed" && killed->species == Species::Grazer && killed->turn == simulation.turn()));
    CHECK((killed->killer == hunter.identifier && killed->killer_species == Species::Predator && killed->activity == "hunting"));
    simulation.die(starved, "starved");
    CHECK((simulation.death_record(starved.identifier)->killer == -1 && simulation.death_record(starved.identifier)->activity.empty()));

    Bitzkey& spiny = simulation.add_agent(encode_dna(Species::Grazer, {{"weapons", 7}, {"size", 7}}), 7, 2);
    Bitzkey& reckless = simulation.add_agent(encode_dna(Species::Predator), 7, 3);
    Bitzkey& defender = simulation.add_agent(encode_dna(Species::Grazer, {{"weapons", 7}, {"size", 7}, {"strength", 7}}), 2, 8);
    Bitzkey& assailant = simulation.add_agent(encode_dna(Species::Omnivore), 2, 9);
    simulation.index_cells();
    reckless.health = 0.1;
    simulation.attack(reckless, spiny);
    CHECK((simulation.death_record(reckless.identifier)->killer == spiny.identifier &&
           simulation.death_record(reckless.identifier)->activity == "spines"));
    assailant.health = 0.1;
    simulation.defend(defender, assailant);
    CHECK(simulation.death_record(assailant.identifier)->activity == "defending");
}

TEST_CASE("a brain matrix shows each situation its species meets") {
    Simulation simulation = world();
    const Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    const auto rows = brain_matrix(grazer);
    CHECK(!rows.empty());
    for (const BrainRow& row : rows) {
        double sum = 0;
        for (const auto& [action, chance] : row.chances) sum += chance;
        CHECK(sum == doctest::Approx(1.0));
    }
    const auto lines = brain_matrix_lines(grazer);
    CHECK(lines.size() == rows.size() + 1);
    CHECK(lines.front().find("hunt") == std::string::npos);  // a grazer never meets a chance to hunt
}

TEST_CASE("predators loom larger in primal fear, and feel half their fear") {
    Simulation simulation = world();
    const auto body = [](Species species, int size, int strength) {
        return encode_dna(species, {{"size", size}, {"strength", strength}, {"weapons", 0}, {"armour", 0}});
    };
    const Bitzkey& grazer = simulation.add_agent(body(Species::Grazer, 3, 3), 5, 5);
    const Bitzkey& omnivore = simulation.add_agent(body(Species::Omnivore, 3, 3), 6, 5);
    const Bitzkey& predator = simulation.add_agent(body(Species::Predator, 3, 3), 7, 5);
    CHECK(Simulation::disparity(grazer, omnivore) == 0.0);
    CHECK(Simulation::disparity(grazer, predator) > 0.0);
    CHECK(Simulation::disparity(predator, omnivore) == 0.0);
    const Bitzkey& bigger = simulation.add_agent(body(Species::Omnivore, 5, 5), 8, 5);
    CHECK(Simulation::disparity(bigger, predator) == doctest::Approx(0.0));
    const Bitzkey& fearful = simulation.add_agent(encode_dna(Species::Predator, {{"fear", 7}}), 9, 9);
    CHECK(fearful.fearfulness() == doctest::Approx(0.5));
}

TEST_CASE("predators think twice as well, hard-won experiences sharpen and hardship dulls") {
    Simulation simulation = world();
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"intellect", 3}}), 5, 5);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 3}}), 6, 5);
    CHECK(predator.intelligence() == doctest::Approx(6.0 / 7));
    CHECK(grazer.intelligence() == doctest::Approx(3.0 / 7));
    CHECK(thinking_intellect(3, Species::Predator) == 6);
    CHECK(thinking_intellect(5, Species::Predator) == 7);
    CHECK(thinking_intellect(3, Species::Grazer) == 3);
    CHECK((predator.brain->depth() == 4 && predator.brain->width() == 48));  // its doubled intellect, 6
    double before = grazer.mind[Intellect];
    simulation.experience(grazer, 9);   // discovery
    CHECK(grazer.mind[Intellect] > before);
    before = grazer.mind[Intellect];
    simulation.experience(grazer, 13);  // lesson
    simulation.experience(grazer, 8);   // foraged meal: neither sharpens the mind now
    CHECK(grazer.mind[Intellect] == before);
    for (const int hardship : {7, 3, 12}) {  // starving, wounded, panicked
        simulation.experience(grazer, hardship);
        CHECK(grazer.mind[Intellect] < before);
        before = grazer.mind[Intellect];
    }
}

TEST_CASE("a cleverer brain burns more food, a predator's half as much more, and a plant's none") {
    Simulation simulation = world();
    const auto burn = [&](Species species, int intellect) { return simulation.add_agent(encode_dna(species, {{"intellect", intellect}}), 5, 5).burn; };
    CHECK(burn(Species::Grazer, 7) / burn(Species::Grazer, 0) == doctest::Approx(1 + BRAIN_COST));
    CHECK(burn(Species::Omnivore, 7) / burn(Species::Omnivore, 0) == doctest::Approx(1 + BRAIN_COST));
    CHECK(burn(Species::Predator, 7) / burn(Species::Predator, 0) == doctest::Approx(1 + BRAIN_COST * PREDATOR_BRAIN_COST));
    CHECK(burn(Species::Plant, 7) == burn(Species::Plant, 0));
    CHECK((BRAIN_COST == 0.05 && PREDATOR_BRAIN_COST == 0.5));
}

TEST_CASE("an infant's brain cost grows in over its infancy, from none at birth to the full amount") {
    const double feeble_youth = FEEBLE_YOUTH;
    FEEBLE_YOUTH = 0.1;  // young are infants for a tenth of their lives, as in a world
    Simulation simulation = world();
    Bitzkey& bright = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 7}}), 5, 5);
    Bitzkey& dull = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 0}}), 6, 6);
    bright.age = dull.age = 0;
    CHECK(bright.burn_now() == doctest::Approx(bright.burn / (1 + BRAIN_COST)));  // at birth, no brain cost
    bright.age = static_cast<int>(bright.infancy() / 2);
    const double grown = bright.age / bright.infancy();  // about half, its age counted in whole turns
    CHECK(bright.burn_now() == doctest::Approx(bright.burn * (1 + BRAIN_COST * grown) / (1 + BRAIN_COST)));
    bright.age = static_cast<int>(bright.infancy()) + 1;
    CHECK(bright.burn_now() == bright.burn);  // grown, the full amount
    CHECK(dull.burn_now() == dull.burn);      // intellect 0's brain costs nothing extra
    FEEBLE_YOUTH = feeble_youth;
}

TEST_CASE("a brain's size costs by its neurons, not its connections") {
    Dna plain = encode_dna(Species::Grazer, {{"intellect", 0}});  // 1 x 38
    Dna deep = plain;
    deep.depth_gene = 1;  // 2 x 38: a layer of 38 more neurons, at BRAIN_LAYER_COST, over the 174 between intellect 0's brain and 7's
    CHECK(brain_size_cost(deep) == doctest::Approx(BRAIN_LAYER_COST * 38.0 / 174.0));
    CHECK(BRAIN_LAYER_COST == 0.05);
    Dna wide = plain;
    wide.width_gene = 1;  // 1 x 43
    CHECK(brain_size_cost(wide) == doctest::Approx(5.0 / 174.0));
}

TEST_CASE("weak grazers cannot strike back") {
    Simulation simulation = world();
    Bitzkey& weak = simulation.add_agent(encode_dna(Species::Grazer, {{"strength", 5}}), 5, 5);
    Bitzkey& strong = simulation.add_agent(encode_dna(Species::Grazer, {{"strength", 6}}), 9, 9);
    const Bitzkey& first = simulation.add_agent(encode_dna(Species::Predator), 5, 6);
    const Bitzkey& second = simulation.add_agent(encode_dna(Species::Predator), 9, 10);
    simulation.index_cells();
    weak.assailant = first.identifier;
    strong.assailant = second.identifier;
    const auto offers = [&](Bitzkey& grazer) {
        const auto options = simulation.sense(grazer).options;
        return std::find(options.begin(), options.end(), Defend) != options.end();
    };
    CHECK_FALSE(offers(weak));
    CHECK(offers(strong));
}

TEST_CASE("omnivores fight their own only in an overcrowded territory") {
    Simulation simulation = world();
    Bitzkey& ruthless = simulation.add_agent(encode_dna(Species::Omnivore), 1, 1);
    const Bitzkey& other = simulation.add_agent(encode_dna(Species::Omnivore), 2, 1);
    ruthless.hunger = 50;
    CHECK_FALSE(Simulation::is_prey(ruthless, other));
    ruthless.own_rivalry = 0.5;
    CHECK_FALSE(Simulation::is_prey(ruthless, other));  // well fed: no hostility to its own (see HOSTILITY_IN_WANT)
    ruthless.in_want = true;
    CHECK(Simulation::is_prey(ruthless, other));
}

TEST_CASE("territory: the less empathetic tolerate fewer rivals, and only their own species crowds them") {
    Simulation simulation = world(30);
    Bitzkey& callous = simulation.add_agent(encode_dna(Species::Predator, {{"empathy", 0}, {"sight", 1}}), 15, 15);  // a territory of five cells
    for (const int x : {11, 12, 13, 17, 18, 19}) simulation.add_agent(encode_dna(Species::Omnivore), x, 15);
    simulation.index_cells();
    CHECK(simulation.territory(callous) == std::pair{0.0, 0.0});  // omnivores are prey, not rivals
    for (const int x : {14, 16, 15, 13, 17, 12}) simulation.add_agent(callous.dna, x, 16);  // its pack
    simulation.index_cells();
    CHECK(simulation.territory(callous) == std::pair{0.0, 0.0});  // is no rival
    for (const int x : {14, 16, 15, 13, 17, 12}) simulation.add_agent(flipped(encode_dna(Species::Predator), 0xFFFFULL << 48), x, 14);  // another kind
    simulation.index_cells();
    CHECK(simulation.territory(callous) == std::pair{1.0, 1.0});
}

TEST_CASE("the herd action moves toward the middle of the herd, fear setting how close it keeps") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"empathy", 7}, {"patience", 7}});
    Bitzkey& fearful = simulation.add_agent(encode_dna(Species::Grazer, {{"empathy", 7}, {"patience", 7}, {"fear", 7}, {"sight", 1}}), 2, 5);  // sees its herd four off
    for (const auto& [x, y] : std::vector<std::pair<int, int>>{{5, 4}, {5, 6}, {6, 5}}) simulation.add_agent(dna, x, y);
    simulation.index_cells();
    auto sensed = simulation.sense(fearful);
    REQUIRE(std::find(sensed.options.begin(), sensed.options.end(), Herd) != sensed.options.end());
    CHECK(sensed.situation.herd_middle == Cell{5, 5});
    simulation.act(fearful, Herd, sensed.situation);
    CHECK(fearful.x == 4);
    CHECK(fearful.last_action == "herded");
}

TEST_CASE("striking a herd-mate alarms the herd and rouses those beside the attacker") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"empathy", 7}, {"patience", 7}, {"sight", 7}});
    Bitzkey& victim = simulation.add_agent(dna, 5, 5);
    const Bitzkey& beside = simulation.add_agent(dna, 6, 6);
    const Bitzkey& near = simulation.add_agent(dna, 3, 5);
    const Bitzkey& far = simulation.add_agent(dna, 9, 9);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 6, 5);
    simulation.index_cells();
    simulation.attack(predator, victim);
    CHECK(beside.alarm.value_or(-1) == predator.identifier);
    CHECK(near.alarm.value_or(-1) == predator.identifier);
    CHECK_FALSE(far.alarm.has_value());
    CHECK(beside.herd_assailant.value_or(-1) == predator.identifier);
    CHECK_FALSE(near.herd_assailant.has_value());
}

TEST_CASE("young start with their parents' current minds, which their dots show") {
    Simulation simulation = world();
    simulation.set_mutation(0, 50);
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"fear", 2}, {"curiosity", 5}, {"libido", 6}});
    Bitzkey& first = simulation.add_agent(dna, 5, 5);
    Bitzkey& second = simulation.add_agent(dna, 5, 6);
    first.mind[Fear] = 4.0;
    first.mind[Curiosity] = 3.0;
    first.mind[Libido] = 7.0;
    second.mind[Fear] = 3.0;
    second.mind[Curiosity] = 5.0;
    second.mind[Libido] = 7.0;
    simulation.index_cells();
    simulation.breed(first, second);
    simulation.give_birth(first);
    const Bitzkey& child = *simulation.agents().back();
    CHECK(child.mind[Fear] == 3.5);
    CHECK(child.mind[Curiosity] == 4.0);
    CHECK(child.mind[Libido] == 7.0);
    CHECK((child.inborn[Fear] == 3 || child.inborn[Fear] == 4));
    CHECK(child.inborn[Curiosity] == 4);
}

TEST_CASE("each species weighs the food it eats against the mouths sharing it") {
    Simulation simulation = world(30);
    simulation.grass_cell(15, 13) = 4;
    simulation.grass_cell(16, 15) = 2;
    const Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 15, 15);
    const Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore), 14, 15);
    const Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 17, 15);
    simulation.add_agent(encode_dna(Species::Plant, {{"temperature", Hot}}), 15, 17);  // at home on the equator
    simulation.add_agent(encode_dna(Species::Grazer), 15, 18);
    simulation.index_cells();
    simulation.set_grass_regrowth(0);  // judge the standing grass alone
    CHECK(simulation.food_supply(grazer) == doctest::Approx(1.25 * (0.25 * 6 + 2) / (1 + 1 + 0.5)));
    CHECK(simulation.food_supply(omnivore) == doctest::Approx((0.5 * 0.25 * 6 + 0.75 * 2 + 2 * PREY_MEALS) / (1 + 0.5)));
    CHECK(simulation.food_supply(predator) == doctest::Approx(3 * PREY_MEALS));
    simulation.add_agent(flipped(encode_dna(Species::Predator), 0xFFFFULL << 48), 18, 16);  // a rival of another kind, not food
    simulation.index_cells();
    CHECK(simulation.food_supply(predator) == doctest::Approx(3 * PREY_MEALS / 2.0));
    simulation.add_agent(predator.dna, 18, 14);  // a pack-mate shares its kills, so counts as only part of a mouth
    simulation.index_cells();
    CHECK(simulation.food_supply(predator) == doctest::Approx(3 * PREY_MEALS / (2 + PACK_MOUTHS)));
}

TEST_CASE("parents conceive only as many young as they can feed, but always at least one") {
    const double newborn_food = NEWBORN_FOOD, small_litters = SMALL_LITTERS;
    SMALL_LITTERS = 1.0;  // the usual litters, without the small-body boost
    const double plants_per_grazer = PLANTS_PER_GRAZER;
    PLANTS_PER_GRAZER = 0;  // no plants about: breeding left to the rest
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}});
    struct Case {
        double food, hunger;
        int young;
    };
    for (const Case& test : {Case{5.0, 0.0, 6}, Case{5.0, 90.0, 4}, Case{5.0, 98.0, 1}, Case{60.0, 0.0, 1}}) {
        // Six young by their traits: 25% of a stomach each could feed ten at 5% (however little the fertile pay), 10% each
        // left only four, 2% each none, and 50% between them none at 60%; but always at least one.
        NEWBORN_FOOD = test.food;
        Simulation simulation = world();
        Bitzkey& first = simulation.add_agent(dna, 5, 5);
        simulation.add_agent(dna, 5, 6);
        simulation.index_cells();
        first.hunger = simulation.agents()[1]->hunger = test.hunger;
        simulation.breed(first, *simulation.agents()[1]);
        simulation.give_birth(first);
        CHECK(simulation.agents().size() == static_cast<std::size_t>(2 + test.young));
    }
    SMALL_LITTERS = small_litters;
    NEWBORN_FOOD = newborn_food;
    PLANTS_PER_GRAZER = plants_per_grazer;
}

TEST_CASE("a grazer's breeding follows the plants in its home band") {
    const double newborn_food = NEWBORN_FOOD, small_litters = SMALL_LITTERS, plants_per_grazer = PLANTS_PER_GRAZER;
    NEWBORN_FOOD = 0;  // no limit from the energy given
    SMALL_LITTERS = 1.0;
    PLANTS_PER_GRAZER = 0.5;
    Simulation simulation = world(30);  // temperate bands: rows 6-11 and 18-23
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}});  // at home in the temperate bands
    Bitzkey& first = simulation.add_agent(dna, 15, 8);
    Bitzkey& second = simulation.add_agent(dna, 15, 9);
    simulation.add_agent(encode_dna(Species::Plant), 3, 20);  // the southern temperate band: not its home band
    simulation.index_cells();
    auto offers_breed = [&] {
        const auto options = simulation.sense(first).options;
        return std::find(options.begin(), options.end(), Breed) != options.end();
    };
    CHECK(simulation.home_plants(first) == 0.0);
    CHECK_FALSE(offers_breed());
    simulation.add_agent(encode_dna(Species::Plant), 3, 7);
    simulation.index_cells();
    CHECK(simulation.home_plants(first) == 0.5);  // one plant shared by two grazers
    CHECK(offers_breed());
    simulation.breed(first, second);
    simulation.give_birth(first);
    CHECK(simulation.agents().size() == 4 + 3);  // six young, halved: half the plants of a full litter
    PLANTS_PER_GRAZER = plants_per_grazer;
    SMALL_LITTERS = small_litters;
    NEWBORN_FOOD = newborn_food;
}

TEST_CASE("scarce food stops breeding, and plenty allows full litters") {
    const double food_needed = FOOD_NEEDED, newborn_food = NEWBORN_FOOD;
    FOOD_NEEDED = 3.0;  // food limiting breeding, as it may be set to
    NEWBORN_FOOD = 0.0;  // no limit from the energy given
    const double plants_per_grazer = PLANTS_PER_GRAZER;
    PLANTS_PER_GRAZER = 0;  // no plants about: breeding left to the rest
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}});
    Bitzkey& first = simulation.add_agent(dna, 5, 5);
    simulation.add_agent(dna, 5, 6);
    simulation.index_cells();
    simulation.set_grass_regrowth(0);  // a barren world
    auto has_breed = [&] {
        const auto options = simulation.sense(first).options;
        return std::find(options.begin(), options.end(), Breed) != options.end();
    };
    CHECK_FALSE(has_breed());
    for (int x = 0; x < 12; ++x) {
        for (int y = 0; y < 12; ++y) simulation.grass_cell(x, y) = 3;
    }
    CHECK(has_breed());
    const double small_litters = SMALL_LITTERS;
    SMALL_LITTERS = 1.0;  // the usual litters, without the small-body boost
    simulation.breed(first, *simulation.agents()[1]);
    simulation.give_birth(first);
    SMALL_LITTERS = small_litters;
    CHECK(simulation.agents().size() == 2 + 6);
    FOOD_NEEDED = food_needed;
    NEWBORN_FOOD = newborn_food;
    PLANTS_PER_GRAZER = plants_per_grazer;
}

TEST_CASE("a distant hunter is watched but not fled, and a herd flees only hunters closer still") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"empathy", 7}, {"patience", 7}, {"sight", 7}});
    Bitzkey& grazer = simulation.add_agent(dna, 5, 6);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 5, 2);
    simulation.index_cells();
    const auto offers_flight = [&] {
        const auto sensed = simulation.sense(grazer);
        return std::find(sensed.options.begin(), sensed.options.end(), Flee) != sensed.options.end();
    };
    CHECK(simulation.sense(grazer).situation.hunter == &predator);
    CHECK_FALSE(offers_flight());  // four steps off
    predator.y = 3;
    simulation.index_cells();
    CHECK(offers_flight());  // three steps off
    for (const auto& [x, y] : std::vector<std::pair<int, int>>{{4, 6}, {6, 6}, {5, 7}}) simulation.add_agent(dna, x, y);
    simulation.index_cells();
    CHECK(Simulation::flee_range(grazer, 3) == doctest::Approx(1.5));
    CHECK_FALSE(offers_flight());  // its herd watches with it
}

TEST_CASE("grazers are the plant and grass specialists, and omnivores live on meat") {
    Simulation simulation = world();
    const Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 1, 1);
    const Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore), 2, 2);
    const Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 3, 3);
    CHECK(grazer.grazing == 1.25);
    CHECK(omnivore.grazing == 0.5);
    CHECK(omnivore.browsing == 0.75);
    CHECK(grazer.browsing == 1.25);
    CHECK(predator.browsing == 0.0);
}

TEST_CASE("plants seed less the more plants shade them") {
    Simulation simulation = world(30);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {{"fertility", 7}, {"size", 7}}), 15, 15);
    for (int x = 16; x <= 18; ++x) simulation.add_agent(encode_dna(Species::Plant, {{"size", 7}}), x, 15);  // three within three cells, living ten years
    const std::size_t before = simulation.agents().size();
    const double damage = CLIMATE_DAMAGE;
    CLIMATE_DAMAGE = 0;  // out of their temperature through the winters, the plants wither but live
    for (int turn = 0; turn < 500; ++turn) {
        plant.hunger = 0;
        simulation.take_turn();
    }
    CLIMATE_DAMAGE = damage;
    // Shaded by three plants, the first never seeds; its neighbours, less shaded, may.
    CHECK(plant.children == 0);
    CHECK(simulation.agents().size() >= before);
}

TEST_CASE("hunters switch away from prey that is scarce nearby") {
    const double switch_share = SWITCH_SHARE;
    SWITCH_SHARE = 0.25;  // the switch measured at a quarter
    Simulation simulation = world(30);
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"sight", 7}}), 15, 15);
    const Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 15, 16);
    for (int x = 12; x < 16; ++x) simulation.add_agent(encode_dna(Species::Plant), x, 13);  // within six steps
    simulation.index_cells();
    CHECK(simulation.prey_switching(omnivore).first == false);  // a grazer against four plants
    simulation.sense(omnivore);
    CHECK_FALSE(Simulation::is_prey(omnivore, grazer));
    simulation.add_agent(encode_dna(Species::Grazer), 16, 16);
    simulation.index_cells();
    simulation.sense(omnivore);
    CHECK(Simulation::is_prey(omnivore, grazer));  // two in six: common enough

    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 25, 25);
    for (int x = 20; x < 25; ++x) simulation.add_agent(encode_dna(Species::Omnivore), x, 22);
    simulation.index_cells();
    CHECK(simulation.prey_switching(predator) == std::pair{true, true});  // a predator always hunts both
    SWITCH_SHARE = switch_share;
}

TEST_CASE("a blow that exhausts the striker leaves it starving, and no body is left without a recorded death") {
    Simulation simulation = world();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}, {"strength", 7}, {"weapons", 7}}), 5, 5);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}}), 5, 6);
    simulation.index_cells();
    grazer.hunger = 99.9;
    simulation.defend(grazer, predator);
    CHECK(grazer.alive());  // past full hunger, but alive: starving wears its health away
    CHECK(grazer.hunger > 100);

    Simulation busy(Simulation::Settings{60, 60, 90, 1});
    for (int turn = 0; turn < 300; ++turn) busy.advance();
    for (const auto& agent : busy.agents()) CHECK((agent->alive() || agent->died_turn.has_value()));
}

TEST_CASE("grazers don't scavenge") {
    Simulation simulation = world();
    Bitzkey& corpse = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    corpse.health = 0;
    simulation.die(corpse, "wounded");
    corpse.died_turn = -5;  // no longer a fresh kill
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"carrion", 7}, {"sight", 4}}), 5, 6);
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"sight", 4}}), 5, 4);
    simulation.index_cells();
    Simulation::Sensed sensed = simulation.sense(grazer);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Scavenge) == sensed.options.end());
    CHECK(sensed.senses[SenseCarrionCloseness] == 0.0);
    sensed = simulation.sense(omnivore);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Scavenge) != sensed.options.end());
}

TEST_CASE("a body is a fresh kill through its death turn and three more, then carrion") {
    for (const bool watched : {true, false}) {  // a hunter watching from the start would eat it
        Simulation simulation = world();
        Bitzkey& corpse = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
        corpse.health = 0;
        corpse.hunger = 50;
        simulation.die(corpse, "wounded");
        if (watched) {
            Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"sight", 4}}), 5, 8);
            simulation.index_cells();
            const Simulation::Sensed sensed = simulation.sense(predator);
            CHECK((sensed.situation.kill == &corpse && sensed.situation.carrion == nullptr));
            CHECK(sensed.senses[SenseKillCloseness] > 0);
            continue;
        }
        for (int turn = 0; turn < 3; ++turn) simulation.take_turn();  // fresh through these; it starts to rot at the third's end
        CHECK(corpse.meat == doctest::Approx(40.0 - 40.0 / 27));
        simulation.take_turn();
        Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"sight", 4}}), 5, 8);
        simulation.index_cells();
        const Simulation::Sensed sensed = simulation.sense(predator);
        CHECK((sensed.situation.kill == nullptr && sensed.situation.carrion == &corpse));
    }
}

TEST_CASE("a hunter eats a fresh kill whole for three times the kill meal") {
    const double kill_meal = KILL_MEAL;
    KILL_MEAL = 25;  // a meal small enough to measure, short of filling it
    Simulation simulation = world();
    Bitzkey& corpse = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    corpse.health = 0;
    simulation.die(corpse, "killed");
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"sight", 4}}), 5, 8);
    predator.hunger = 90;
    simulation.index_cells();
    Simulation::Sensed sensed = simulation.sense(predator);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Feast) != sensed.options.end());
    while (predator.last_action != "feasted") simulation.act(predator, Feast, sensed.situation);
    CHECK(predator.hunger == doctest::Approx(90 - 3 * 25 / predator.stomach));  // the kill meal of the smallest prey
    CHECK(corpse.meat == 0.0);
    CHECK(simulation.sense(predator).situation.kill == nullptr);
    const int identifier = corpse.identifier;
    simulation.take_turn();
    for (const auto& agent : simulation.agents()) CHECK(agent->identifier != identifier);  // the body is gone
    KILL_MEAL = kill_meal;
}

TEST_CASE("only hunters feast, and only on what they live on") {
    for (const auto& [species, eaten] : {std::pair{Species::Grazer, Species::Grazer}, std::pair{Species::Omnivore, Species::Predator},
                                         std::pair{Species::Predator, Species::Plant}}) {
        Simulation simulation = world();
        Bitzkey& corpse = simulation.add_agent(encode_dna(eaten), 5, 5);
        corpse.health = 0;
        simulation.die(corpse, "killed");
        Bitzkey& eater = simulation.add_agent(encode_dna(species, {{"sight", 4}}), 5, 6);
        simulation.index_cells();
        const Simulation::Sensed sensed = simulation.sense(eater);
        CHECK(std::find(sensed.options.begin(), sensed.options.end(), Feast) == sensed.options.end());
        CHECK(sensed.senses[SenseKillCloseness] == 0.0);
    }
}

TEST_CASE("the top and bottom of the map are barriers, but east and west wrap") {
    Simulation simulation(Simulation::Settings{20, 20, 0, 2});
    Bitzkey& top = simulation.add_agent(encode_dna(Species::Grazer, {{"speed", 7}}), 0, 0);
    Bitzkey& bottom = simulation.add_agent(encode_dna(Species::Predator, {{"speed", 7}}), 19, 19);
    simulation.index_cells();
    Simulation::Situation nothing;
    for (int round = 0; round < 200; ++round) {
        const int heading = std::array{GoNorth, GoWest, GoSouth, GoEast}[static_cast<std::size_t>(round % 4)];
        simulation.act(top, heading, nothing);
        simulation.act(bottom, heading, nothing);
        CHECK((0 <= top.y && top.y < 20 && 0 <= bottom.y && bottom.y < 20 && 0 <= top.x && top.x < 20 && 0 <= bottom.x &&
               bottom.x < 20));
    }
    bottom.x = bottom.y = 19;
    Bitzkey& slow = simulation.add_agent(encode_dna(Species::Predator, {{"speed", 0}}), 0, 0);  // a cell a step
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator), 1, 1);
    simulation.index_cells();
    Simulation::Situation fleeing;
    fleeing.hunter = &hunter;
    simulation.act(slow, Flee, fleeing);  // it flees up and west: stopped at the top, it wraps round the west
    CHECK((slow.x == 19 && slow.y == 0));
    const auto cells = simulation.free_cells_near(bottom);
    for (const Cell& cell : cells) CHECK((0 <= cell.y && cell.y < 20));
    CHECK(std::find(cells.begin(), cells.end(), Cell{0, 19}) != cells.end());  // east wraps round to the west
}

TEST_CASE("grass dies back a tuft at a time where it isn't medium") {
    Simulation simulation(Simulation::Settings{20, 20, 0, 1});
    while (simulation.turn() < 240) simulation.take_turn();  // mid-year, mild: the arctic cold, the temperate zone medium
    simulation.clear_grass();
    for (int x = 0; x < 20; ++x) simulation.grass_cell(x, 1) = simulation.grass_cell(x, 5) = 3;  // arctic, then temperate
    const double regrowth = simulation.grass_regrowth();
    simulation.set_grass_regrowth(0);
    for (int turn = 0; turn < GRASS_DIEBACK; ++turn) simulation.take_turn();
    simulation.set_grass_regrowth(regrowth);
    int arctic = 0, temperate = 0;
    for (int x = 0; x < 20; ++x) {
        arctic += simulation.grass_at(x, 1);
        temperate += simulation.grass_at(x, 5);
    }
    CHECK(arctic == 20 * 2);  // a tuft each
    CHECK(temperate == 20 * 3);
}

TEST_CASE("a dead Bitzkey leaves meat by how nourished it was, and the brain is gone") {
    Simulation simulation = world();
    Bitzkey& fed = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 2, 2);
    Bitzkey& starved = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 4, 4);
    starved.hunger = 100;
    simulation.die(fed, "wounded");
    simulation.die(starved, "starved");
    CHECK(fed.meat == doctest::Approx(80));
    CHECK(starved.meat == 0);
    CHECK(fed.brain == nullptr);
    CHECK_FALSE(fed.alive());
}

TEST_CASE("a world with no animals left has ended") {
    Simulation simulation = world();
    simulation.add_agent(encode_dna(Species::Plant), 2, 2);
    CHECK(simulation.end_reason() == EndReason::Extinct);
    simulation.add_agent(encode_dna(Species::Grazer), 3, 3);
    CHECK(simulation.end_reason() == EndReason::None);
}

TEST_CASE("grass grows twice as fast on and around corpses") {
    Simulation simulation = world();
    const auto& rows = simulation.grass_rows();  // grass grows only where it is medium
    for (const int y : {7, 8, 9}) CHECK(std::find(rows.begin(), rows.end(), y) != rows.end());
    Bitzkey& corpse = simulation.add_agent(encode_dna(Species::Grazer), 0, 8);
    corpse.health = 0;
    simulation.die(corpse, "wounded");
    simulation.clear_grass();
    simulation.sow(20000);
    double fertile = 0;
    int cells = 0;
    for (int dx = -1; dx <= 1; ++dx) {
        for (int dy = -1; dy <= 1; ++dy) {
            fertile += simulation.grass_at(py_mod(dx, 12), 8 + dy);
            ++cells;
        }
    }
    const double elsewhere = (static_cast<double>(simulation.grass_tufts()) - fertile) / (12 * static_cast<int>(rows.size()) - cells);
    CHECK(fertile / cells / elsewhere == doctest::Approx(2).epsilon(0.2));
}

TEST_CASE("every zone starts with plants, and an animal group is always kept") {
    for (std::uint64_t seed = 1; seed <= 5; ++seed) {
        const Simulation simulation(Simulation::Settings{100, 100, 90, seed});
        for (const auto& rows : simulation.zones()) {  // arctic, temperate, equator, temperate, arctic
            bool planted = false;
            for (const auto& agent : simulation.agents()) {
                planted = planted || (agent->species == Species::Plant && rows.front() - SPAWN_SPREAD <= agent->y &&
                                      agent->y <= rows.back() + SPAWN_SPREAD);
            }
            CHECK(planted);
        }
        CHECK(std::any_of(simulation.agents().begin(), simulation.agents().end(),
                          [](const auto& agent) { return agent->species != Species::Plant; }));
    }
    const Simulation few(Simulation::Settings{100, 100, 8, 2});  // two groups: not enough for every zone
    std::set<bool> plants;
    for (const auto& agent : few.agents()) plants.insert(agent->species == Species::Plant);
    CHECK(plants.size() == 2);  // a plant group and an animal group
}

TEST_CASE("a starving grazer with food scarce may uproot a plant beside it") {
    Simulation simulation(Simulation::Settings{30, 30, 0, 3});
    simulation.clear_grass();
    simulation.set_grass_regrowth(0);  // no grass to come
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 10, 10);  // a big stomach
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {{"size", 0}}), 11, 10);    // 60 health
    simulation.index_cells();
    const auto offered = [](const Simulation::Sensed& found, int action) {
        return std::find(found.options.begin(), found.options.end(), action) != found.options.end();
    };
    grazer.hunger = 50;
    CHECK_FALSE(offered(simulation.sense(grazer), Uproot));  // not starving
    grazer.hunger = 85;
    plant.fruit = 0;  // picked bare: it can't be browsed, but it can be uprooted
    Simulation::Sensed sensed = simulation.sense(grazer);
    CHECK((offered(sensed, Uproot) && !offered(sensed, Browse)));
    const double meal = UPROOT_MEALS * FRESH_KILL_MEALS * KILL_MEAL / grazer.stomach;  // half a feast on a body of its size
    simulation.act(grazer, Uproot, sensed.situation);
    CHECK(grazer.hunger == doctest::Approx(std::max(0.0, 85 - meal)));  // it may fill it
    CHECK((plant.health == doctest::Approx(60 - UPROOT_BITE) && grazer.last_action == "uprooted"));
    grazer.hunger = 85;
    sensed = simulation.sense(grazer);
    simulation.act(grazer, Uproot, sensed.situation);
    CHECK((!plant.alive() && plant.last_action == "uprooted"));  // it destroyed the plant
    for (const int x : {12, 13, 14}) simulation.add_agent(encode_dna(Species::Plant), x, 10);  // food enough about
    simulation.add_agent(encode_dna(Species::Plant), 10, 11);
    simulation.index_cells();
    CHECK_FALSE(offered(simulation.sense(grazer), Uproot));
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore), 10, 9);
    omnivore.hunger = 85;
    simulation.index_cells();
    CHECK_FALSE(offered(simulation.sense(omnivore), Uproot));  // grazers only
}

TEST_CASE("a grazer is glad of fruit picked without uprooting, and the plant remembers its picker") {
    Simulation simulation(Simulation::Settings{30, 30, 0, 3});
    simulation.clear_grass();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant), 11, 10);
    simulation.index_cells();
    grazer.hunger = 50;
    Simulation::Sensed sensed = simulation.sense(grazer);
    REQUIRE(std::find(sensed.options.begin(), sensed.options.end(), Browse) != sensed.options.end());
    const double reward = grazer.reward;
    simulation.act(grazer, Browse, sensed.situation);
    CHECK(grazer.last_action == "browsed");
    CHECK(grazer.reward >= reward + HARVEST_JOY - 1e-9);  // the gladness of harvest, on top of what else it felt
    CHECK(plant.picked_by == grazer.identifier);
}

TEST_CASE("loyalty: a follower leaves its leader for a better only by chance, the less the more loyal") {
    CHECK(swayed(0.0, 0.01, 0.999));        // no loyalty: any better wins it
    CHECK_FALSE(swayed(1.0, 0.45, 0.0));    // full loyalty: not even a wavering short of LOYALTY_MARGIN more
    CHECK(swayed(1.0, 0.9, 0.5));           // far better: four fifths of the way past it
    CHECK_FALSE(swayed(1.0, 0.6, 0.5));     // a little past it: a fifth
    CHECK_FALSE(swayed(0.5, 0.0, 0.0));     // none better, none left
    CHECK(whim(7, 100) == whim(7, 100));
    CHECK(whim(7, 100) != whim(7, 101));
    CHECK((whim(7, 100) >= 0.0 && whim(7, 100) < 1.0));
}

TEST_CASE("convictions: an empathetic grazer won't uproot, an empathetic predator spares the young, a tolerant one strikes no foe") {
    Simulation simulation(Simulation::Settings{30, 30, 0, 3});
    simulation.clear_grass();
    simulation.set_grass_regrowth(0);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 10, 10);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {{"size", 0}}), 11, 10);
    simulation.index_cells();
    const auto offered = [](const Simulation::Sensed& found, int action) {
        return std::find(found.options.begin(), found.options.end(), action) != found.options.end();
    };
    grazer.hunger = 85;
    plant.fruit = 0;
    grazer.mind[Empathy] = 6.0;
    CHECK(offered(simulation.sense(grazer), Uproot));
    grazer.mind[Empathy] = 7.0;  // the most there is: it would rather starve
    CHECK_FALSE(offered(simulation.sense(grazer), Uproot));
    grazer.mind[Tolerance] = 7.0;
    CHECK(Simulation::convinced(grazer, Tolerance));
}

TEST_CASE("convictions: an empathetic predator spares the young") {
    const double feeble_youth = FEEBLE_YOUTH;
    FEEBLE_YOUTH = 0.1;  // young are infants for a tenth of their lives, as in a world
    Simulation simulation = world(20);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 5, 5);
    Bitzkey& young = simulation.add_agent(encode_dna(Species::Predator, {{"size", 0}}), 6, 5);  // newborn, as in the guarding test
    REQUIRE(young.infant());
    predator.mind[Empathy] = 6.0;
    CHECK_FALSE(Simulation::spares(predator, young));
    predator.mind[Empathy] = 7.0;
    CHECK(Simulation::spares(predator, young));  // the young are spared
    young.age = static_cast<int>(std::lround(young.lifespan / 2));
    young.grow();
    REQUIRE_FALSE(young.infant());
    CHECK_FALSE(Simulation::spares(predator, young));  // a grown one, hunted as ever
    FEEBLE_YOUTH = feeble_youth;
}

TEST_CASE("a child hearing its parent call copies the call and takes in what the parent did, a stranger's not") {
    const double feeble_youth = FEEBLE_YOUTH;
    FEEBLE_YOUTH = 0.1;  // young are infants for a tenth of their lives, as in a world
    Simulation simulation = world(20);
    Bitzkey& parent = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Grazer), 4, 5);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 0}}), 6, 5);
    REQUIRE(child.infant());
    child.mother = parent.identifier;
    for (Bitzkey* caller : {&parent, &stranger}) {
        caller->has_last_senses = true;
        caller->last_senses = {};
        caller->last_senses[0] = 1.0;
        caller->last_call = FirstCall + 2;
        caller->last_choice = Eat;
    }
    child.has_last_senses = true;
    child.last_senses = {};
    child.last_senses[1] = 1.0;
    const int call = call_output(FirstCall + 2);
    const double call_before = child.brain->values(parent.last_senses)[call], deed_before = child.brain->values(child.last_senses)[Eat];
    child.heard_from = stranger.identifier;
    child.heard_turn = simulation.turn();
    simulation.learn_from_parent(child, 5.0, 5.0, 0.1);
    CHECK(child.brain->values(parent.last_senses)[call] == call_before);  // a stranger's call, not its parent's
    child.heard_from = parent.identifier;
    simulation.learn_from_parent(child, 5.0, 5.0, 0.1);
    CHECK(child.brain->values(parent.last_senses)[call] > call_before);  // copied, where the parent called it
    CHECK(child.brain->values(child.last_senses)[Eat] > deed_before);  // and, hearing it, what the parent did
    FEEBLE_YOUTH = feeble_youth;
}

TEST_CASE("a sharer brings its food to the store nearest its herd's middle, glad as it is generous, the greedy uneasy") {
    Simulation simulation = world(20);
    Bitzkey& sharer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& lighter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 9, 5);
    lighter.weapon = Club;
    ++lighter.carried_wood;  // the second stick, rubbed against its club
    simulation.light_fire(lighter);
    simulation.add_to_pile(3, 5, false, 1);
    simulation.index_cells();
    const std::optional<Cell> store = simulation.herd_store(sharer, Cell{10, 5}, 6);
    REQUIRE(store);
    CHECK((store->x == 9 && store->y == 5));  // the fire, nearer the herd's middle than the pile
    CHECK(simulation.herd_store(sharer, Cell{1, 5}, 6)->x == 3);  // the pile, nearer a middle the other way
    sharer.mind[Sociability] = 7.0;
    sharer.carried_fruit = 2;
    sharer.cooked_meat = 1;
    sharer.reward = 0;
    for (int step = 0; step < 6 && sharer.cooked_meat; ++step) simulation.provision(sharer, *store);
    CHECK(sharer.carried_fruit + sharer.cooked_meat == 0);
    CHECK(std::abs(sharer.x - 9) + std::abs(sharer.y - 5) <= 1);  // beside the fire
    CHECK(simulation.fruit_pile_at(sharer.x, sharer.y) == 2);
    CHECK(simulation.pile_at(sharer.x, sharer.y, CookedMeatPile) == 1);
    CHECK(Simulation::generosity(sharer) > 0);
    CHECK(sharer.reward == doctest::Approx(SHARE_JOY * Simulation::generosity(sharer)));
    for (const int trait : {Patience, Sociability, Empathy}) sharer.mind[trait] = 0.0;
    sharer.mind[Appetite] = 7.0;  // the greedy
    CHECK(Simulation::generosity(sharer) < 0);
    sharer.carried_fruit = 1;
    sharer.reward = 0;
    simulation.provision(sharer, *store);
    CHECK(sharer.reward < 0);  // uneasy to give it up
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), sharer.x, sharer.y + 1);
    simulation.index_cells();
    sharer.known.push_back(Acquaintance{friend_.identifier, REGARD_STRONG, 0});
    sharer.mind[Kinship] = 7.0;
    sharer.carried_fruit = 1;
    sharer.reward = 0;
    simulation.provision(sharer, *store);
    CHECK(sharer.reward == doctest::Approx(SHARE_JOY * Simulation::generosity(sharer) + KIN_SHARE_JOY * sharer.feeling(Kinship)));
    CHECK(sharer.reward > 0);  // greedy, yet glad to share with a friend
}

TEST_CASE("scruples: the kinder value uprooting less, and the more tolerant striking a foe, as their traits rise") {
    Simulation simulation(Simulation::Settings{30, 30, 0, 3});
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Simulation::Situation nothing;
    for (const double empathy : {0.0, 3.5, 7.0}) {
        grazer.mind[Empathy] = empathy;
        Values valued{};
        simulation.add_scruples(grazer, valued, nothing);
        CHECK(valued[Uproot] == doctest::Approx(-EMPATHY_SCRUPLE * grazer.feeling(Empathy)));
        CHECK(valued[Hunt] == 0.0);  // nothing to hunt or strike
    }
}

TEST_CASE("a plant on worked land bears twice the fruit, and twice again where bone was fed, spending it") {
    Simulation simulation(10, 40, 0, 1);
    int temperate = -1;
    for (int y = 0; y < 40; ++y) {
        if (zone_temperature(y, 40) == Medium) temperate = y;
    }
    REQUIRE(temperate >= 0);
    Bitzkey& wild = simulation.add_agent(encode_dna(Species::Plant), 2, temperate);
    Bitzkey& farmer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, temperate);
    Bitzkey& farmed = simulation.add_agent(encode_dna(Species::Plant), 6, temperate);
    simulation.index_cells();
    CHECK(simulation.morning_fruit(wild) == 1);
    farmer.weapon = Club;
    simulation.dig(farmer);
    REQUIRE(simulation.arable_at(6, temperate));
    CHECK(simulation.morning_fruit(farmed) == ARABLE_FRUIT);
    farmer.carried_bone = 1;
    simulation.fertilize(farmer);
    REQUIRE(simulation.fertilized_at(6, temperate));
    CHECK(simulation.morning_fruit(farmed) == ARABLE_FRUIT * FERTILIZED_FRUIT);
    CHECK_FALSE(simulation.fertilized_at(6, temperate));  // the bone spent
    CHECK(simulation.morning_fruit(farmed) == ARABLE_FRUIT);
}

TEST_CASE("worked land left untended goes wild, its bone with it") {
    Simulation simulation(10, 40, 0, 1);
    int temperate = -1;
    for (int y = 0; y < 40; ++y) {
        if (zone_temperature(y, 40) == Medium) temperate = y;
    }
    REQUIRE(temperate >= 0);
    Bitzkey& farmer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, temperate);
    simulation.index_cells();
    farmer.weapon = Club;
    simulation.dig(farmer);
    farmer.carried_bone = 1;
    simulation.fertilize(farmer);
    REQUIRE(simulation.fertilized_at(6, temperate));
    CHECK(simulation.tended_at(6, temperate) == simulation.turn());
    simulation.go_fallow();
    CHECK(simulation.arable_at(6, temperate));  // tended just now
    const double years = FALLOW_YEARS;
    FALLOW_YEARS = 0;
    simulation.go_fallow();
    CHECK(simulation.arable_at(6, temperate));  // never, at 0
    farmer.y = (temperate + 20) % 40;  // away, so it can't tend it again as the turn passes
    simulation.index_cells();
    simulation.advance();
    FALLOW_YEARS = 1e-9;  // as if a year had passed untended
    simulation.go_fallow();
    FALLOW_YEARS = years;
    CHECK_FALSE(simulation.arable_at(6, temperate));
    CHECK_FALSE(simulation.fertilized_at(6, temperate));
}

TEST_CASE("an axe fells a bare plant too, and the kind are loath to fell a farmed one") {
    Simulation simulation(10, 40, 0, 1);
    int temperate = -1;
    for (int y = 0; y < 40; ++y) {
        if (zone_temperature(y, 40) == Medium) temperate = y;
    }
    REQUIRE(temperate >= 0);
    Bitzkey& feller = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, temperate);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant), 6, temperate);
    simulation.index_cells();
    const auto offered = [&] {
        const Simulation::Sensed sensed = simulation.sense(feller);
        return std::find(sensed.options.begin(), sensed.options.end(), Cut) != sensed.options.end();
    };
    plant.fruit = 0;  // picked bare
    CHECK_FALSE(offered());  // no axe
    feller.weapon = BoneAxe;
    CHECK(offered());  // bare, and still timber
    feller.mind[Empathy] = 7.0;
    CHECK(offered());  // a wild plant is fair game
    Bitzkey& farmer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, temperate);
    farmer.weapon = Club;
    simulation.dig(farmer);
    REQUIRE(simulation.arable_at(6, temperate));
    CHECK_FALSE(offered());  // a farmed one, spared by the kindest
    feller.mind[Empathy] = 3.0;
    CHECK(offered());
}

TEST_CASE("no body is left without a recorded death, even when moving, striking and seeding starve") {
    const double go = GO_EFFORT, strike = STRIKE_EFFORT;
    const double seed_cost = SEED_COST, seed_hunger = SEED_HUNGER;
    for (const bool harsh : {false, true}) {
        if (harsh) {
            GO_EFFORT = 2.0;
            STRIKE_EFFORT = 2.0;
            SEED_COST = 100;
            SEED_HUNGER = 100;
        }
        for (const std::uint64_t seed : {1, 2, 3}) {
            Simulation simulation(Simulation::Settings{40, 40, 120, seed});
            for (int turn = 0; turn < 120 && !simulation.ended(); ++turn) {
                simulation.advance();
                for (const auto& agent : simulation.agents()) {
                    CAPTURE(seed);
                    CAPTURE(simulation.turn());
                    CHECK((agent->alive() || agent->died_turn.has_value()));
                }
            }
        }
    }
    GO_EFFORT = go;
    STRIKE_EFFORT = strike;
    SEED_COST = seed_cost;
    SEED_HUNGER = seed_hunger;
}

TEST_CASE("a move leaves a trail of the cells it passed through that lasts the turn") {
    Simulation simulation(Simulation::Settings{30, 30, 0, 3});
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"speed", 7}}), 27, 10);  // six cells a step
    simulation.index_cells();
    Simulation::Sensed sensed = simulation.sense(grazer);
    simulation.act(grazer, GoEast, sensed.situation);  // across the edge, east and west wrapping round
    CHECK(grazer.x == 3);
    CHECK(grazer.trail == std::vector<std::pair<int, int>>{{27, 10}, {28, 10}, {29, 10}, {0, 10}, {1, 10}, {2, 10}});
    sensed = simulation.sense(grazer);
    simulation.act(grazer, WalkSouth, sensed.situation);
    CHECK(grazer.trail.back() == std::pair{3, 10});
    const Bitzkey copied = grazer;
    simulation.advance();  // a new turn forgets the last one's way
    CHECK(std::find(grazer.trail.begin(), grazer.trail.end(), std::pair{27, 10}) == grazer.trail.end());
    CHECK(copied.trail.front() == std::pair{27, 10});  // though a copy, as history holds, keeps its own
}

TEST_CASE("starving is recorded and its body handled however it comes") {
    Simulation simulation(Simulation::Settings{30, 30, 0, 3});
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 7}, {"empathy", 7}}), 10, 10);
    Bitzkey& herd_mate = simulation.add_agent(grazer.dna, 11, 10);
    simulation.index_cells();
    simulation.think(grazer);  // a decision to learn from
    herd_mate.x = grazer.x + 1;  // still alongside, wherever that took it
    herd_mate.y = grazer.y;
    simulation.index_cells();
    grazer.hunger = 100.5;      // starving, with a turn of health left
    grazer.health = 0.05 * grazer.max_health;
    const int deaths = simulation.deaths();
    simulation.advance();
    CHECK((grazer.last_action == "starved" && grazer.died_turn == 1 && simulation.deaths() == deaths + 1));
    CHECK(grazer.meat == 0);  // a starved body leaves nothing to eat
    CHECK(grazer.brain == nullptr);
    CHECK(herd_mate.seen_failure > 0);  // a slow death, but a famine: its herd learns from it (Famine lesson)

    const double seed_cost = SEED_COST;
    SEED_COST = 100;
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {{"fertility", 7}}), 20, 20);
    simulation.index_cells();
    for (int attempt = 0; attempt < 400 && plant.alive(); ++attempt) {
        plant.hunger = 30;
        simulation.seed_plant(plant);
    }
    SEED_COST = seed_cost;
    CHECK((plant.alive() && plant.last_action == "seeded"));  // starving, not dead
}

TEST_CASE("a history folder an earlier version left behind is cleared away once stale") {
    const auto made = [](const char* name) {
        const std::filesystem::path folder = std::filesystem::temp_directory_path() / (std::string(HISTORY_PREFIX) + name);
        std::filesystem::create_directories(folder);
        return folder;
    };
    const std::filesystem::path old = made("test-old"), recent = made("test-recent");
    std::filesystem::last_write_time(old, std::filesystem::file_time_type::clock::now() - std::chrono::hours(STALE_HISTORY_HOURS + 1));
    remove_stale_histories();
    CHECK_FALSE(std::filesystem::exists(old));
    CHECK(std::filesystem::exists(recent));
    std::filesystem::remove_all(recent);
    // Another program's file, named in letters no one code page spells (Cyrillic, Greek, Chinese, an emoji), is passed over.
    const std::filesystem::path foreign = std::filesystem::temp_directory_path() / std::filesystem::path(u8"bitzkey-test-Шя-Ωλ-中文-\U0001F600");
    std::filesystem::create_directories(foreign);
    CHECK_NOTHROW(remove_stale_histories());
    std::filesystem::remove_all(foreign);
}

TEST_CASE("deploying puts five of each around a cell, with their brains and minds, and lets a rewound future go") {
    Simulation simulation(Simulation::Settings{30, 30, 40, 3});
    for (int turn = 0; turn < 5; ++turn) simulation.advance();
    const Bitzkey& animal = **std::find_if(simulation.agents().begin(), simulation.agents().end(),
                                           [](const auto& agent) { return agent->alive() && agent->brain && agent->terrain == Terrain::Terrestrial; });
    const Imported bitzkey = import_bitzkeys(dumps(bitzkey_record(animal))).front();
    for (const auto& agent : simulation.agents()) {  // room about the cell, however crowded with plants
        if (agent->alive() && std::abs(agent->x - 10) + std::abs(agent->y - 1) <= 8) simulation.die(*agent, "eaten");
    }
    simulation.index_cells();
    const int turn = simulation.turn();
    const std::size_t before = simulation.agents().size();
    const std::vector<Bitzkey*> deployed = simulation.deploy({bitzkey, bitzkey}, 10, 1);  // near the top: kept on the map
    CHECK((DEPLOY_GROUP == 5 && deployed.size() == 10 && simulation.agents().size() == before + 10));
    for (const Bitzkey* agent : deployed) {
        CHECK(agent->dna == animal.dna);
        CHECK(std::min(std::abs(agent->x - 10), 30 - std::abs(agent->x - 10)) <= SPAWN_SPREAD + BIRTH_REACH);  // the nearest room to its spot
        CHECK((agent->y >= 0 && agent->y <= 1 + SPAWN_SPREAD + BIRTH_REACH));
        CHECK((agent->brain != deployed.front()->brain || agent == deployed.front()));  // each its own copy
        CHECK(agent->mind[Fear] == doctest::Approx(animal.mind[Fear]).epsilon(1e-3));
    }
    CHECK(simulation.turn() == turn);  // between turns
    simulation.advance();
    CHECK(simulation.turn() == turn + 1);
}

TEST_CASE("breeding is the greatest pleasure, courting into reach the next, and failing costs nothing") {
    struct PreyAside {  // the prey at home aside, put back however the test ends
        double was = PREY_PER_PREDATOR;
        PreyAside() { PREY_PER_PREDATOR = 0.0; }
        ~PreyAside() { PREY_PER_PREDATOR = was; }
    } prey_aside;
    CHECK((choice_learning(Breed) == BREED_LEARNING && choice_learning(Court) == COURT_LEARNING));
    CHECK((BREED_LEARNING == 1.0 && COURT_LEARNING == 1.0 && KILL_FOOD_LEARNING == 2.0));
    CHECK((BREED_JOY == 4.0 && COURT_JOY == 2.5 && LIBIDO_IN_JOY == 0.25));
    Simulation simulation = world();
    Bitzkey& cold = simulation.add_agent(encode_dna(Species::Predator, {{"sight", 7}, {"libido", 0}}), 2, 2);
    CHECK(mating_joy(cold, BREED_JOY) == doctest::Approx(3.0));  // three quarters of it even with no libido
    CHECK(mating_joy(cold, COURT_JOY) == doctest::Approx(1.875));
    CHECK(mating_joy(cold, COURT_JOY) > FEAST_JOY);  // the strongest pleasure besides
    Bitzkey& mate = simulation.add_agent(cold.dna, 2, 8);  // six cells off: a predator closes two a step
    simulation.index_cells();
    Simulation::Sensed sensed = simulation.sense(cold);
    simulation.act(cold, Court, sensed.situation);
    CHECK(cold.reward == 0.0);  // not yet in reach: nothing, and nothing lost
    while (std::abs(cold.y - mate.y) > 2) simulation.act(cold, Court, sensed.situation);
    CHECK(cold.reward == doctest::Approx(1.875));

    cold.reward = mate.reward = 0.0;
    mate.cooldown = 3;  // it bred with another first
    Simulation::Situation spurned;
    spurned.mate = &mate;
    simulation.act(cold, Breed, spurned);
    CHECK((cold.last_action == "was spurned" && cold.reward == 0.0));
    mate.cooldown = 0;
    simulation.breed(cold, mate);
    CHECK(cold.reward == doctest::Approx(3.0));
    CHECK(mate.reward == doctest::Approx(3.0));  // both parents
}

TEST_CASE("a predator's breeding follows the prey in its home band, which it senses") {
    const double newborn_food = NEWBORN_FOOD, small_litters = SMALL_LITTERS, prey_per_predator = PREY_PER_PREDATOR;
    NEWBORN_FOOD = 0;  // no limit from the energy given
    SMALL_LITTERS = 1.0;
    PREY_PER_PREDATOR = 1.5;
    Simulation simulation = world(30);  // temperate bands: rows 6-11 and 18-23
    const Dna dna = encode_dna(Species::Predator, {{"fertility", 7}, {"litter", 7}});  // at home in the temperate bands
    Bitzkey& first = simulation.add_agent(dna, 15, 8);
    Bitzkey& second = simulation.add_agent(dna, 15, 9);
    simulation.add_agent(encode_dna(Species::Grazer), 3, 20);  // the southern temperate band: not its home band
    simulation.add_agent(encode_dna(Species::Plant), 4, 7);   // no prey
    simulation.index_cells();
    auto offers_breed = [&] {
        const auto options = simulation.sense(first).options;
        return std::find(options.begin(), options.end(), Breed) != options.end();
    };
    CHECK(simulation.home_prey(first) == 0.0);
    CHECK_FALSE(offers_breed());  // no prey at home: a hunter, like a grazer, doesn't breed below its need
    CHECK(simulation.sense(first).senses[SenseHomeFood] == 0.0);
    for (const int x : {2, 4, 6}) simulation.add_agent(encode_dna(x == 2 ? Species::Grazer : Species::Omnivore), x, 10);
    simulation.index_cells();
    CHECK(simulation.home_prey(first) == 1.5);  // three prey shared by two predators
    CHECK(offers_breed());
    CHECK(simulation.sense(first).senses[SenseHomeFood] == 0.5);
    Bitzkey& omnivore = *simulation.agents()[5];
    CHECK(simulation.sense(omnivore).senses[SenseHomeFood] == simulation.home_fed(omnivore));  // its own: both foods
    simulation.breed(first, second);
    simulation.give_birth(first);
    CHECK(simulation.agents().size() == 7 + 3);  // six young, halved: half the prey of a full litter
    PREY_PER_PREDATOR = prey_per_predator;
    SMALL_LITTERS = small_litters;
    NEWBORN_FOOD = newborn_food;
}

TEST_CASE("a square holds ten spaces, a full one stops steps and spawning, and young share a square while there is room") {
    Simulation simulation = world();
    Bitzkey& walker = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 5);  // four spaces
    CHECK((CELL_SPACE == 10 && walker.space() == 4));
    simulation.add_agent(encode_dna(Species::Plant, {{"size", 7}}), 6, 5);  // eight of the next square's ten
    simulation.index_cells();
    CHECK(simulation.room_in(Cell{6, 5}) == 2);
    Simulation::Situation nothing;
    simulation.act(walker, WalkEast, nothing);
    CHECK((walker.x == 5 && walker.y == 5));  // stopped short of the full square
    Bitzkey& small = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 0}}), 7, 5);
    simulation.index_cells();
    Simulation::Situation toward;
    toward.herd_middle = Cell{6, 5};
    simulation.act(small, Herd, toward);
    CHECK((small.x == 6 && small.y == 5));  // one space: room enough, sharing the plant's square
    CHECK(simulation.spot_near(Cell{6, 5}, 4) == Cell{6, 4});  // the nearest square with room

    const double newborn_food = NEWBORN_FOOD, small_litters = SMALL_LITTERS, plants_per_grazer = PLANTS_PER_GRAZER;
    NEWBORN_FOOD = 0;
    SMALL_LITTERS = 1.0;
    PLANTS_PER_GRAZER = 0;
    Simulation births = world();
    births.set_mutation(births.mind_mutation(), 0);  // the young as large as their parents
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}, {"size", 1}});  // two spaces each: six young
    Bitzkey& first = births.add_agent(dna, 5, 5);
    Bitzkey& second = births.add_agent(dna, 5, 6);
    births.index_cells();
    births.breed(first, second);
    births.give_birth(first);
    int home = 0, north = 0;
    for (std::size_t index = 2; index < births.agents().size(); ++index) {
        home += births.agents()[index]->x == 5 && births.agents()[index]->y == 5;
        north += births.agents()[index]->x == 5 && births.agents()[index]->y == 4;
    }
    CHECK((births.agents().size() == 8 && home == 4 && north == 2));  // 2 + 4 x 2 fills her square; the rest north of her
    CHECK(births.room_in(Cell{5, 5}) == 0);
    PLANTS_PER_GRAZER = plants_per_grazer;
    SMALL_LITTERS = small_litters;
    NEWBORN_FOOD = newborn_food;
}

TEST_CASE("meat lasts twice as long as plant food, and full hunger wears a tenth of its health away each turn") {
    Simulation simulation = world();
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator), 3, 5);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 8, 5);
    hunter.hunger = grazer.hunger = 50;
    hunter.nourish(40 * hunter.stomach, true);
    grazer.nourish(40 * grazer.stomach);
    CHECK((hunter.hunger == doctest::Approx(10) && hunter.meat_fill == doctest::Approx(40) && grazer.meat_fill == 0.0));
    CHECK(hunter.digest(10) == doctest::Approx(10 * (1 - 40.0 / 90 * (1 - MEAT_DIGESTION))));  // its meat share at a seventh the rate
    CHECK(grazer.digest(10) == doctest::Approx(10));
    hunter.meat_fill = 90;
    hunter.hunger = 10;  // all its fullness meat: a seventh of the hunger a turn, so meat lasts seven times as long
    CHECK(hunter.digest(10) == doctest::Approx(10.0 / 7));

    Simulation starving = world();
    Bitzkey& lean = starving.add_agent(encode_dna(Species::Grazer, {{"temperature", 1}}), 5, 3);  // medium: at home here
    starving.add_agent(encode_dna(Species::Predator), 10, 10);
    lean.hunger = 150;
    starving.take_turn();
    CHECK(lean.alive());
    CHECK(lean.hunger < 101);  // its hunger stops at full, and only what it did after adds a little
    CHECK(lean.health < (1 - STARVING_DAMAGE / 2) * lean.max_health);
}

TEST_CASE("an infant has half its body and health, and grows out of it; plants are never feeble") {
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world();
    Bitzkey& infant = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"strength", 7}, {"speed", 6}, {"sight", 5}}), 5, 5);
    const double lifespan = infant.lifespan;
    CHECK(infant.feeble);
    CHECK((infant.trait(Size) == 3 && infant.trait(Strength) == 3 && infant.trait(Speed) == 3 && infant.trait(Sight) == 2));
    CHECK((infant.space() == 4 && infant.body[Size] == 7));  // its genes are as they were
    CHECK(infant.max_health == doctest::Approx((60 + 90 * share(3)) * 0.5));
    CHECK(infant.health == infant.max_health);  // born with the health of an infant
    infant.age = static_cast<int>(std::lround(0.1 * lifespan));
    infant.grow();
    CHECK_FALSE(infant.feeble);
    CHECK((infant.trait(Size) == 7 && infant.space() == 8 && infant.lifespan == lifespan));  // lifespan by its genes
    CHECK(infant.max_health == doctest::Approx(150.0));
    Bitzkey& seedling = simulation.add_agent(encode_dna(Species::Plant, {{"size", 6}, {"weapons", 6}}), 7, 7);
    CHECK_FALSE(seedling.feeble);
    CHECK(seedling.trait(Weapons) == 6);
}

TEST_CASE("a new world's grazers start apart from its hunters") {
    const int apart = HUNTERS_APART;
    std::vector<int> near;
    for (const int setting : {15, 0}) {
        HUNTERS_APART = setting;
        const Simulation simulation(Simulation::Settings{120, 80, 200, 5});
        int count = 0;
        for (const auto& grazer : simulation.agents()) {
            if (grazer->species != Species::Grazer) continue;
            count += std::any_of(simulation.agents().begin(), simulation.agents().end(), [&](const auto& hunter) {
                if (hunter->species != Species::Omnivore && hunter->species != Species::Predator) return false;
                const int across = std::abs(grazer->x - hunter->x);
                return std::min(across, 120 - across) + std::abs(grazer->y - hunter->y) <= 8;
            });
        }
        near.push_back(count);
    }
    CHECK(near[0] * 10 < near[1]);  // a hunter within eight squares of far fewer grazers
    HUNTERS_APART = apart;
}

TEST_CASE("a grazer's infancy and gestation are half as long as other animals'") {
    Simulation simulation = world(30);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}}), 6, 5);
    CHECK(grazer.infancy() / grazer.lifespan == doctest::Approx(GRAZER_INFANCY * omnivore.infancy() / omnivore.lifespan));
    Bitzkey& mate = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 6);
    simulation.index_cells();
    simulation.breed(grazer, mate);
    CHECK(grazer.due_turn == static_cast<int>(gestation(7) * GRAZER_GESTATION + 0.5));
}

TEST_CASE("a bigger inborn brain buys a longer, faster-learning childhood and pays in slower, smaller breeding") {
    Simulation simulation = world(30);
    Bitzkey& dull = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"intellect", 0}}), 5, 5);
    Bitzkey& bright = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"intellect", 7}}), 6, 5);
    CHECK(bright.infancy() / bright.lifespan == doctest::Approx((1 + BRAIN_CHILDHOOD) * dull.infancy() / dull.lifespan));
    const double childhood = BRAIN_CHILDHOOD;
    BRAIN_CHILDHOOD = 0;
    CHECK(bright.infancy() / bright.lifespan == doctest::Approx(dull.infancy() / dull.lifespan));  // off: as before
    BRAIN_CHILDHOOD = childhood;
    Bitzkey& mate = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"intellect", 7}}), 5, 6);
    simulation.index_cells();
    simulation.breed(bright, mate);
    CHECK(bright.due_turn == simulation.turn() + static_cast<int>((1 + BRAIN_GESTATION) * gestation(7) + 0.5));  // carried longer
}

TEST_CASE("a new world's plants grow alone first, uncounted, then its animals spawn") {
    Simulation::Settings settings{60, 60, 40, 7};
    const Simulation bare(settings);
    settings.pregrowth = 200;
    const Simulation grown(settings);
    const auto plants = [](const Simulation& world) {
        return std::count_if(world.agents().begin(), world.agents().end(), [](const auto& agent) { return agent->species == Species::Plant; });
    };
    CHECK(plants(grown) > plants(bare));  // they spread meanwhile
    CHECK(grown.turn() == 0);  // none of it counted
    CHECK(grown.deaths() == 0);
    CHECK(std::any_of(grown.agents().begin(), grown.agents().end(), [](const auto& agent) { return agent->species == Species::Grazer; }));
}

TEST_CASE("what a brain values beyond the Value limit is taught back toward it") {
    const double limit = VALUE_LIMIT;
    Simulation simulation = world(20);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 7}}), 5, 5);
    simulation.index_cells();
    const Senses senses = simulation.sense(grazer).senses;
    for (int lesson = 0; lesson < 200; ++lesson) grazer.own_brain().learn(senses, Eat, 90.0, 0.5);  // taught far past the limit
    const double before = grazer.brain->values(senses)[Eat];
    REQUIRE(before > 60.0);
    VALUE_LIMIT = 50.0;
    for (int turn = 0; turn < 20; ++turn) simulation.rein_in(grazer, senses, grazer.brain->values(senses));
    CHECK(grazer.brain->values(senses)[Eat] < before);  // pulled back toward the limit
    VALUE_LIMIT = limit;
}

TEST_CASE("an omnivore is an infant half as long, and an infant feels a quarter of a plant's thorns") {
    const double youth = FEEBLE_YOUTH;
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world(20);
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}}), 5, 5);
    const double half = omnivore.infancy();
    const double share = OMNIVORE_INFANCY;
    OMNIVORE_INFANCY = 1.0;
    CHECK(half == doctest::Approx(share * omnivore.infancy()));
    OMNIVORE_INFANCY = share;
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {{"weapons", 7}}), 6, 5);
    omnivore.age = 0;
    omnivore.grow();
    REQUIRE(omnivore.infant());
    const double as_infant = Simulation::damage(plant, omnivore, true);
    omnivore.age = static_cast<int>(0.5 * omnivore.lifespan);
    omnivore.grow();
    const double grown = Simulation::damage(plant, omnivore, true);
    CHECK(as_infant < grown);  // a quarter, and an infant's toughness besides
    FEEBLE_YOUTH = youth;
}

TEST_CASE("the first Bitzkeys of a world start grown") {
    const double youth = FEEBLE_YOUTH;
    FEEBLE_YOUTH = 0.1;
    Simulation::Settings settings{30, 30, 40, 3};
    Simulation simulation(settings);
    int animals = 0;
    for (const auto& agent : simulation.agents()) {
        if (agent->species == Species::Plant) continue;
        ++animals;
        CHECK_FALSE(agent->infant());
        CHECK_FALSE(agent->feeble);
        CHECK(agent->health == doctest::Approx(agent->max_health));
    }
    CHECK(animals > 0);
    FEEBLE_YOUTH = youth;
}

TEST_CASE("no frail Bitzkey breeds: neither an infant nor the old") {
    const double youth = FEEBLE_YOUTH;
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    grazer.age = 0;
    grazer.grow();
    CHECK(grazer.feeble);
    CHECK_FALSE(grazer.can_breed());  // an infant
    grazer.age = static_cast<int>(std::lround(0.5 * grazer.lifespan));
    grazer.grow();
    CHECK_FALSE(grazer.feeble);
    CHECK(grazer.can_breed());  // grown
    grazer.age = static_cast<int>(AGEING * grazer.lifespan) + 1;
    grazer.grow();
    CHECK(grazer.feeble);
    CHECK_FALSE(grazer.can_breed());  // old
    FEEBLE_YOUTH = youth;
}

TEST_CASE("old age brings feebleness, and its health shrinks to match") {
    FEEBLE_YOUTH = 0.1;
    const double ageing = AGEING;
    Simulation simulation = world();
    Bitzkey& old = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}, {"armour", 5}}), 5, 5);
    old.age = static_cast<int>(AGEING * old.lifespan) + 1;
    old.grow();
    CHECK(old.feeble);
    CHECK(old.trait(Armour) == 2);
    CHECK(old.max_health == doctest::Approx((60 + 90 * 3.0 / 7) * 0.5));
    AGEING = 0.95;  // not yet old, by these rules
    old.grow();
    CHECK_FALSE(old.feeble);
    old.health = old.max_health;
    AGEING = ageing;
    simulation.add_agent(encode_dna(Species::Predator), 10, 10);
    simulation.take_turn();
    CHECK(old.feeble);
    CHECK(old.health <= old.max_health);
}

TEST_CASE("a heading pleases the curious only if it moved") {
    Simulation simulation = world();
    Bitzkey& walker = simulation.add_agent(encode_dna(Species::Grazer, {{"curiosity", 7}}), 5, 0);
    simulation.index_cells();
    Simulation::Situation nothing;
    simulation.act(walker, WalkNorth, nothing);  // the map's edge
    CHECK((walker.y == 0 && walker.reward == 0.0));
    simulation.act(walker, WalkSouth, nothing);
    CHECK((walker.y == 1 && walker.reward == doctest::Approx(CURIOSITY_JOY)));
}

TEST_CASE("an alert pleases only when a herd-mate takes it in") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"trust", 7}, {"empathy", 7}, {"patience", 7}, {"sight", 3}});
    Bitzkey& lookout = simulation.add_agent(dna, 5, 5);
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator), 9, 9);
    simulation.index_cells();
    simulation.alert(lookout, hunter);  // no one to tell
    CHECK(lookout.reward == 0.0);
    Bitzkey& mate = simulation.add_agent(dna, 5, 6);
    simulation.index_cells();
    simulation.alert(lookout, hunter);
    CHECK((lookout.reward == ALERT_JOY && mate.alarm == hunter.identifier));
}

TEST_CASE("learning weights make success memorable, not failure") {
    CHECK((lesson_weight(Hunt, 0.3) == KILL_FOOD_LEARNING && lesson_weight(Hunt, -0.3) == 1.0));
    CHECK((lesson_weight(Eat, 0.3) == PLANT_FOOD_LEARNING && lesson_weight(Eat, -0.3) == 1.0));
    CHECK(lesson_weight(Rest, 0.3) == 1.0);
}

TEST_CASE("a slow death is not blamed on the last choice, nor seen by the herd, but for a famine's lesson") {
    for (const auto& [cause, blamed] : std::vector<std::pair<std::string, bool>>{{"starved", true}, {"froze", false}, {"old age", false}, {"exhausted", true}}) {
        Simulation simulation = world();
        const Dna dna = encode_dna(Species::Grazer, {{"intellect", 7}, {"empathy", 7}, {"sight", 7}});  // seen wherever it went
        Bitzkey& dying = simulation.add_agent(dna, 5, 5);
        Bitzkey& herd_mate = simulation.add_agent(dna, 6, 5);
        simulation.index_cells();
        simulation.think(dying);
        dying.reward = 0.0;
        dying.last_wellbeing = simulation.wellbeing(dying);
        simulation.die(dying, cause);
        CHECK((herd_mate.seen_failure > 0) == blamed);
    }
}

TEST_CASE("growing out of infancy or into old age is no lesson") {
    const GrazersAsOthers as_others;  // the rule for all animals, grazers among them
    FEEBLE_YOUTH = 0.1;
    for (const bool infant : {true, false}) {
        Simulation simulation = world();
        Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
        simulation.add_agent(encode_dna(Species::Predator), 10, 10);
        animal.age = infant ? static_cast<int>(std::lround(0.1 * animal.lifespan)) - 1 : static_cast<int>(AGEING * animal.lifespan);
        animal.grow();
        const bool feeble = animal.feeble;
        animal.health = 0.8 * animal.max_health;
        animal.last_wellbeing = simulation.wellbeing(animal);
        simulation.take_turn();
        CHECK(animal.feeble != feeble);
        // Only the turn's own hunger and healing move its wellbeing; its health's share jumping with its full health does not.
        CHECK(std::abs(simulation.wellbeing(animal) - animal.last_wellbeing) < 0.05);
    }
}

TEST_CASE("every way of moving pays for the distance") {
    Simulation simulation = world();
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"speed", 7}}), 1, 5);
    Bitzkey& prey = simulation.add_agent(encode_dna(Species::Grazer), 9, 5);
    simulation.index_cells();
    hunter.hunger = 10;
    Simulation::Situation toward;
    toward.herd_middle = Cell{prey.x, prey.y};
    simulation.act(hunter, Herd, toward);  // four cells, at its speed
    CHECK(hunter.x == 5);
    CHECK(hunter.hunger == doctest::Approx(10 + hunter.burn * GO_EFFORT * 3));  // every cell past the first
    prey.hunger = 10;
    Simulation::Situation away;
    away.hunter = &hunter;
    simulation.act(prey, Flee, away);
    CHECK(prey.hunger == doctest::Approx(10 + prey.burn * GO_EFFORT * std::max(0, prey.steps - 1)));
}

TEST_CASE("defending is damped by tolerance, as attacking is") {
    Simulation simulation = world();
    std::vector<double> joys;
    for (const int tolerance : {0, 7}) {
        const int y = 2 + 3 * tolerance / 7;
        Bitzkey& defender = simulation.add_agent(encode_dna(Species::Omnivore, {{"aggression", 7}, {"tolerance", tolerance}, {"size", 7}}), 2, y);
        Bitzkey& assailant = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 3, y);
        simulation.index_cells();
        simulation.defend(defender, assailant);
        joys.push_back(defender.reward);
    }
    CHECK(joys[1] == doctest::Approx(joys[0] * 0.25));
}

TEST_CASE("omnivores live alone, in neither herd nor pack, and miss none") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Omnivore, {{"empathy", 7}, {"patience", 7}});
    Bitzkey& first = simulation.add_agent(dna, 5, 5);
    Bitzkey& second = simulation.add_agent(dna, 6, 5);
    const Dna grazer = encode_dna(Species::Grazer, {{"empathy", 7}, {"patience", 7}});
    Bitzkey& one = simulation.add_agent(grazer, 2, 9);
    Bitzkey& other = simulation.add_agent(grazer, 3, 9);
    simulation.index_cells();
    CHECK_FALSE(simulation.herd_mate(first, second));
    CHECK_FALSE(simulation.society(first, second));
    CHECK(simulation.herd_mate(one, other));  // grazers still herd
    Simulation::Situation lonely = simulation.sense(first).situation;
    lonely.herd = false;
    lonely.herd_near = 0;
    const double loneliness = HERD_LONELINESS;
    HERD_LONELINESS = 1.0;
    const double alone = simulation.comfort(first, lonely);
    SOLITARY_OMNIVORES = 0;
    CHECK(simulation.herd_mate(first, second));  // the rule off: they herd again
    CHECK(simulation.comfort(first, lonely) < alone);  // and miss their herd
    SOLITARY_OMNIVORES = 1;
    HERD_LONELINESS = loneliness;
}

TEST_CASE("courting is open, and pays, only when breeding could follow") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"sight", 2}});
    Bitzkey& agent = simulation.add_agent(dna, 2, 5);
    simulation.add_agent(dna, 6, 5);
    simulation.index_cells();
    const double plants_per_grazer = PLANTS_PER_GRAZER;
    const auto offers_court = [&] {
        const auto options = simulation.sense(agent).options;
        return std::find(options.begin(), options.end(), Court) != options.end();
    };
    PLANTS_PER_GRAZER = 1.0;  // no plants at home: breeding couldn't follow
    CHECK_FALSE(offers_court());
    PLANTS_PER_GRAZER = 0.0;
    CHECK(offers_court());
    Simulation::Sensed sensed = simulation.sense(agent);
    simulation.act(agent, Court, sensed.situation);
    CHECK(agent.reward > 0.5 * COURT_JOY);  // courted into reach, to breed
    PLANTS_PER_GRAZER = plants_per_grazer;
}

TEST_CASE("a pack courts and hunts only toward its home temperature, as a herd herds") {
    struct PreyAside {  // the prey at home aside, put back however the test ends
        double was = PREY_PER_PREDATOR;
        PreyAside() { PREY_PER_PREDATOR = 0.0; }
        ~PreyAside() { PREY_PER_PREDATOR = was; }
    } prey_aside;
    Simulation simulation(100, 100, 0, 3);  // cold rows 0-19, medium 20-39, hot 40-59
    const Dna dna = encode_dna(Species::Predator, {{"sight", 7}, {"fertility", 7}, {"temperature", Hot}});
    Bitzkey& predator = simulation.add_agent(dna, 50, 30);  // a step from home
    Bitzkey& prey = simulation.add_agent(encode_dna(Species::Grazer), 50, 42);
    Bitzkey& partner = simulation.add_agent(dna, 52, 42);
    simulation.index_cells();
    const auto offers = [&](int action) {
        const auto options = simulation.sense(predator).options;
        return std::find(options.begin(), options.end(), action) != options.end();
    };
    CHECK((simulation.sense(predator).situation.quarry == &prey && simulation.sense(predator).situation.suitor == &partner));
    CHECK(offers(Hunt));  // toward home: open
    CHECK(offers(Court));
    prey.y = partner.y = 18;  // off toward the cold: closed
    simulation.index_cells();
    CHECK((simulation.sense(predator).situation.quarry == &prey && simulation.sense(predator).situation.suitor == &partner));
    CHECK_FALSE(offers(Hunt));
    CHECK_FALSE(offers(Court));
}

TEST_CASE("an omnivore struck always breaks, and a predator is never overcome by primal fear") {
    Simulation simulation = world();
    Bitzkey& bold = simulation.add_agent(encode_dna(Species::Omnivore, {{"fear", 0}}), 5, 5);  // fearless, and unhurt
    Bitzkey& striker = simulation.add_agent(encode_dna(Species::Predator), 5, 6);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"fear", 0}}), 8, 8);
    simulation.index_cells();
    simulation.struck(bold, striker);
    simulation.struck(grazer, striker);
    CHECK(bold.panicked);  // a coward, whatever its fear
    CHECK_FALSE(grazer.panicked);  // the fearless otherwise never break
    COWARDLY_OMNIVORES = 0;
    bold.panicked = false;
    simulation.struck(bold, striker);
    CHECK_FALSE(bold.panicked);
    COWARDLY_OMNIVORES = 1;
    Bitzkey& small = simulation.add_agent(encode_dna(Species::Predator, {{"size", 0}}), 2, 2);
    Bitzkey& brute = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"strength", 7}, {"weapons", 7}}), 2, 4);
    CHECK(Simulation::disparity(small, brute) > 0.5);
    for (int roll = 0; roll < 50; ++roll) CHECK_FALSE(simulation.primal_fear(small, &brute));  // never overcome
}

TEST_CASE("the grass of a grazer's or omnivore's home band counts toward its plants, as well as it digests grass") {
    Simulation simulation = world(30);  // temperate bands: rows 6-11 and 18-23
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 15, 8);
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore), 16, 8);
    simulation.index_cells();
    CHECK(simulation.home_plants(grazer) == 0.0);  // no plants, no grass
    for (const int x : {2, 3, 4, 5}) simulation.grass_cell(x, 7) = 4;  // sixteen tufts in its band
    simulation.index_cells();
    CHECK(simulation.home_plants(grazer) == doctest::Approx(GRAZING[1] * STANDING_GRASS * 16 / PLANT_MEALS));
    CHECK(simulation.home_fed(omnivore) > 0.0);  // half its share from plants: the grass as plants, less well digested
}

TEST_CASE("an omnivore's litters follow the plants and prey at home, half each") {
    const double small_litters = SMALL_LITTERS, newborn_food = NEWBORN_FOOD, plants = PLANTS_PER_GRAZER, prey = PREY_PER_PREDATOR;
    SMALL_LITTERS = 1.0;
    NEWBORN_FOOD = 0.0;
    PLANTS_PER_GRAZER = 1.0;
    PREY_PER_PREDATOR = 1.0;
    Simulation simulation = world(30);  // temperate bands: rows 6-11 and 18-23
    const Dna dna = encode_dna(Species::Omnivore, {{"fertility", 7}, {"litter", 7}});  // at home in the temperate bands
    Bitzkey& first = simulation.add_agent(dna, 15, 8);
    Bitzkey& second = simulation.add_agent(dna, 15, 9);
    simulation.index_cells();
    CHECK(simulation.home_fed(first) == 0.0);  // nothing to eat at home
    for (const int x : {2, 4, 6, 8}) simulation.add_agent(encode_dna(Species::Plant), x, 7);  // two plants each: half from plants alone
    simulation.index_cells();
    CHECK(simulation.home_fed(first) == 0.5);
    for (const int x : {10, 12, 14, 16}) simulation.add_agent(encode_dna(x == 16 ? Species::Predator : Species::Grazer), x, 11);
    simulation.index_cells();
    CHECK(simulation.home_fed(first) == 1.0);
    for (const auto& agent : simulation.agents()) if (agent->species == Species::Plant) agent->health = 0;
    simulation.index_cells();
    CHECK(simulation.home_fed(first) == 0.5);  // prey alone: half
    simulation.breed(first, second);
    CHECK(first.womb.size() == 3);  // six by their traits, halved
    SMALL_LITTERS = small_litters;
    NEWBORN_FOOD = newborn_food;
    PLANTS_PER_GRAZER = plants;
    PREY_PER_PREDATOR = prey;
}

TEST_CASE("an omnivore has no spines, but an armed grazer does") {
    Simulation simulation = world();
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"weapons", 7}, {"size", 7}}), 2, 2);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"weapons", 7}, {"size", 7}, {"strength", 7}}), 8, 8);
    Bitzkey& first = simulation.add_agent(encode_dna(Species::Predator), 2, 3);
    Bitzkey& second = simulation.add_agent(encode_dna(Species::Predator), 8, 9);
    simulation.index_cells();
    simulation.attack(first, omnivore);
    simulation.attack(second, grazer);
    CHECK(first.health == first.max_health);  // struck an omnivore: unstung
    CHECK(second.health < second.max_health);  // struck a well-armed grazer: stung
}

TEST_CASE("a body rotted away leaves the seed of a plant, at home where it lay") {
    const double corpse_plant = CORPSE_PLANT;
    CORPSE_PLANT = 1.0;  // every body that rots away
    Simulation simulation = world(30);
    Bitzkey& rotted = simulation.add_agent(encode_dna(Species::Grazer), 5, 8);
    Bitzkey& eaten = simulation.add_agent(encode_dna(Species::Grazer), 9, 8);
    simulation.add_agent(encode_dna(Species::Predator), 25, 25);
    simulation.index_cells();
    simulation.die(rotted, "starved");
    simulation.die(eaten, "killed");
    rotted.died_turn = eaten.died_turn = simulation.turn() + 1 - CORPSE_TURNS;  // both gone by the coming turn's end
    eaten.portions = 0;  // eaten to the last portion: nothing left to rot
    simulation.take_turn();
    std::vector<Simulation::Seed> seeds;
    for (const Simulation::Seed& seed : simulation.seeds()) {
        if ((seed.x == 5 || seed.x == 9) && seed.y == 8) seeds.push_back(seed);
    }
    REQUIRE(seeds.size() == 1);
    CHECK(seeds[0].x == 5);
    CHECK(decode_body(seeds[0].dna)[SpeciesTrait] == static_cast<int>(Species::Plant));
    CHECK(decode_climate(seeds[0].dna).temperature == zone_temperature(8, 30));  // at home where it lay
    CORPSE_PLANT = corpse_plant;
}

TEST_CASE("grazers breed at half the cost, and predators take spines half as hard") {
    Simulation simulation = world();
    CHECK((GRAZER_BREEDING_COST == 0.5 && PREDATOR_STING == 0.5));
    CHECK(simulation.add_agent(encode_dna(Species::Grazer, {{"fertility", 0}}), 2, 2).breeding_cost == 25 * GRAZER_BREEDING_COST);
    CHECK(simulation.add_agent(encode_dna(Species::Predator, {{"fertility", 0}}), 4, 4).breeding_cost == 25 * HUNTER_BREEDING_COST);
    const double sting = PREDATOR_STING;
    std::vector<double> stung;
    for (const auto& [share, x] : {std::pair{1.0, 2}, std::pair{sting, 8}}) {  // the same blow, its spines taken in full, then half as hard
        Bitzkey& spiny = simulation.add_agent(encode_dna(Species::Grazer, {{"weapons", 7}, {"size", 7}, {"strength", 7}}), x, 8);
        Bitzkey& striker = simulation.add_agent(encode_dna(Species::Predator), x, 9);
        simulation.index_cells();
        PREDATOR_STING = share;
        simulation.attack(striker, spiny);
        stung.push_back(striker.max_health - striker.health);
    }
    PREDATOR_STING = sting;
    CHECK(stung[0] > 0);
    CHECK(stung[1] == doctest::Approx(stung[0] * 0.5));
}

TEST_CASE("a carrion-eater scales into a coward, and away from hunting") {
    Simulation simulation = world();
    Bitzkey& scavenger = simulation.add_agent(encode_dna(Species::Grazer, {{"carrion", 7}, {"fear", 0}}), 2, 2);  // fearless, but a carrion-eater
    Bitzkey& middling = simulation.add_agent(encode_dna(Species::Grazer, {{"carrion", 3}, {"fear", 0}}), 8, 8);
    Bitzkey& striker = simulation.add_agent(encode_dna(Species::Predator), 2, 3);
    simulation.index_cells();
    CHECK((scavenger.scavenger() == 1.0 && middling.scavenger() == 0.0));
    simulation.struck(scavenger, striker);
    simulation.struck(middling, striker);
    CHECK(scavenger.panicked);  // always breaks, like an omnivore
    CHECK_FALSE(middling.panicked);
    const double aversion = CARRION_AVERSION;
    std::vector<double> odds;
    for (const double level : {0.0, 1.0}) {  // the same world twice, without and with the aversion
        CARRION_AVERSION = level;
        Simulation again = world();
        Bitzkey& hunter = again.add_agent(encode_dna(Species::Predator, {{"carrion", 7}, {"sight", 3}}), 5, 5);
        again.add_agent(encode_dna(Species::Grazer), 5, 8);
        again.index_cells();
        const auto sensed = again.sense(hunter);
        REQUIRE(std::find(sensed.options.begin(), sensed.options.end(), Hunt) != sensed.options.end());
        again.think(hunter);
        odds.push_back(hunter.odds[Hunt]);
    }
    CARRION_AVERSION = aversion;
    CHECK(odds[1] < odds[0]);  // it naturally shies from hunting
}

TEST_CASE("a scarce species breeds more cheaply, down to a third when rare, and grazers to a ninth") {
    RARE_BREEDING_COST = 1.0 / 3;
    GRAZER_RARE_BREEDING_COST = 1.0 / 9;
    CHECK((scarcity_share(100) == 1.0 && scarcity_share(250) == 1.0));
    CHECK((scarcity_share(10) == 1.0 / 3 && scarcity_share(3) == 1.0 / 3));
    CHECK(scarcity_share(55) == doctest::Approx(2.0 / 3));  // halfway
    CHECK((scarcity_share(300, Species::Grazer) == 1.0 && scarcity_share(10, Species::Grazer) == 1.0 / 9));  // grazers' from 300
    CHECK(scarcity_share(155, Species::Grazer) == doctest::Approx(1.0 / 9 + (8.0 / 9) * 145 / 290));
    Simulation simulation = world();
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"fertility", 0}}), 2, 2);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"fertility", 0}}), 8, 8);
    const double usual = omnivore.breeding_price(), usual_grazer = grazer.breeding_price();
    simulation.index_cells();  // one of each: rare
    CHECK(omnivore.breeding_price() == doctest::Approx(usual / 3));
    CHECK(grazer.breeding_price() == doctest::Approx(usual_grazer / 9));
    for (int x = 0; x < 10; ++x) {
        for (int y = 1; y <= 10; ++y) {
            if (!(x == 2 && y == 2)) simulation.add_agent(encode_dna(Species::Omnivore), x, y);
        }
    }
    simulation.index_cells();  // a hundred omnivores: common again
    CHECK(omnivore.breeding_price() == usual);
}

TEST_CASE("a predator is an infant half as long") {
    const GrazersAsOthers as_others;  // the rule for all animals, grazers among them
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world();
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}}), 2, 2);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 8, 8);
    for (Bitzkey* animal : {&predator, &grazer}) {
        animal->age = static_cast<int>(0.07 * animal->lifespan);  // past a predator's 5%, within the usual 10%
        animal->grow();
    }
    CHECK_FALSE(predator.feeble);
    CHECK(grazer.feeble);
    predator.age = static_cast<int>(0.04 * predator.lifespan);
    predator.grow();
    CHECK(predator.feeble);
}

TEST_CASE("hunters need their food, full litters need four times it, and the last prey are spared") {
    const double full = FULL_LITTER_FOOD, prey_need = PREY_PER_PREDATOR;
    const int rare_prey = RARE_PREY;
    FULL_LITTER_FOOD = 4.0;
    PREDATOR_FULL_LITTER_FOOD = 8.0;
    RARE_PREY = 200;
    PREY_PER_PREDATOR = 1.0;
    Simulation simulation = world(30);  // temperate bands: rows 6-11 and 18-23
    const Dna dna = encode_dna(Species::Predator, {{"fertility", 7}, {"litter", 7}, {"sight", 3}});  // at home in the temperate bands
    Bitzkey& first = simulation.add_agent(dna, 15, 8);
    simulation.add_agent(dna, 15, 9);
    std::vector<Bitzkey*> far;
    for (int x = 0; x < 12; ++x) far.push_back(&simulation.add_agent(encode_dna(Species::Grazer), x, 26));  // twelve prey alive, none at home
    simulation.index_cells();
    const auto offers_breed = [&] {
        const auto options = simulation.sense(first).options;
        return std::find(options.begin(), options.end(), Breed) != options.end();
    };
    CHECK_FALSE(offers_breed());  // below its need at home: no breeding, as for a grazer
    for (const int x : {2, 4}) simulation.add_agent(encode_dna(Species::Grazer), x, 10);  // two prey at home for two predators: just its need
    simulation.index_cells();
    CHECK(simulation.home_fed(first) == 0.125);  // an eighth of a predator's full litter at the need
    CHECK(offers_breed());
    for (Bitzkey* grazer : far) grazer->health = 0;  // the prey dying out: only the two at home left
    simulation.index_cells();
    CHECK(first.population == 2);  // it knows its own numbers
    CHECK_FALSE(offers_breed());  // prey under twice its own numbers: it spares them
    FULL_LITTER_FOOD = full;
    RARE_PREY = rare_prey;
    PREY_PER_PREDATOR = prey_need;
}

TEST_CASE("a glut of predators turns them on other kinds, then their own") {
    const int glut = PREDATOR_GLUT;
    PREDATOR_GLUT = 3;  // a glut of three predators, for a small world
    Simulation simulation = world();
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"empathy", 7}, {"tolerance", 7}, {"patience", 7}}), 5, 5);  // loath to
    Bitzkey& kin = simulation.add_agent(hunter.dna, 5, 6);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"strength", 7}, {"armour", 7}, {"weapons", 7}, {"speed", 7}, {"sight", 7}}),
                                          6, 5);  // another kind: its ring far apart
    CHECK_FALSE(Simulation::same_kind(hunter, other));
    hunter.hunger = 50;
    struct Step {
        int count;
        bool other_prey, kin_prey;
    };
    for (const Step& step : {Step{3, false, false}, Step{6, true, false}, Step{8, true, true}}) {  // at it, twice it, past it
        for (const auto& extra : simulation.agents()) if (extra->identifier > 2) extra->health = 0;
        for (int x = 0; x < step.count - 3; ++x) simulation.add_agent(encode_dna(Species::Predator), x, 10);
        simulation.index_cells();
        CHECK(Simulation::is_prey(hunter, other) == step.other_prey);
        CHECK(Simulation::is_prey(hunter, kin) == step.kin_prey);
    }
    PREDATOR_GLUT = glut;
}

TEST_CASE("predators turn on other kinds, then their own, as their prey die out") {
    const int rare_prey = RARE_PREY;
    RARE_PREY = 500;  // three predators: rare under 15 prey, famine from 30
    Simulation simulation = world(30);
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"empathy", 7}, {"tolerance", 7}, {"patience", 7}}), 5, 5);  // loath to
    Bitzkey& kin = simulation.add_agent(hunter.dna, 5, 6);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}, {"strength", 7}, {"armour", 7}, {"weapons", 7}, {"speed", 7}, {"sight", 7}}),
                                          6, 5);
    std::vector<Bitzkey*> prey;
    for (int x = 0; x < 30; ++x) prey.push_back(&simulation.add_agent(encode_dna(Species::Grazer), x % 25, 20 + x / 25));
    hunter.hunger = 50;
    struct Step {
        int alive;
        bool other_prey, kin_prey;
    };
    for (const Step& step : {Step{30, false, false}, Step{15, true, false}, Step{0, true, true}}) {  // twice Rare prey, it, none
        for (std::size_t index = static_cast<std::size_t>(step.alive); index < prey.size(); ++index) prey[index]->health = 0;
        simulation.index_cells();
        CHECK(Simulation::is_prey(hunter, other) == step.other_prey);
        CHECK(Simulation::is_prey(hunter, kin) == step.kin_prey);
    }
    RARE_PREY = rare_prey;
}

TEST_CASE("parents pay at least what their young need") {
    FEEBLE_YOUTH = 0.1;
    const double small_litters = SMALL_LITTERS, plants = PLANTS_PER_GRAZER;
    SMALL_LITTERS = 1.0;
    PLANTS_PER_GRAZER = 0.0;
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}, {"size", 4}});
    Bitzkey& first = simulation.add_agent(dna, 5, 5);
    Bitzkey& second = simulation.add_agent(dna, 5, 6);
    for (Bitzkey* parent : {&first, &second}) {
        parent->age = static_cast<int>(std::lround(parent->lifespan / 2));  // grown
        parent->grow();
    }
    simulation.index_cells();
    const double cheap = first.breeding_price();
    simulation.breed(first, second);
    const auto litter = static_cast<double>(first.womb.size());
    CHECK(litter * NEWBORN_FOOD / 2 > cheap);  // a litter needs more than breeding costs them
    CHECK(first.hunger == doctest::Approx(litter * NEWBORN_FOOD / 2));  // so each paid its half of the young's food
    for (const Bitzkey::Young& young : first.womb) CHECK(young.energy / first.stomach == doctest::Approx(NEWBORN_FOOD));
    SMALL_LITTERS = small_litters;
    PLANTS_PER_GRAZER = plants;
}

TEST_CASE("a grown animal feeds the hungriest infant of its kind close by") {
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world();
    Bitzkey& adult = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 4}}), 5, 5);
    adult.age = static_cast<int>(std::lround(adult.lifespan / 2));
    adult.grow();
    Bitzkey& hungry = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 4}}), 6, 5);
    Bitzkey& fed = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 4}}), 5, 6);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 4}}), 4, 5);  // another species: not its to feed
    Bitzkey& far = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 4}}), 10, 10);
    simulation.index_cells();
    CHECK((hungry.infant() && fed.infant() && stranger.infant() && far.infant() && !adult.infant()));
    hungry.hunger = 60;
    fed.hunger = 20;
    stranger.hunger = 90;
    far.hunger = 99;
    adult.hunger = 10;
    simulation.nurse(adult);
    CHECK(hungry.hunger == doctest::Approx(60 - hungry.burn));  // the hungriest close by, a turn's burn
    CHECK((fed.hunger == 20 && stranger.hunger == 90 && far.hunger == 99));
    CHECK(adult.hunger == doctest::Approx(10 + hungry.burn * hungry.stomach / adult.stomach));  // from its own stomach
    adult.hunger = NURSING_LIMIT - 0.01;  // too hungry itself
    simulation.nurse(adult);
    CHECK(hungry.hunger == doctest::Approx(60 - hungry.burn));
    simulation.nurse(hungry);  // an infant feeds no one
    CHECK(fed.hunger == 20);
}

TEST_CASE("an infant keeps close to its kind, even a loner's") {
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Omnivore, {{"empathy", 7}, {"patience", 7}, {"sight", 3}});
    Bitzkey& infant = simulation.add_agent(dna, 2, 5);
    std::vector<Bitzkey*> grown;
    for (const int x : {4, 5}) {
        Bitzkey& adult = simulation.add_agent(dna, x, 5);
        adult.age = static_cast<int>(std::lround(adult.lifespan / 2));
        adult.grow();
        grown.push_back(&adult);
    }
    simulation.index_cells();
    CHECK(simulation.herd_mate(infant, *grown[0]));  // a solitary omnivore's infant herds with its kind
    CHECK_FALSE(simulation.herd_mate(*grown[0], *grown[1]));  // though grown omnivores still don't
    const auto options = simulation.sense(infant).options;
    CHECK(std::find(options.begin(), options.end(), Herd) != options.end());  // two cells off their middle: it herds
}

TEST_CASE("an omnivore hunts predators only with no other food near") {
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world(20);
    simulation.clear_grass();
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"strength", 7}, {"weapons", 7}}), 10, 10);
    hunter.age = static_cast<int>(std::lround(hunter.lifespan / 2));
    hunter.grow();
    Bitzkey& target = simulation.add_agent(encode_dna(Species::Predator, {{"size", 0}}), 11, 10);
    target.age = static_cast<int>(std::lround(target.lifespan / 2));  // grown: no infant to guard
    target.grow();
    simulation.index_cells();
    simulation.survey(hunter);
    CHECK(Simulation::is_prey(hunter, target));  // nothing else to eat: a predator will do
    simulation.grass_cell(13, 10) = 1;  // a grassy cell near
    simulation.survey(hunter);
    CHECK_FALSE(Simulation::is_prey(hunter, target));
    simulation.grass_cell(13, 10) = 0;
    simulation.add_agent(encode_dna(Species::Plant), 10, 14);  // or a plant
    simulation.index_cells();
    simulation.survey(hunter);
    CHECK_FALSE(Simulation::is_prey(hunter, target));
}

TEST_CASE("a grown predator guards the infants of its kind") {
    FEEBLE_YOUTH = 0.1;
    Simulation simulation = world(20);
    simulation.clear_grass();
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"strength", 7}, {"weapons", 7}}), 10, 10);
    hunter.age = static_cast<int>(std::lround(hunter.lifespan / 2));
    hunter.grow();
    Bitzkey& infant = simulation.add_agent(encode_dna(Species::Predator, {{"size", 0}}), 11, 10);
    simulation.index_cells();
    simulation.survey(hunter);
    CHECK((infant.infant() && !infant.guarded && Simulation::is_prey(hunter, infant)));  // alone: prey
    Bitzkey& parent = simulation.add_agent(infant.dna, 12, 11);
    parent.age = static_cast<int>(std::lround(parent.lifespan / 2));
    parent.grow();
    simulation.index_cells();
    CHECK((infant.guarded && !parent.guarded));
    CHECK_FALSE(Simulation::is_prey(hunter, infant));  // guarded: prey to no one
}

TEST_CASE("a parent is glad of its infants close by, grieves for one that dies, and its young know their parents") {
    const double newborn_food = NEWBORN_FOOD, plants_per_grazer = PLANTS_PER_GRAZER, feeble_youth = FEEBLE_YOUTH;
    NEWBORN_FOOD = 0;
    PLANTS_PER_GRAZER = 0;
    FEEBLE_YOUTH = 0.1;  // young are infants for a tenth of their lives, as in a world
    Simulation simulation = world(20);
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}, {"sight", 2}});
    Bitzkey& mother = simulation.add_agent(dna, 5, 5);
    Bitzkey& father = simulation.add_agent(dna, 5, 6);
    simulation.index_cells();
    CHECK(simulation.sense(mother).senses[SenseYoungNear] == 0.0);
    simulation.breed(mother, father);
    simulation.give_birth(mother);
    REQUIRE(simulation.agents().size() > 3);
    Bitzkey& infant = *simulation.agents()[2];
    CHECK((infant.mother == mother.identifier && infant.father == father.identifier && infant.infant()));
    CHECK((simulation.find_agent(infant.identifier) == &infant && simulation.find_agent(9999) == nullptr));

    simulation.index_cells();
    const Simulation::Sensed sensed = simulation.sense(mother);
    const int young = std::min(3, sensed.situation.young_near);
    CHECK(young >= 1);
    CHECK(sensed.senses[SenseYoungNear] == doctest::Approx(young / 3.0));
    Simulation::Situation without = sensed.situation;
    without.young_near = 0;
    CHECK(simulation.comfort(mother, sensed.situation) - simulation.comfort(mother, without) ==
          doctest::Approx(PARENT_JOY * (0.5 + mother.feeling(Empathy)) * young / 3));

    mother.reward = father.reward = 0;
    simulation.die(infant, "killed");
    CHECK(mother.reward == doctest::Approx(-PARENT_GRIEF * (0.5 + mother.feeling(Empathy))));
    CHECK(father.reward == doctest::Approx(-PARENT_GRIEF * (0.5 + father.feeling(Empathy))));

    Bitzkey& grown = *simulation.agents()[3];
    grown.age = static_cast<int>(grown.lifespan / 2);  // no longer an infant
    mother.reward = 0;
    simulation.die(grown, "killed");
    CHECK(mother.reward == 0.0);  // a parent grieves for its infants only
    NEWBORN_FOOD = newborn_food;
    PLANTS_PER_GRAZER = plants_per_grazer;
    FEEBLE_YOUTH = feeble_youth;
}

TEST_CASE("grazers rest after breeding, and a hunter regrets killing a mother carrying young") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 0}});
    Bitzkey& first = simulation.add_agent(dna, 5, 5);
    Bitzkey& second = simulation.add_agent(dna, 5, 6);
    simulation.index_cells();
    simulation.breed(first, second);
    CHECK((first.cooldown == static_cast<int>(60 * BREED_COOLDOWN) && second.cooldown == first.cooldown));  // the least fertile rest longest
    CHECK(!first.can_breed());

    const double restraint = HUNTER_RESTRAINT;
    HUNTER_RESTRAINT = 0;  // remorse alone here; restraint has its own test
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator), 6, 5);
    hunter.reward = 0;
    REQUIRE(!first.womb.empty());
    simulation.die(first, "killed", &hunter, "hunting");
    CHECK(hunter.reward == doctest::Approx(-PREGNANT_REMORSE * (0.5 + hunter.feeling(Empathy))));
    hunter.reward = 0;
    simulation.die(second, "killed", &hunter, "hunting");  // the father carried none
    CHECK(hunter.reward == 0.0);
    HUNTER_RESTRAINT = restraint;
}

TEST_CASE("a large body costs: it is hungrier, starves faster, matures later, and can't hide from a hunter") {
    const GrazersAsOthers as_others;  // the rule for all animals, grazers among them
    const Dna small_dna = encode_dna(Species::Grazer, {{"size", 0}}), large_dna = encode_dna(Species::Grazer, {{"size", 7}});
    SIZE_HUNGER = 0.0;
    const Bitzkey small_plain(1, small_dna, 0, 0), large_plain(2, large_dna, 0, 0);
    SIZE_HUNGER = 1.0;
    const Bitzkey small(3, small_dna, 0, 0), large(4, large_dna, 0, 0);
    CHECK(small.burn == doctest::Approx(small_plain.burn));  // size 0: no more than it was
    CHECK(large.burn == doctest::Approx(2 * large_plain.burn));  // size 7: twice as hungry

    FEEBLE_YOUTH = 0.1;
    SMALL_MATURITY = 0.5;
    const Bitzkey young_small(5, small_dna, 0, 0), young_large(6, large_dna, 0, 0);
    CHECK(young_small.infancy() == doctest::Approx(0.1 * 0.5 * young_small.lifespan));  // half as long as its lifespan makes it
    CHECK(young_large.infancy() == doctest::Approx(0.1 * young_large.lifespan));        // the largest, the whole of it
    FEEBLE_YOUTH = 0.0;

    Simulation simulation = world();
    Bitzkey& starving_small = simulation.add_agent(small_dna, 3, 3);
    Bitzkey& starving_large = simulation.add_agent(large_dna, 9, 9);
    simulation.index_cells();
    for (Bitzkey* agent : {&starving_small, &starving_large}) agent->hunger = 100;
    const double small_before = starving_small.health / starving_small.max_health, large_before = starving_large.health / starving_large.max_health;
    const double climate_damage = CLIMATE_DAMAGE;
    CLIMATE_DAMAGE = 0;  // starving alone
    simulation.take_turn();
    CLIMATE_DAMAGE = climate_damage;
    const double small_lost = small_before - starving_small.health / starving_small.max_health;
    const double large_lost = large_before - starving_large.health / starving_large.max_health;
    // The largest wastes away twice as fast; resting through the turn, if either does, heals a little back.
    CHECK(large_lost >= 1.5 * small_lost);

    SMALL_HIDING = 1.0;  // at the smallest, a blow always misses; at the largest, never
    Simulation hunt = world();
    Bitzkey& hunter = hunt.add_agent(encode_dna(Species::Predator, {{"strength", 7}, {"weapons", 7}}), 5, 5);
    Bitzkey& tiny = hunt.add_agent(small_dna, 5, 6);
    Bitzkey& huge = hunt.add_agent(large_dna, 6, 5);
    hunt.index_cells();
    const double tiny_health = tiny.health, huge_health = huge.health;
    hunt.attack(hunter, tiny);
    CHECK((tiny.health == tiny_health && hunter.last_action == "missed"));
    hunt.attack(hunter, huge);
    CHECK(huge.health < huge_health);
    SMALL_HIDING = 0.0;
}

TEST_CASE("ties between targets equally near favour no side: east and west, north and south, each half the time") {
    Simulation simulation = world();
    simulation.grass_cell(4, 5) = simulation.grass_cell(6, 5) = 1;  // west and east, one step each
    std::set<int> columns, sides;
    for (int index = 0; index < 4; ++index) {
        Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
        columns.insert(simulation.sense(grazer).situation.grass->x);
        sides.insert(simulation.tie_side(grazer).x * 2 + simulation.tie_side(grazer).y);
    }
    CHECK(columns == std::set<int>{4, 6});
    CHECK(sides.size() == 4);  // four animals in a row: every pairing of east or west with north or south
    simulation.clear_grass();
    simulation.grass_cell(5, 4) = simulation.grass_cell(5, 6) = 1;  // north and south
    std::set<int> rows;
    for (int index = 0; index < 4; ++index) rows.insert(simulation.sense(simulation.add_agent(encode_dna(Species::Grazer), 5, 5)).situation.grass->y);
    CHECK(rows == std::set<int>{4, 6});
}

TEST_CASE("food is carried up to size + 1 portions, dropped in piles, and taken or eaten from them by any") {
    const double active = ACTIVE_SHARE;
    ACTIVE_SHARE = 1.0;  // none asleep
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    Bitzkey& carrier = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 1}}), 10, 10);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    const auto offered = [](const auto& sensed, int action) { return std::find(sensed.options.begin(), sensed.options.end(), action) != sensed.options.end(); };
    CHECK(carrier.capacity() == carrier.trait(Size) + 1);
    simulation.add_to_pile(10, 10, true, carrier.capacity() + 1);
    simulation.add_to_pile(13, 10, false, 2);
    simulation.index_cells();
    for (int portion = 0; portion < carrier.capacity(); ++portion) {
        auto sensed = simulation.sense(carrier);
        REQUIRE(offered(sensed, TakeMeat));
        simulation.act(carrier, TakeMeat, sensed.situation);
    }
    CHECK(carrier.carried_meat == carrier.capacity());
    CHECK(simulation.meat_pile_at(10, 10) == 1);
    auto full = simulation.sense(carrier);
    CHECK_FALSE(offered(full, TakeMeat));  // no room for more
    CHECK(full.senses[SenseLoad] == doctest::Approx(1.0));
    simulation.act(carrier, DropMeat, full.situation);
    CHECK(simulation.meat_pile_at(10, 10) == 2);
    CHECK(carrier.last_action == "dropped meat");
    other.hunger = 80;  // a grazer too eats from a pile, the one that fills it more
    auto grazer = simulation.sense(other);
    CHECK(grazer.senses[SenseFruitPileCloseness] > 0);
    simulation.act(other, EatPile, grazer.situation);
    CHECK(simulation.meat_pile_at(10, 10) == 1);
    CHECK(simulation.fruit_pile_at(13, 10) == 2);
    CHECK(other.hunger < 80);
    const int carried = carrier.carried_meat;
    carrier.health = 0;
    simulation.die(carrier, "killed");  // what it carried falls where it died
    CHECK(simulation.meat_pile_at(10, 10) == 1 + carried);
    CHECK(carrier.carried_meat == 0);
    ACTIVE_SHARE = active;
}

TEST_CASE("a pile spoils once left long enough") {
    const double lasts = PILE_LASTS;
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    simulation.add_to_pile(3, 4, false, 2);
    simulation.spoil_piles();
    CHECK(simulation.fruit_pile_at(3, 4) == 2);
    PILE_LASTS = 0;
    simulation.spoil_piles();
    CHECK(simulation.fruit_pile_at(3, 4) == 0);
    CHECK(simulation.carrying[Simulation::Spoiled].load() == 2);
    PILE_LASTS = lasts;
}

TEST_CASE("an animal may eat what it carries") {
    const double active = ACTIVE_SHARE;
    ACTIVE_SHARE = 1.0;
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    Bitzkey& carrier = simulation.add_agent(encode_dna(Species::Omnivore), 10, 10);
    carrier.carried_fruit = 1;
    carrier.hunger = 0;
    auto fed = simulation.sense(carrier);
    CHECK(std::find(fed.options.begin(), fed.options.end(), EatCarried) != fed.options.end());
    carrier.hunger = 90;
    auto hungry = simulation.sense(carrier);
    CHECK(std::find(hungry.options.begin(), hungry.options.end(), EatCarried) != hungry.options.end());
    simulation.act(carrier, EatCarried, hungry.situation);
    CHECK(carrier.carried_fruit == 0);
    CHECK(carrier.hunger < 90);
    ACTIVE_SHARE = active;
}

TEST_CASE("meat is taken from a fresh kill and fruit from a plant, as portions of them") {
    const double active = ACTIVE_SHARE;
    ACTIVE_SHARE = 1.0;
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Omnivore), 10, 10);
    Bitzkey& body = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 11, 10);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant), 9, 10);
    simulation.index_cells();
    body.health = 0;
    simulation.die(body, "killed");
    const int portions = body.portions;
    auto sensed = simulation.sense(hunter);
    simulation.act(hunter, TakeMeat, sensed.situation);
    CHECK(hunter.carried_meat == 1);
    CHECK(body.portions == portions - 1);
    const double health = plant.health;
    auto again = simulation.sense(hunter);
    simulation.act(hunter, TakeFruit, again.situation);
    CHECK(hunter.carried_fruit == 1);
    CHECK(plant.health == health);  // a fruit picked, the plant unhurt
    CHECK(Simulation::fruit_left(plant) == Simulation::fruit_capacity(plant) - 1);
    ACTIVE_SHARE = active;
}

TEST_CASE("an animal's load and the piles are kept in a saved world") {
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    Bitzkey& carrier = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    carrier.carried_fruit = 1;
    simulation.add_to_pile(3, 4, true, 2);
    simulation.add_to_pile(3, 4, false, 5);
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    CHECK(loaded->meat_pile_at(3, 4) == 2);
    CHECK(loaded->fruit_pile_at(3, 4) == 5);
    CHECK(loaded->agents().front()->carried_fruit == 1);
}

TEST_CASE("an elder gives a willing student a copy of its brain, once, and it fits the student") {
    const double active = ACTIVE_SHARE, trusting = STUDENT_TRUST;
    ACTIVE_SHARE = 1.0;  // none asleep
    STUDENT_TRUST = 0.0;
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    Bitzkey& elder = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& student = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", STUDENT_INTELLECT}}), 11, 10);
    elder.age = static_cast<int>(AGEING * elder.lifespan) + 1;
    student.age = 10;
    elder.reward = 0;
    auto sensed = simulation.sense(elder);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Teach) != sensed.options.end());
    CHECK(sensed.senses[SenseStudentNear] == doctest::Approx(1.0 / 3));
    CHECK(simulation.sense(student).senses[SenseElderAge] == doctest::Approx(std::min(1.0, static_cast<double>(elder.age) / YEAR_LENGTH)));
    const std::vector<int> studied = {student.brain->depth(), student.brain->width()};
    simulation.act(elder, Teach, sensed.situation);
    simulation.teach_all();
    CHECK(student.taught_by == elder.identifier);
    CHECK(std::vector<int>{student.brain->depth(), student.brain->width()} == studied);
    CHECK(student.brain->output_biases == elder.brain->output_biases);
    CHECK(student.brain != elder.brain);  // a copy, to go its own way
    CHECK(elder.reward > 0);
    CHECK(student.known[0].regard > 0);
    auto again = simulation.sense(elder);
    CHECK(std::find(again.options.begin(), again.options.end(), Teach) == again.options.end());  // taught once in its life
    ACTIVE_SHARE = active;
    STUDENT_TRUST = trusting;
}

TEST_CASE("the young, the old and the distrustful aren't taught") {
    const double active = ACTIVE_SHARE, trusting = STUDENT_TRUST;
    ACTIVE_SHARE = 1.0;
    STUDENT_TRUST = 2.0;  // none so trusting
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    Bitzkey& elder = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& student = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", STUDENT_INTELLECT}}), 11, 10);
    elder.age = static_cast<int>(AGEING * elder.lifespan) + 1;
    student.age = 10;
    const auto offered = [&] {
        const auto options = simulation.sense(elder).options;
        return std::find(options.begin(), options.end(), Teach) != options.end();
    };
    CHECK_FALSE(offered());
    STUDENT_TRUST = 0.0;
    CHECK(offered());
    student.age = elder.age;
    CHECK_FALSE(offered());  // no younger than half its age
    student.age = 10;
    elder.age = static_cast<int>(AGEING * elder.lifespan);
    CHECK_FALSE(offered());  // not yet feeble with age
    elder.age += 1;
    const int bright = STUDENT_INTELLECT;
    STUDENT_INTELLECT = 8;  // none so bright
    CHECK_FALSE(offered());
    STUDENT_INTELLECT = bright;
    ACTIVE_SHARE = active;
    STUDENT_TRUST = trusting;
}

TEST_CASE("a parent feeds its hungry infants within its sight full, at no cost to it, and is glad of it") {
    FEEBLE_YOUTH = 1.0 / 30;  // infants again
    Simulation simulation(Simulation::Settings{30, 30, 0, 1});
    Bitzkey& parent = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hungry = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& peckish = simulation.add_agent(encode_dna(Species::Grazer), 10, 11);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Grazer), 9, 10);
    parent.age = static_cast<int>(parent.lifespan / 2);
    parent.children = 2;
    for (Bitzkey* child : {&hungry, &peckish}) child->mother = parent.identifier;
    for (Bitzkey* young : {&hungry, &peckish, &stranger}) young->age = 0;
    hungry.hunger = 80;
    peckish.hunger = 10;
    stranger.hunger = 90;
    parent.hunger = 40;
    parent.reward = 0;
    auto sensed = simulation.sense(parent);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), FeedYoung) != sensed.options.end());
    simulation.act(parent, FeedYoung, sensed.situation);
    CHECK((hungry.hunger == 0 && peckish.hunger == 0));  // its own, all fed full
    CHECK(stranger.hunger == 90);                        // not another's
    CHECK(parent.hunger == 40);                          // at no cost
    CHECK(parent.reward == doctest::Approx(FEEDING_JOY * (0.5 + parent.feeling(Empathy)) * 0.9));
    CHECK(parent.last_action == "fed its young");
    auto again = simulation.sense(parent);
    CHECK(std::find(again.options.begin(), again.options.end(), FeedYoung) == again.options.end());  // none hungry now
}

TEST_CASE("a call is heard by those within its reach, the louder the nearer, and a larger caller carries further") {
    Simulation simulation = world(40);
    Bitzkey& small = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 0}}), 10, 10);
    Bitzkey& large = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 30, 30);
    CHECK(call_reach(small) < call_reach(large));
    CHECK(call_reach(small) >= 1);
    Bitzkey& near = simulation.add_agent(encode_dna(Species::Predator), 11, 10);  // any kind hears
    Bitzkey& far = simulation.add_agent(encode_dna(Species::Grazer), 10 + call_reach(small) + 1, 10);
    simulation.index_cells();
    small.call = FirstCall + 2;
    small.call_turn = simulation.turn() - 1;  // called last turn
    const int call = FirstCall + 2;
    const auto heard = simulation.sense(near).senses;
    CHECK(heard[heard_sense(call, HeardLoudness)] == doctest::Approx(1 - 1.0 / (call_reach(small) + 1)));
    CHECK(heard[heard_sense(FirstCall, HeardLoudness)] == 0.0);
    CHECK(heard[heard_sense(call, HeardEast)] < 0);  // the caller lies to its west
    CHECK(heard[heard_sense(call, HeardSouth)] == 0.0);
    CHECK(heard[heard_sense(call, HeardKin)] == 0.0);  // a predator hearing a grazer
    CHECK(simulation.sense(far).senses[heard_sense(call, HeardLoudness)] == 0.0);  // beyond its reach
    Bitzkey& herd_mate = simulation.add_agent(encode_dna(Species::Grazer), 10, 11);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Predator), 10, 9);  // the same call, from either side
    simulation.index_cells();
    stranger.call = call;
    stranger.call_turn = simulation.turn() - 1;
    CHECK(simulation.sense(herd_mate).senses[heard_sense(call, HeardKin)] == 1.0);  // its own kind, nearest
    CHECK(simulation.sense(herd_mate).senses[heard_sense(call, HeardSouth)] < 0);  // and from the north
    small.call_turn = stranger.call_turn = simulation.turn() - 2;  // an old call is no longer heard
    CHECK(simulation.sense(near).senses[heard_sense(call, HeardLoudness)] == 0.0);
}

TEST_CASE("addressing: an animal goes beside one it knows and says its call to that one alone, heard over louder calls") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& kin_stranger = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);  // nearer, but unknown
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Grazer), 10, 12);       // further, but known
    speaker.known.push_back(Acquaintance{friend_.identifier, REGARD_STRONG, 0});
    simulation.index_cells();
    auto sensed = simulation.sense(speaker);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Address) != sensed.options.end());
    CHECK(sensed.situation.addressee == &friend_);  // one it knows before a nearer stranger
    simulation.act(speaker, Address, sensed.situation);
    CHECK(std::abs(speaker.x - friend_.x) + std::abs(speaker.y - friend_.y) == 1);  // beside it, no nearer
    CHECK(speaker.address_to == friend_.identifier);
    CHECK(speaker.last_action == "spoke to one");
    // Its call, said that turn, heard the next: by the one addressed alone, over a louder call close by.
    Bitzkey& shouter = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), friend_.x + 1, friend_.y);
    Bitzkey& bystander = simulation.add_agent(encode_dna(Species::Grazer), speaker.x - 1, speaker.y);
    simulation.index_cells();
    speaker.call = FirstCall + 1;
    speaker.sounds = {3, -1};
    speaker.call_turn = speaker.address_turn = simulation.turn() - 1;
    shouter.call = FirstCall + 4;
    shouter.call_turn = simulation.turn() - 1;
    const auto heard = simulation.sense(friend_);
    CHECK(heard.senses[SensePointed + Addressed] == 1.0);
    CHECK(heard.senses[heard_sense(FirstCall + 1, HeardLoudness)] == doctest::Approx(0.5));
    CHECK(heard.senses[heard_sense(FirstCall + 3, HeardLoudness)] == doctest::Approx(0.5));  // its second sound
    CHECK(heard.senses[utterance_sense(0, 1)] == 1.0);  // the whisper is the call it takes in, not the shout
    CHECK(heard.senses[utterance_sense(0, 4)] == 0.0);
    CHECK(heard.situation.loudest_from == speaker.identifier);
    CHECK(heard.situation.heard_from == speaker.identifier);
    const auto overheard = simulation.sense(bystander);  // right beside the speaker, yet it hears only the shout
    CHECK(overheard.senses[SensePointed + Addressed] == 0.0);
    CHECK(overheard.senses[heard_sense(FirstCall + 1, HeardLoudness)] == 0.0);
    CHECK(overheard.situation.loudest_from == shouter.identifier);
    speaker.address_to = -1;  // had it not come beside its friend, none would hear it
    CHECK(simulation.sense(friend_).senses[SensePointed + Addressed] == 0.0);
    CHECK(simulation.sense(friend_).situation.loudest_from == shouter.identifier);
    (void)kin_stranger;
}

TEST_CASE("learning a word: spoken to alone by one who pointed, a curious one may say the word back, beside the speaker") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    learner.mind[Curiosity] = TRAIT_MAX;  // curious to the full: always offered
    simulation.index_cells();
    speaker.call = FirstCall + 2;
    speaker.sounds = {0, -1};
    speaker.call_turn = speaker.address_turn = simulation.turn() - 1;
    speaker.address_to = learner.identifier;
    speaker.point = 4;
    speaker.point_turn = simulation.turn() - 1;
    auto sensed = simulation.sense(learner);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Learn) != sensed.options.end());
    CHECK(sensed.situation.learn_by == &speaker);
    CHECK(sensed.situation.learn_thing == 4);
    CHECK(sensed.situation.learn_call == FirstCall + 2);
    CHECK(sensed.situation.learn_sounds[0] == 0);
    simulation.act(learner, Learn, sensed.situation);
    CHECK(learner.last_action == "said a word back");
    CHECK(learner.address_to == speaker.identifier);  // said to the speaker alone
    CHECK(std::abs(learner.x - speaker.x) + std::abs(learner.y - speaker.y) == 1);
    speaker.point_turn = simulation.turn() - 5;  // a word with no finger to it: nothing to guess at
    auto unpointed = simulation.sense(learner);
    CHECK(std::find(unpointed.options.begin(), unpointed.options.end(), Learn) == unpointed.options.end());
    speaker.point_turn = simulation.turn() - 1;
    speaker.address_turn = NEVER_ADDRESSED;  // called aloud to all, not to it alone: not offered either
    auto aloud = simulation.sense(learner);
    CHECK(std::find(aloud.options.begin(), aloud.options.end(), Learn) == aloud.options.end());
}

TEST_CASE("learning a word: a right guess is worth the learn gain to both, at least the learn match, a wrong one nothing") {
    const int gpu = USE_GPU;
    USE_GPU = 0;  // its lessons learnt at once, on the CPU
    Simulation simulation = world(40);
    USE_GPU = gpu;
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    speaker.mind[Intellect] = TRAIT_MAX;  // one that learns, whatever the tests' rules
    simulation.index_cells();
    learner.learn_turn = simulation.turn() - 1;
    learner.learn_from = speaker.identifier;
    learner.learn_correct = true;
    std::vector<Bitzkey*> agents{&speaker, &learner};
    std::vector<Simulation::Sensed> now{simulation.sense(speaker), simulation.sense(learner)};
    simulation.gauge_understanding(agents, now);
    // It read no finger: the least a right guess counts, times both their intellects, each at least 1.
    const double minds = std::max(1, static_cast<int>(learner.mind[Intellect])) * static_cast<double>(TRAIT_MAX);
    CHECK(learner.learn_gain == doctest::Approx(LEARN_GAIN * LEARN_MATCH * minds));
    CHECK(speaker.learn_bonus == doctest::Approx(LEARN_GAIN * LEARN_MATCH * minds));
    learner.mind[Intellect] = 0;  // the dullest counts as 1
    simulation.gauge_understanding(agents, now);
    CHECK(speaker.learn_bonus == doctest::Approx(LEARN_GAIN * LEARN_MATCH * TRAIT_MAX));
    learner.learn_correct = false;
    simulation.gauge_understanding(agents, now);
    CHECK(speaker.learn_bonus == 0.0);  // a wrong guess: nothing
    // The speaker's held call and point, settled with and without a right guess: the right guess teaches them higher.
    const auto settled = [&](bool right) {
        learner.learn_correct = right;
        simulation.gauge_understanding(agents, now);
        speaker.call_senses = now[0].senses;
        speaker.call_outputs = {call_output(FirstCall + 2), -1, -1};
        speaker.held_call_target = 0.0;
        speaker.held_point = 4;
        speaker.held_learn = 0.0;
        speaker.understood_sum = 0.0;
        speaker.understood_count = 1;  // one hearer, no less surprised
        speaker.call_held = true;
        const auto before = std::make_shared<Brain>(*speaker.brain);
        simulation.settle_call(speaker);
        const Values values = speaker.brain->values(speaker.call_senses);
        speaker.brain = before;
        return std::pair{values[call_output(FirstCall + 2)], values[POINT + 4]};
    };
    const auto [call_wrong, point_wrong] = settled(false);
    const auto [call_right, point_right] = settled(true);
    CHECK(call_right > call_wrong);
    CHECK(point_right > point_wrong);
}

TEST_CASE("learning a word: a wrong guess, corrected by the speaker saying it again, is worth a share, taught as the right pairing") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    simulation.index_cells();
    learner.learn_turn = simulation.turn() - 2;  // said back, wrongly, two turns ago
    learner.learn_from = speaker.identifier;
    learner.learn_correct = false;
    learner.learn_call = FirstCall + 1;
    speaker.word_turn = simulation.turn() - 1;  // and the speaker said it again to it last turn
    speaker.word_tries = 1;
    speaker.word_call = FirstCall + 1;
    speaker.word_point = 6;
    speaker.address_to = learner.identifier;
    std::vector<Bitzkey*> agents{&speaker, &learner};
    std::vector<Simulation::Sensed> now{simulation.sense(speaker), simulation.sense(learner)};
    simulation.gauge_understanding(agents, now);
    const double minds = std::max(1, static_cast<int>(learner.mind[Intellect])) * static_cast<double>(std::max(1, static_cast<int>(speaker.mind[Intellect])));
    CHECK(learner.corrected_gain == doctest::Approx(LEARN_CORRECTED * LEARN_GAIN * LEARN_MATCH * minds));
    CHECK(learner.corrected_thing == 6);  // the thing the speaker meant
    speaker.word_call = FirstCall + 3;  // another word said: no correction of this one
    simulation.gauge_understanding(agents, now);
    CHECK(learner.corrected_gain == 0.0);
    speaker.word_call = FirstCall + 1;
    learner.learn_correct = true;  // guessed right: nothing to correct
    simulation.gauge_understanding(agents, now);
    CHECK(learner.corrected_gain == 0.0);
}

TEST_CASE("learning a word: the cleverest saying a word back always point at what the speaker meant") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    learner.mind[Intellect] = TRAIT_MAX;
    learner.mind[Curiosity] = TRAIT_MAX;
    simulation.index_cells();
    int tries = 0, right = 0;
    for (int turn = 0; turn < 60; ++turn) {
        learner.mind[Intellect] = TRAIT_MAX;  // held at the cleverest: a mind drifts with what it lives
        speaker.call = FirstCall + 2;  // its word, said to the learner alone last turn, pointing at a thing
        speaker.sounds = {0, -1};
        speaker.call_turn = speaker.address_turn = simulation.turn();
        speaker.address_to = learner.identifier;
        speaker.point = 3;
        speaker.point_turn = simulation.turn();
        for (int action = 0; action < ACTION_COUNT; ++action) learner.brain->output_biases[action] = action == Learn ? 50.0 : -50.0;
        simulation.advance();
        if (!learner.alive() || !speaker.alive()) break;
        if (learner.learn_turn == simulation.turn() && learner.last_choice == Learn) {
            ++tries;
            right += learner.learn_correct;
        }
    }
    MESSAGE("said back " << tries << " times, right " << right);
    CHECK(tries > 0);
    CHECK(right == tries);
}

TEST_CASE("deed-words: addressed with a word pointing at the speaker itself, one choosing to speak says it back as it acts; a right guess is settled") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    simulation.index_cells();
    int echoes = 0, right = 0;
    for (int turn = 0; turn < 40 && learner.deeds.empty(); ++turn) {
        speaker.call = FirstCall + 2;  // its word, said to the learner alone, pointing at itself as it rested
        speaker.sounds = {0, -1};
        speaker.call_turn = speaker.address_turn = simulation.turn();
        speaker.address_to = learner.identifier;
        speaker.point = PointSelf;
        speaker.point_one = Rest;
        speaker.point_turn = simulation.turn();
        for (int action = 0; action < ACTION_COUNT; ++action) learner.brain->output_biases[action] = action == Rest ? 50.0 : -50.0;
        for (int call = 0; call < CALL_OPTIONS; ++call) learner.brain->output_biases[call_output(call)] = call >= FirstCall ? 50.0 : -50.0;
        simulation.advance();
        if (!learner.alive() || !speaker.alive()) break;
        if (learner.echo_turn == simulation.turn()) {
            ++echoes;
            CHECK(learner.call == FirstCall + 2);  // the word, said back
            CHECK(learner.point == PointSelf);
            right += learner.learn_correct;
        }
    }
    MESSAGE("said back " << echoes << " times, right " << right);
    REQUIRE(echoes > 0);
    CHECK(right > 0);
    REQUIRE_FALSE(learner.deeds.empty());
    CHECK(learner.deeds[0].thing == Rest);
    CHECK(std::any_of(speaker.deeds.begin(), speaker.deeds.end(), [](const LexiconWord& w) { return w.thing == Rest; }));
}

TEST_CASE("deed-words: hearing one it holds, it senses the deed meant; doing it next turn is doing as said, and duty follows the word") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    simulation.index_cells();
    hearer.deeds.push_back(LexiconWord{FirstCall + 4, {1, 1}, Flee, 0.5, 0});
    caller.call = FirstCall + 4;
    caller.sounds = {1, 1};
    caller.call_turn = simulation.turn() - 1;
    caller.last_choice = Rest;  // resting as it says "flee"
    const Senses heard = simulation.sense(hearer).senses;
    CHECK(heard[SenseMeantDeed + Flee] == 1.0);
    CHECK(heard[SenseMeantDeed + Rest] == 0.0);
    CHECK(hearer.meant_deed == Flee);  // what the word means, not what the speaker does
    CHECK(hearer.meant_by_deed);
    hearer.close_turn = hearer.meant_turn = simulation.turn() - 1;
    hearer.last_choice = Flee;
    hearer.meant_liked = false;
    auto judged = simulation.sense(hearer);
    CHECK(hearer.judged_by_deed);
    CHECK(hearer.acted_same);
    CHECK_FALSE(hearer.heeded);
    CHECK(judged.situation.word_reward == doctest::Approx(LEXICON_ACT));
    simulation.accord(hearer, caller, FirstCall + 1, {-1, -1}, PointSelf, false, Rest);  // a deed-word settled goes with the deeds
    CHECK(hearer.deeds.size() == 2);
    CHECK(hearer.lexicon.empty());
}

TEST_CASE("two words: a call's second word is heard and taught as its first; a name with a deed-word is an order for the one named") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Grazer), 13, 11);
    simulation.index_cells();
    hearer.deeds.push_back(LexiconWord{FirstCall + 4, {1, -1}, Flee, 0.5, 0});
    hearer.names.push_back(LexiconWord{FirstCall + 2, {-1, -1}, other.identifier, 0.5, 0});
    hearer.own_call = FirstCall + 3;
    hearer.own_sounds = {0, 0};
    caller.call_turn = simulation.turn() - 1;
    caller.call = FirstCall;  // a word it doesn't hold, then "flee"
    caller.sounds = {-1, -1};
    caller.call2 = FirstCall + 4;
    caller.sounds2 = {1, -1};
    Senses heard = simulation.sense(hearer).senses;
    CHECK(heard[utterance2_sense(0, 4)] == 1.0);
    CHECK(heard[utterance2_sense(1, 1)] == 1.0);
    CHECK(heard[SenseMeantDeed + Flee] == 1.0);  // the deed-word, heard as the second word
    CHECK_FALSE(hearer.meant_for_other);
    caller.call = FirstCall + 2;  // the other's name, then "flee": an order for that one
    heard = simulation.sense(hearer).senses;
    CHECK(heard[SenseNamed + Named] == 1.0);
    CHECK(hearer.meant_for_other);
    CHECK_FALSE(hearer.meant_for_me);
    caller.call = FirstCall + 3;  // its own name, then "flee": for it
    caller.sounds = {0, 0};
    heard = simulation.sense(hearer).senses;
    CHECK(heard[SenseNamed + NamedMe] == 1.0);
    CHECK(hearer.meant_for_me);
    CHECK_FALSE(hearer.meant_for_other);
    // Taught: the second word's sounds, or its stop after the first.
    caller.last_call = FirstCall + 1;
    caller.last_sounds = {-1, -1};
    caller.last_call2 = -1;
    CHECK(Simulation::utterance2_outputs(caller) == std::array<int, MAX_SOUNDS>{word2_output(0, -1), -1, -1});
    caller.last_call2 = FirstCall + 2;
    caller.last_sounds2 = {3, -1};
    CHECK(Simulation::utterance2_outputs(caller) == std::array<int, MAX_SOUNDS>{word2_output(0, 2), word2_output(1, 3), word2_output(2, -1)});
}

TEST_CASE("trying again: a word said to one alone and not answered right may be said again, the same word and point, up to the retries") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& listener = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    simulation.index_cells();
    const auto said = [&] {  // its word, said to the listener alone two turns ago
        speaker.word_turn = speaker.address_turn = simulation.turn() - 2;
        speaker.address_to = listener.identifier;
        speaker.word_call = FirstCall + 1;
        speaker.word_sounds = {2, -1};
        speaker.word_point = 5;
    };
    said();
    auto sensed = simulation.sense(speaker);
    CHECK(sensed.situation.retry_to == &listener);
    CHECK(sensed.situation.addressee == &listener);  // whom it would address is the one it is teaching
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Address) != sensed.options.end());
    listener.learn_turn = simulation.turn() - 1;  // answered with a right guess: nothing to try again
    listener.learn_from = speaker.identifier;
    listener.learn_correct = true;
    CHECK(simulation.sense(speaker).situation.retry_to == nullptr);
    listener.learn_correct = false;  // a wrong guess: it tries again
    CHECK(simulation.sense(speaker).situation.retry_to == &listener);
    speaker.word_tries = ADDRESS_RETRIES;  // tried as often as it may
    CHECK(simulation.sense(speaker).situation.retry_to == nullptr);
    speaker.word_tries = 0;
    speaker.word_turn = simulation.turn() - 3;  // too long ago
    CHECK(simulation.sense(speaker).situation.retry_to == nullptr);
}

TEST_CASE("trying again: the fully sociable must, saying its word and pointing as before, its own choice untaught") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& listener = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    speaker.mind[Sociability] = TRAIT_MAX;
    simulation.index_cells();
    speaker.word_turn = speaker.address_turn = simulation.turn() - 1;  // two turns before the one about to be taken
    speaker.address_to = listener.identifier;
    speaker.word_call = FirstCall + 1;
    speaker.word_sounds = {2, -1};
    speaker.word_point = 5;
    simulation.advance();
    REQUIRE(speaker.alive());
    if (speaker.last_choice == Address) {  // awake and unafraid, it said it again
        CHECK(speaker.last_forced);
        CHECK(speaker.call == FirstCall + 1);
        CHECK(speaker.sounds[0] == 2);
        CHECK(speaker.point == 5);
        CHECK(speaker.word_tries == 1);
        CHECK(speaker.address_to == listener.identifier);
    } else {
        MESSAGE("the speaker could not choose this turn: " << ACTIONS[static_cast<std::size_t>(speaker.last_choice)]);
    }
}

TEST_CASE("the lexicon: a word agreed by a right guess goes into both lexicons, and those of its kind who saw it") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& onlooker = simulation.add_agent(encode_dna(Species::Grazer), 13, 10);
    Bitzkey& far_off = simulation.add_agent(encode_dna(Species::Grazer), 35, 35);
    simulation.index_cells();
    learner.learn_turn = simulation.turn() - 1;  // said back last turn, rightly
    learner.learn_from = speaker.identifier;
    learner.learn_correct = true;
    learner.learn_call = FirstCall + 2;
    learner.learn_sounds = {1, -1};
    learner.learn_thing = 5;
    std::vector<Bitzkey*> agents{&speaker, &learner, &onlooker, &far_off};
    std::vector<Simulation::Sensed> now{simulation.sense(speaker), simulation.sense(learner), simulation.sense(onlooker), simulation.sense(far_off)};
    simulation.gauge_understanding(agents, now);
    for (const Bitzkey* one : {&learner, &speaker, &onlooker}) {
        REQUIRE(one->lexicon.size() == 1);
        CHECK(one->lexicon[0].call == FirstCall + 2);
        CHECK(one->lexicon[0].sounds == std::array<int, MAX_SOUNDS - 1>{1, -1});
        CHECK(one->lexicon[0].thing == 5);
    }
    CHECK(far_off.lexicon.empty());  // out of sight: it saw nothing
    const auto& tally = simulation.lexicon_tally()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(tally.agreed == 2);
    CHECK(tally.witnessed == 1);
    simulation.gauge_understanding(agents, now);  // the same word for the same thing again: held the more surely
    CHECK(learner.lexicon.size() == 1);
    CHECK(learner.lexicon[0].uses == 1);
}

TEST_CASE("the lexicon: a word held is changed only by a friend or family member regarded more than whoever settled it") {
    Simulation simulation = world(40);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& acquaintance = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Grazer), 13, 10);
    learner.known.push_back(Acquaintance{acquaintance.identifier, 0.2, 0});
    learner.known.push_back(Acquaintance{friend_.identifier, 0.9, 0});
    learner.lexicon.push_back(LexiconWord{FirstCall + 1, {-1, -1}, 6, 0.4, 3});  // settled with one it regarded at 0.4
    simulation.accord(learner, stranger, FirstCall + 3, {-1, -1}, 6);  // a stranger's word for the same thing: refused
    CHECK(learner.lexicon[0].call == FirstCall + 1);
    simulation.accord(learner, acquaintance, FirstCall + 3, {-1, -1}, 6);  // a friend, but regarded less
    CHECK(learner.lexicon[0].call == FirstCall + 1);
    simulation.accord(learner, acquaintance, FirstCall + 1, {-1, -1}, 9);  // the same word for another thing: refused too
    CHECK(learner.lexicon.size() == 1);
    CHECK(learner.lexicon[0].thing == 6);
    simulation.accord(learner, friend_, FirstCall + 3, {-1, -1}, 6);  // a friend regarded more: it changes its mind
    REQUIRE(learner.lexicon.size() == 1);
    CHECK(learner.lexicon[0].call == FirstCall + 3);
    CHECK(learner.lexicon[0].regard == doctest::Approx(0.9));
    const auto& tally = simulation.lexicon_tally()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(tally.refused == 3);
    CHECK(tally.overridden == 1);
    simulation.accord(learner, stranger, FirstCall + 4, {0, -1}, 2);  // a new word for a new thing: any one may teach it
    CHECK(learner.lexicon.size() == 2);
}

TEST_CASE("voices: the same sounds from another species are another word, held in that species' voice") {
    Simulation simulation = world(40);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& kin = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 12, 10);
    simulation.accord(grazer, predator, FirstCall + 2, {1, -1}, 6);  // a predator's word, learnt in its growl
    REQUIRE(grazer.lexicon.size() == 1);
    CHECK(grazer.lexicon[0].voice == static_cast<int>(Species::Predator));
    simulation.accord(grazer, kin, FirstCall + 2, {1, -1}, 9);  // the same sounds from its own kind: another word, no clash
    REQUIRE(grazer.lexicon.size() == 2);
    CHECK(grazer.lexicon[1].voice == -1);
    CHECK(Simulation::heard_voice(grazer, kin) == -1);
    CHECK(Simulation::heard_voice(grazer, predator) == static_cast<int>(Species::Predator));
    const int key = Simulation::word_key(FirstCall + 2, {1, -1});
    CHECK(Simulation::heard_key(grazer, kin, key) == key);
    CHECK(Simulation::heard_key(grazer, predator, key) == key + Simulation::WORD_KEYS * static_cast<int>(Species::Predator));
    CHECK(Simulation::heard_key(grazer, predator, key) % Simulation::WORD_KEYS == key);  // said, it is in the grazer's own voice
}

TEST_CASE("volume: a whisper is heard by none, a spoken call by those beside it, a shout by all in reach, hunters too") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 10, 10);  // large: its call carries far
    Bitzkey& beside = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& two_off = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"sight", 0}}), 10, 19);
    REQUIRE(call_reach(caller) >= 9);
    simulation.index_cells();
    REQUIRE(simulation.sense(hunter).situation.quarry == nullptr);  // out of its sight
    caller.call = FirstCall;
    caller.sounds = {-1, -1};
    caller.call_turn = simulation.turn() - 1;
    const auto hears = [&](Bitzkey& one) { return simulation.sense(one).senses[heard_sense(FirstCall, HeardLoudness)] > 0; };
    for (const int volume : {Shout, Scream}) {
        caller.volume = volume;
        CHECK(hears(beside));
        CHECK(hears(two_off));
        CHECK(simulation.sense(hunter).situation.quarry == &caller);  // heard, it draws the hunter
    }
    caller.volume = Speak;
    CHECK(call_reach(caller) == SPEAK_REACH);
    CHECK(hears(beside));
    CHECK_FALSE(hears(two_off));
    CHECK(simulation.sense(hunter).situation.quarry == nullptr);
    caller.volume = Whisper;
    CHECK(call_reach(caller) == 0);
    CHECK_FALSE(hears(beside));
    CHECK(hears(caller));  // muttered to itself: heard by itself alone, its inner voice (see INNER_VOICE)
    CHECK(simulation.sense(caller).situation.inner_voice);
    CHECK(simulation.sense(caller).situation.loudest_from < 0);  // and not as another's call
    CHECK(simulation.sense(caller).senses[voice_sense(VoiceRingLikeness)] == 1.0);  // in its own voice
    INNER_VOICE = 0;
    CHECK_FALSE(hears(caller));
    INNER_VOICE = 0.5;
    CHECK(simulation.sense(hunter).situation.quarry == nullptr);
    caller.last_call = FirstCall;
    CHECK(Simulation::call_cost(caller) == 0.0);  // a whisper costs nothing
    caller.volume = Shout;
    CHECK(Simulation::call_cost(caller) > 0.0);
    VOLUME = 0;  // none: every call shouted
    caller.volume = Whisper;
    CHECK(hears(two_off));
    VOLUME = 1;
    CHECK_FALSE(later_sound(VOLUME_OUTPUT + Shout));  // volume is no later sound
    // A new brain shouts, as all once did, before it learns otherwise.
    PyRandom rng(5);
    const Brain brain = Brain::random(rng, 2, BASE_WIDTH);
    CHECK(brain.output_biases[VOLUME_OUTPUT + Shout] > brain.output_biases[VOLUME_OUTPUT + Whisper]);
    CHECK(brain.output_biases[VOLUME_OUTPUT + Shout] > brain.output_biases[VOLUME_OUTPUT + Speak]);
}

TEST_CASE("focus: the kinds of thing it did not turn to are sensed dimmer, and it senses its schema, its focus and how long held") {
    Simulation simulation = world(40);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.add_agent(encode_dna(Species::Predator), 12, 10);
    simulation.index_cells();
    const double habituation = HABITUATION;
    HABITUATION = 0;  // nothing dulled by habit, so each look is alike
    const double seen = simulation.sense(grazer).senses[SenseThreatCloseness];
    REQUIRE(seen > 0);
    CHECK(simulation.sense(grazer).senses[SenseSchema + FocusFood] == 0.0);  // no schema yet: no sense of its focus
    grazer.focus = FocusFood;
    grazer.focus_turn = simulation.turn() - 1;
    grazer.schema = {0.1, 0.7, 0.1, 0.1};
    grazer.schema_turn = simulation.turn() - 1;
    const Senses dimmed = simulation.sense(grazer).senses;
    CHECK(dimmed[SenseThreatCloseness] == doctest::Approx(seen * (1 - FOCUS_DIM)));  // turned to food, the hunter is dimmer
    CHECK(dimmed[SenseSchema + FocusFood] == 0.7);  // and its schema's foresight of its focus
    grazer.focus_held = 20;
    grazer.focus_turn = 0;  // chosen at the world's first turn, any time before: held across sleep, still sensed, and how long
    const Senses own = simulation.sense(grazer).senses;
    CHECK(own[SenseOwnFocus + FocusFood] == 1.0);  // its focus itself, bare
    CHECK(own[SenseOwnFocus + FocusDanger] == 0.0);
    CHECK(own[SenseFocusHeld] == 0.5);  // 20 / (20 + 20)
    grazer.focus_held = 1;
    grazer.focus_turn = simulation.turn() - 1;
    grazer.focus = FocusDanger;
    CHECK(simulation.sense(grazer).senses[SenseThreatCloseness] == doctest::Approx(seen));  // turned to danger, clear
    const double dim = FOCUS_DIM;
    FOCUS_DIM = 0;  // no focus: all alike
    grazer.focus = FocusFood;
    CHECK(simulation.sense(grazer).senses[SenseThreatCloseness] == doctest::Approx(seen));
    grazer.focus_turn = 0;
    CHECK(simulation.sense(grazer).senses[SenseOwnFocus + FocusFood] == 0.0);  // and none sensed
    FOCUS_DIM = dim;
    HABITUATION = habituation;
    CHECK(FOCUS_OF[OutsideThreat] == FocusDanger);
    CHECK(FOCUS_OF[OutsidePrey] == FocusFood);
}

TEST_CASE("schema lesion: on a copy, an animal senses its schema, none of it, or it scrambled kind to kind") {
    Simulation simulation = world(40);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.index_cells();
    grazer.schema = {0.1, 0.7, 0.2, 0.4};
    grazer.schema_turn = simulation.turn() - 1;
    const double lesion = SCHEMA_LESION;
    const auto schema_sensed = [&] {
        const Senses senses = simulation.sense(grazer).senses;
        return std::array<double, 4>{senses[SenseSchema], senses[SenseSchema + 1], senses[SenseSchema + 2], senses[SenseSchema + 3]};
    };
    SCHEMA_LESION = 0;
    CHECK(schema_sensed() == std::array<double, 4>{0.1, 0.7, 0.2, 0.4});
    SCHEMA_LESION = 1;
    CHECK(schema_sensed() == std::array<double, 4>{0.0, 0.0, 0.0, 0.0});
    SCHEMA_LESION = 2;
    CHECK(schema_sensed() == std::array<double, 4>{0.7, 0.2, 0.4, 0.1});  // the same numbers, each kind read as the next's
    SCHEMA_LESION = lesion;
}

TEST_CASE("the gauge learns where focus goes from the focus held and how long, and is judged on the moves the schema is") {
    Simulation simulation = world(40);
    for (int at = 0; at < 30; ++at) simulation.add_agent(encode_dna(Species::Grazer), 5 + at % 20, 5 + at / 20);
    simulation.add_agent(encode_dna(Species::Predator), 30, 30);
    simulation.index_cells();
    for (int turn = 0; turn < 60; ++turn) simulation.take_turn();
    const auto& gauge = simulation.gauge_tally()[static_cast<std::size_t>(Species::Grazer)];
    long long learnt = 0, schema_moves = 0;
    for (const auto& kind : gauge.table)
        for (const auto& band : kind)
            for (const long long count : band) learnt += count;
    for (const auto& by : simulation.focus_shift_tally()[static_cast<std::size_t>(Species::Grazer)].by) schema_moves += by.shifts;
    CHECK(learnt > 0);
    CHECK(gauge.shifts <= schema_moves);  // judged only where the schema was, with the gauge known two choices back
    CHECK(gauge.shift_foreseen <= gauge.shifts);
    CHECK(gauge.predicted_right <= gauge.predicted);
}

TEST_CASE("capture: unsensed pulls take focus unless held, holding costs food, and the tally counts it all") {
    const double rate = CAPTURE_RATE, threshold = CAPTURE_THRESHOLD, noise = CAPTURE_NOISE;
    CAPTURE_RATE = 1.0, CAPTURE_THRESHOLD = 0.1, CAPTURE_NOISE = 0.0;  // every pull past the threshold at once where a thing is near
    Simulation simulation = world(40);
    for (int at = 0; at < 30; ++at) simulation.add_agent(encode_dna(Species::Grazer), 5 + at % 20, 5 + at / 20);
    simulation.add_agent(encode_dna(Species::Predator), 30, 30);
    simulation.index_cells();
    for (int turn = 0; turn < 40; ++turn) simulation.take_turn();
    const auto& capture = simulation.capture_tally()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(capture.turns > 0);
    CHECK(capture.taken + capture.resisted > 0);  // herd and grass all about: pulls pass the threshold
    CHECK(capture.taken + capture.resisted <= capture.turns);
    CHECK(capture.held <= capture.turns);
    CHECK(capture.schema_right <= capture.judged_takings);
    CHECK(capture.gauge_right <= capture.judged_takings);
    CAPTURE_RATE = 0;
    Simulation quiet = world(40);
    for (int at = 0; at < 10; ++at) quiet.add_agent(encode_dna(Species::Grazer), 5 + at, 5);
    quiet.index_cells();
    for (int turn = 0; turn < 10; ++turn) quiet.take_turn();
    CHECK(quiet.capture_tally()[static_cast<std::size_t>(Species::Grazer)].turns == 0);  // off: no pull, no hold
    for (const auto& agent : quiet.agents()) CHECK(agent->hold_choice == -1);
    CAPTURE_RATE = rate, CAPTURE_THRESHOLD = threshold, CAPTURE_NOISE = noise;
}

TEST_CASE("self-foresight: with no reward, it learns its own choice, how surprised it was, and the focus it took") {
    Simulation simulation = world(20);
    Bitzkey& agent = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 5}}), 5, 5);
    simulation.index_cells();
    agent.last_senses = simulation.sense(agent).senses;
    agent.has_last_senses = true;
    agent.last_choice = Browse;
    agent.surprised_u = 0.9;
    agent.surprised_turn = simulation.turn();
    agent.focus = FocusCompany;
    agent.focus_turn = simulation.turn() - 1;
    agent.forecast_senses = agent.last_senses;
    agent.forecast_senses_turn = simulation.turn() - 2;  // its schema foresees, from the turn before (see SCHEMA_FORECAST)
    const int bit = simulation.turn() % IMAGINED_BITS, kind = simulation.turn() % FOCUS_KINDS;
    const double aim = (Browse >> bit & 1) ? 1.0 : -1.0, schema_aim = kind == FocusCompany ? 1.0 : 0.0;
    const Values before = agent.brain->values(agent.last_senses);
    for (int lesson = 0; lesson < 40; ++lesson) simulation.know_itself(agent, 2.0, Foresight{});
    const Values after = agent.brain->values(agent.last_senses);
    CHECK(std::abs(after[OWN_CHOICE + bit] - aim) < std::abs(before[OWN_CHOICE + bit] - aim));
    CHECK(std::abs(after[UNSURE_OUTPUT] - 0.9) < std::abs(before[UNSURE_OUTPUT] - 0.9));
    CHECK(std::abs(after[SCHEMA + kind] - schema_aim) < std::abs(before[SCHEMA + kind] - schema_aim));
    CHECK(std::abs(after[FOCUS + FocusCompany] - 2.0) < std::abs(before[FOCUS + FocusCompany] - 2.0));  // its focus, as an action
}

TEST_CASE("self-model measures: a world counts its agency, its foresight of itself and another, its focus and certainty") {
    Simulation simulation(Simulation::Settings{30, 30, 150, 5});
    for (int turn = 0; turn < 40; ++turn) simulation.advance();
    long long own = 0, other = 0, focused = 0, schema = 0, certainty = 0, agency = 0;
    for (const Simulation::SelfTally& one : simulation.self_tally()) {
        own += one.own.judged;
        other += one.other.judged;
        schema += one.schema.judged;
        certainty += one.certainty.n;
        agency += one.agency_plain.n;
        for (const long long count : one.focus) focused += count;
    }
    CHECK(own > 0);
    CHECK(other > 0);
    CHECK(focused > 0);
    CHECK(schema > 0);
    CHECK(certainty > 0);
    CHECK(agency > 0);
    long long unsure = 0;
    for (const Simulation::UnsureTally& one : simulation.unsure_tally()) unsure += one.acts[0].n;
    CHECK(unsure > 0);  // how unsure it foresaw, against what it then did
    simulation.reset_counts();  // and they are among the probe's counts
    CHECK(simulation.self_tally()[static_cast<std::size_t>(Species::Grazer)].own.judged == 0);
    CHECK(simulation.unsure_tally()[static_cast<std::size_t>(Species::Grazer)].acts[0].n == 0);
}

TEST_CASE("dialects and trust: another lineage's word is felt less, and a speaker is trusted as its words prove true") {
    Simulation simulation = world(40);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& kin = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& far = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}, {"speed", 1}}), 12, 10);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 13, 10);
    REQUIRE(ring_difference(hearer.dna, far.dna) > DIALECT_DIFFERENCE);
    CHECK_FALSE(Simulation::other_dialect(hearer, kin));
    CHECK(Simulation::other_dialect(hearer, far));
    CHECK_FALSE(Simulation::other_dialect(hearer, predator));  // another species is another voice, not a dialect
    CHECK(Simulation::word_weight(hearer, kin) == doctest::Approx(1.0));  // a stranger of its dialect: trusted halfway
    CHECK(Simulation::word_weight(hearer, far) == doctest::Approx(DIALECT_HEED));
    for (int time = 0; time < 20; ++time) Simulation::judge_speaker(hearer, kin.identifier, true);
    for (int time = 0; time < 20; ++time) Simulation::judge_speaker(hearer, far.identifier, false);
    CHECK(Simulation::trust_in(hearer, kin.identifier) > 0.9);
    CHECK(Simulation::trust_in(hearer, far.identifier) < 0.1);
    CHECK(Simulation::word_weight(hearer, kin) > 1.4);
    CHECK(Simulation::word_weight(hearer, far) < 0.55 * DIALECT_HEED);
    CHECK(Simulation::trust_in(hearer, predator.identifier) == 0.5);
    for (int other = 100; other < 100 + 2 * TRUST_SLOTS; ++other) Simulation::judge_speaker(hearer, other, true);  // many strangers
    CHECK(std::count(hearer.trust_who.begin(), hearer.trust_who.end(), 100 + 2 * TRUST_SLOTS - 1) == 1);  // the newest is kept
}

TEST_CASE("the lexicon: full, it forgets the word used least; and a newborn starts with a share of its parents' words") {
    Simulation simulation = world(40);
    Bitzkey& parent = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& teacher = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    parent.mind[Intellect] = 0.0;  // room for LEXICON_SIZE words
    const int room = Simulation::lexicon_capacity(parent);
    CHECK(room == LEXICON_SIZE);
    for (int thing = 0; thing < room; ++thing) simulation.accord(parent, teacher, FirstCall + thing % CALL_COUNT, {thing / CALL_COUNT, -1}, thing);
    REQUIRE(static_cast<int>(parent.lexicon.size()) == room);
    for (LexiconWord& word : parent.lexicon) word.uses = 10 + word.thing;
    parent.lexicon[1].uses = 0;  // the least used
    simulation.accord(parent, teacher, FirstCall, {4, 4}, 15);
    CHECK(static_cast<int>(parent.lexicon.size()) == room);
    CHECK(std::none_of(parent.lexicon.begin(), parent.lexicon.end(), [](const LexiconWord& w) { return w.thing == 1; }));
    child.mother = parent.identifier;
    simulation.inherit_words(child, parent);
    const auto share = static_cast<std::size_t>(std::lround(LEXICON_INHERIT * room));
    REQUIRE(child.lexicon.size() == share);
    CHECK(child.lexicon[0].thing == room - 1);  // the most used first
    CHECK(child.lexicon[0].regard == doctest::Approx(LEXICON_FAMILY));
}

TEST_CASE("names: a mother names her newborn with her last call, and family in sight learn it; a taken name is not reused") {
    Simulation simulation = world(40);
    Bitzkey& mother = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& sister = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    Bitzkey& twin = simulation.add_agent(encode_dna(Species::Grazer), 11, 11);
    sister.mother = child.mother = twin.mother = mother.identifier;
    simulation.index_cells();
    mother.last_call = FirstCall + 3;
    mother.last_sounds = {1, -1};
    simulation.name_at_birth(child, mother);
    CHECK(child.own_call == FirstCall + 3);
    CHECK(child.own_sounds == std::array<int, MAX_SOUNDS - 1>{1, -1});
    REQUIRE(mother.names.size() == 1);
    CHECK(mother.names[0].thing == child.identifier);
    REQUIRE(sister.names.size() == 1);  // family in sight
    CHECK(sister.names[0].thing == child.identifier);
    simulation.name_at_birth(twin, mother);  // the same call again: taken, so another
    CHECK(twin.own_call >= FirstCall);
    CHECK_FALSE((twin.own_call == child.own_call && twin.own_sounds == child.own_sounds));
    CHECK(mother.names.size() == 2);
}

TEST_CASE("names: hearing a name it holds, it senses how close and how regarded that one is, and its own name as its own") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& named = simulation.add_agent(encode_dna(Species::Grazer), 14, 10);
    simulation.index_cells();
    hearer.names.push_back(LexiconWord{FirstCall + 1, {2, -1}, named.identifier, 0.5, 0});
    caller.call = FirstCall + 1;
    caller.sounds = {2, -1};
    caller.call_turn = simulation.turn() - 1;
    const Senses heard = simulation.sense(hearer).senses;
    CHECK(heard[SenseNamed + Named] == 1.0);
    CHECK(heard[SenseNamed + NamedCloseness] > 0.0);
    CHECK(heard[SenseNamed + NamedMe] == 0.0);
    CHECK(hearer.called_one == named.identifier);
    hearer.own_call = FirstCall + 1;  // now the name is its own
    hearer.own_sounds = {2, -1};
    const Senses own = simulation.sense(hearer).senses;
    CHECK(own[SenseNamed + NamedMe] == 1.0);
    // A turn on, nearer the one named: heeded, felt as LEXICON_HEED.
    hearer.close_turn = hearer.called_turn = simulation.turn() - 1;
    hearer.called_close = 0.0;
    hearer.meant_turn = -1;
    auto judged = simulation.sense(hearer);
    CHECK(hearer.name_heeded);
    CHECK(judged.situation.word_reward == doctest::Approx(LEXICON_HEED));
}

TEST_CASE("gossip: hearing a name from one it trusts, it takes on a share of the caller's regard for the one named, of that one alone") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& named = simulation.add_agent(encode_dna(Species::Grazer), 14, 10);
    simulation.index_cells();
    hearer.names.push_back(LexiconWord{FirstCall + 1, {2, -1}, named.identifier, 0.5, 0});
    hearer.mind[Sociability] = TRAIT_MAX;
    hearer.known.push_back(Acquaintance{caller.identifier, 1.0, 0});
    caller.known.push_back(Acquaintance{named.identifier, -0.8, 0});
    caller.call = FirstCall + 1;
    caller.sounds = {2, -1};
    caller.call_turn = simulation.turn() - 1;
    caller.call_urgency = 1.0;
    const auto factions = hearer.factions.size();
    simulation.think(hearer);
    CHECK(hearer.called_one == named.identifier);
    const auto found = std::find_if(hearer.known.begin(), hearer.known.end(), [&](const Acquaintance& one) { return one.identifier == named.identifier; });
    REQUIRE(found != hearer.known.end());
    CHECK(found->regard < 0.0);  // ill spoken of: thought ill of
    CHECK(found->regard > -0.8);  // but not as ill as the caller thinks
    CHECK(hearer.factions.size() == factions);  // of that one alone, not its colour
    const auto& tally = simulation.gossip_tally()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(tally.heard == 1);
    CHECK(tally.ill == 1);
    CHECK(tally.hearsay == 1);
    // From one it does not trust, nothing is taken in.
    Simulation other = world(40);
    Bitzkey& liar = other.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& doubter = other.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& victim = other.add_agent(encode_dna(Species::Grazer), 14, 10);
    other.index_cells();
    doubter.names.push_back(LexiconWord{FirstCall + 1, {2, -1}, victim.identifier, 0.5, 0});
    doubter.mind[Sociability] = TRAIT_MAX;
    doubter.known.push_back(Acquaintance{liar.identifier, -0.5, 0});
    liar.known.push_back(Acquaintance{victim.identifier, -0.8, 0});
    liar.call = FirstCall + 1;
    liar.sounds = {2, -1};
    liar.call_turn = other.turn() - 1;
    liar.call_urgency = 1.0;
    other.think(doubter);
    CHECK(other.gossip_tally()[static_cast<std::size_t>(Species::Grazer)].heard == 0);
}

TEST_CASE("names: settled by accord pointing at one; full, the dead are forgotten first; and the one pointed at is in sight") {
    Simulation simulation = world(40);
    Bitzkey& holder = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& teacher = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    simulation.index_cells();
    holder.mind[Intellect] = 0.0;
    const int room = Simulation::names_capacity(holder);
    REQUIRE(room == NAMES_SIZE);
    std::vector<Bitzkey*> others;
    for (int at = 0; at < room; ++at) others.push_back(&simulation.add_agent(encode_dna(Species::Grazer), 13 + at, 12));
    simulation.index_cells();
    for (int at = 0; at < room; ++at) simulation.accord(holder, teacher, FirstCall + at, {-1, -1}, PointOne, false, others[static_cast<std::size_t>(at)]->identifier);
    REQUIRE(static_cast<int>(holder.names.size()) == room);
    for (LexiconWord& name : holder.names) name.uses = 5;
    others[2]->health = 0;  // dead: its name goes first, though used as much
    Bitzkey& newcomer = simulation.add_agent(encode_dna(Species::Grazer), 10, 12);
    simulation.index_cells();
    simulation.accord(holder, teacher, FirstCall, {3, -1}, PointOne, false, newcomer.identifier);
    CHECK(static_cast<int>(holder.names.size()) == room);
    CHECK(std::none_of(holder.names.begin(), holder.names.end(), [&](const LexiconWord& n) { return n.thing == others[2]->identifier; }));
    CHECK(simulation.one_to_point_at(holder, -1) == newcomer.identifier);  // the nearest it has a name for
    CHECK(simulation.one_to_point_at(holder, teacher.identifier) == teacher.identifier);  // or the one preferred, in sight
}

TEST_CASE("the lexicon: hearing a word it holds, it senses what is meant; pointing at a thing it has a word for, it says it") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    simulation.index_cells();
    hearer.lexicon.push_back(LexiconWord{FirstCall + 2, {0, -1}, 4, 0.5, 0});
    caller.call = FirstCall + 2;
    caller.sounds = {0, -1};
    caller.call_turn = simulation.turn() - 1;
    auto sensed = simulation.sense(hearer);
    CHECK(sensed.senses[SenseMeant + Meant] == 1.0);
    CHECK(sensed.senses[SenseMeant + MeantCloseness] == sensed.senses[OUTSIDE_SENSES[4]]);
    CHECK(sensed.situation.meant == 4);
    caller.sounds = {1, -1};  // another word: not one it holds
    auto other = simulation.sense(hearer);
    CHECK(other.senses[SenseMeant + Meant] == 0.0);
    CHECK(other.situation.meant == -1);

    Simulation speaking = world(40);
    Bitzkey& speaker = speaking.add_agent(encode_dna(Species::Grazer), 10, 10);
    speaking.add_agent(encode_dna(Species::Grazer), 13, 10);
    speaker.lexicon.push_back(LexiconWord{FirstCall + 3, {2, 1}, 0, 0.5, 0});
    for (int thing = 1; thing < OUTSIDE_SEEN; ++thing) speaker.lexicon.push_back(LexiconWord{FirstCall + 3, {thing % CALL_COUNT, thing / CALL_COUNT}, thing, 0.5, 0});
    int spoke = 0;
    for (int turn = 0; turn < 40; ++turn) {
        speaker.mind[Sociability] = TRAIT_MAX;
        for (int output = 0; output < OUTPUT_COUNT; ++output) {
            if (output >= ACTION_COUNT && output < ACTION_COUNT + CALL_OPTIONS) speaker.brain->output_biases[output] = output == call_output(FirstCall) ? 50.0 : -50.0;
        }
        speaking.advance();
        if (!speaker.alive()) break;
        if (speaker.lexicon_spoke_turn != speaking.turn()) continue;
        ++spoke;
        const auto word = std::find_if(speaker.lexicon.begin(), speaker.lexicon.end(), [&](const LexiconWord& w) { return w.thing == speaker.point; });
        REQUIRE(word != speaker.lexicon.end());
        CHECK(speaker.call == word->call);  // its word for what it pointed at
        CHECK(speaker.sounds == word->sounds);
    }
    MESSAGE("spoke a word from its lexicon " << spoke << " times");
    CHECK(spoke > 0);
}

TEST_CASE("heeding a word: nearer the thing next turn is felt, and more for going the way its life found good, and doing as the speaker did") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    simulation.index_cells();
    hearer.lexicon.push_back(LexiconWord{FirstCall + 2, {0, -1}, 7, 0.5, 0});  // its word for the herd
    caller.call = FirstCall + 2;
    caller.sounds = {0, -1};
    caller.call_turn = simulation.turn() - 1;
    caller.prior_choice = Rest;  // resting the turn before it spoke, as a deed-word means
    auto heard = simulation.sense(hearer);
    REQUIRE(heard.situation.meant == 7);
    CHECK(hearer.meant_turn == simulation.turn());
    CHECK(hearer.meant_deed == Rest);
    CHECK(heard.situation.word_reward == 0.0);  // nothing to judge yet
    // A turn on: it has come nearer the herd, its life has taught it the herd is good to near, and it rested as the speaker did.
    hearer.close_turn = hearer.meant_turn = simulation.turn() - 1;
    hearer.meant_close = hearer.was_close[7] - 0.2;
    hearer.nearer_comfort[7] = 1.0;
    hearer.farther_comfort[7] = 0.0;
    hearer.last_choice = Rest;
    auto judged = simulation.sense(hearer);
    CHECK(hearer.heeded);
    CHECK(hearer.acted_good);
    CHECK(hearer.acted_same);
    CHECK(judged.situation.word_reward == doctest::Approx(LEXICON_HEED + 2 * LEXICON_ACT));
    // Again, but its life found the herd bad to near, and it did otherwise than the speaker: heeding alone.
    hearer.close_turn = hearer.meant_turn = simulation.turn() - 1;
    hearer.meant_close = hearer.was_close[7] - 0.2;
    hearer.nearer_comfort[7] = -1.0;
    hearer.last_choice = Flee;
    auto heeding = simulation.sense(hearer);
    CHECK(heeding.situation.word_reward == doctest::Approx(LEXICON_HEED));
    // Gone further from a thing found bad: fitting, though not heeding.
    hearer.close_turn = hearer.meant_turn = simulation.turn() - 1;
    hearer.meant_close = hearer.was_close[7] + 0.2;
    auto fled = simulation.sense(hearer);
    CHECK(fled.situation.word_reward == doctest::Approx(LEXICON_ACT));
}

TEST_CASE("sense of duty rises with loyalty, kinship and sociability, falls with dominance, and colours doing as one it heeds said") {
    Simulation simulation = world(40);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    hearer.mind[Loyalty] = hearer.mind[Kinship] = hearer.mind[Sociability] = 7.0;
    hearer.mind[Dominance] = 0.0;
    CHECK(Simulation::duty(hearer) == doctest::Approx(TRAIT_MAX));
    hearer.mind[Dominance] = 3.5;
    CHECK(Simulation::duty(hearer) == doctest::Approx(TRAIT_MAX / 2.0));
    hearer.mind[Dominance] = 7.0;
    CHECK(Simulation::duty(hearer) == doctest::Approx(0.0));  // a rebel
    hearer.mind[Dominance] = 0.0;
    hearer.mind[Loyalty] = hearer.mind[Kinship] = hearer.mind[Sociability] = 1.0;
    CHECK(Simulation::duty(hearer) == doctest::Approx(1.0));  // left to chance
    // Did as told by one it regards well: the deed's joy times 1 plus DUTY_FELT times its duty less 1.
    simulation.index_cells();
    hearer.mind[Loyalty] = hearer.mind[Kinship] = hearer.mind[Sociability] = 7.0;
    hearer.close_turn = hearer.meant_turn = simulation.turn() - 1;
    hearer.meant_thing = 7;
    hearer.meant_close = hearer.was_close[7];  // neither nearer nor further
    hearer.meant_deed = hearer.last_choice = Rest;
    hearer.meant_liked = true;
    auto dutiful = simulation.sense(hearer);
    CHECK(hearer.judged_liked);
    CHECK(dutiful.situation.word_reward == doctest::Approx(LEXICON_ACT * (1.0 + DUTY_FELT * (TRAIT_MAX - 1.0))));
    hearer.mind[Dominance] = 7.0;  // a rebel feels it as unease
    hearer.close_turn = hearer.meant_turn = simulation.turn() - 1;
    hearer.meant_close = hearer.was_close[7];
    hearer.meant_liked = true;
    auto rebel = simulation.sense(hearer);
    CHECK(rebel.situation.word_reward == doctest::Approx(LEXICON_ACT * (1.0 - DUTY_FELT)));
    hearer.close_turn = hearer.meant_turn = simulation.turn() - 1;  // told by a stranger: as before
    hearer.meant_close = hearer.was_close[7];
    hearer.meant_liked = false;
    auto stranger = simulation.sense(hearer);
    CHECK(stranger.situation.word_reward == doctest::Approx(LEXICON_ACT));
}

TEST_CASE("heeding a word: an animal learns how it fares going nearer each thing, and further") {
    Simulation simulation = world(40);
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.add_agent(encode_dna(Species::Grazer), 13, 10);
    simulation.index_cells();
    simulation.sense(animal);
    animal.close_turn = simulation.turn() - 1;  // last turn the herd was further off: it has come nearer since
    animal.was_close[7] -= 0.2;
    simulation.sense(animal);
    CHECK(animal.moved[7] == 1);
    animal.close_turn = simulation.turn() - 1;  // and the turn after, it felt well
    animal.last_comfort = 2.0;
    simulation.sense(animal);
    CHECK(animal.nearer_comfort[7] == doctest::Approx(LEXICON_WORTH_RATE * 2.0));
    CHECK(animal.farther_comfort[7] == 0.0);
}

TEST_CASE("goals: what eases a need is learnt; the worst need picks a goal, held with rising urgency till reached or given up") {
    Simulation simulation = world(60);
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.index_cells();
    // Learnt from its own life: hunger eased the turn after it ate.
    animal.has_needs = true;
    animal.needs = {0.5, 0.0, 0.0, 0.0, 0.0, 0.0};
    animal.hunger = 20.0;
    animal.last_choice = Eat;
    simulation.sense(animal);
    CHECK(animal.relief_deeds[NeedHunger][Eat] == doctest::Approx(RELIEF_RATE * 0.3));
    CHECK(animal.relief_deeds[NeedHunger][Rest] == 0.0);
    // Alone, of a herding kind, loneliness is its worst need; resting is what it has found eases that most.
    animal.goal_kind = NoGoal;
    animal.relief_deeds = {};
    animal.relief_things = {};
    animal.relief_deeds[NeedLoneliness][Rest] = 0.3;
    animal.last_choice = Flee;
    auto first = simulation.sense(animal);
    REQUIRE(animal.goal_kind == GoalForDeed);
    CHECK(animal.goal_target == Rest);
    CHECK(animal.goal_need == NeedLoneliness);
    const double urgency = animal.goal_urgency;
    CHECK(urgency == doctest::Approx(animal.needs[NeedLoneliness]));
    CHECK(first.senses[SenseGoal + Goal] == 1.0);
    CHECK(first.senses[SenseGoal + GoalDeed + Rest] == 1.0);
    CHECK(first.senses[SenseGoal + GoalNeed + NeedLoneliness] == 1.0);
    CHECK(first.situation.goal_unease == doctest::Approx(GOAL_UNEASE * urgency));
    // Unmet a turn, it grows more urgent.
    auto second = simulation.sense(animal);
    CHECK(animal.goal_urgency == doctest::Approx(std::min(GOAL_URGENCY_MAX, urgency + GOAL_RISE * animal.needs[NeedLoneliness])));
    CHECK(second.situation.goal_unease == doctest::Approx(GOAL_UNEASE * animal.goal_urgency));
    // Done: the deed it sought, done last turn, is a joy for each unit of urgency.
    const double held = animal.goal_urgency;
    animal.goal_turn = simulation.turn() - 1;
    animal.last_choice = Rest;
    auto met = simulation.sense(animal);
    CHECK(animal.goals_reached == 1);
    CHECK(met.situation.goal_relief == doctest::Approx(GOAL_JOY * held));
    // Held past its patience, given up.
    REQUIRE(animal.goal_kind == GoalForDeed);  // its need remains: sought again
    animal.goal_turn = simulation.turn() - 10 * GOAL_PATIENCE;
    animal.last_choice = Flee;
    auto gave_up = simulation.sense(animal);
    CHECK(animal.goals_abandoned == 1);
    CHECK(gave_up.situation.goal_relief == doctest::Approx(-GOAL_GIVE_UP));
    // A thing worth much more takes its place, beyond its stubbornness.
    animal.relief_things[NeedLoneliness][7] = 100.0;  // the herd
    simulation.sense(animal);
    CHECK(animal.goals_switched == 1);
    CHECK(animal.goal_kind == GoalForThing);
    CHECK(animal.goal_target == 7);
    // A newborn starts with a share of what eased its parents' needs.
    Bitzkey& mother = simulation.add_agent(encode_dna(Species::Grazer), 20, 20);
    Bitzkey& father = simulation.add_agent(encode_dna(Species::Grazer), 21, 20);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Grazer), 22, 20);
    mother.relief_things[NeedHunger][4] = 0.4;
    father.relief_things[NeedHunger][4] = 0.2;
    simulation.inherit_relief(child, mother, &father);
    CHECK(child.relief_things[NeedHunger][4] == doctest::Approx(RELIEF_INHERIT * 0.3));
}

TEST_CASE("desire: what felt good is liked; a cue sparks it, lingering; the stronger pull is the goal; pleasure fades") {
    Simulation simulation = world(60);
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.index_cells();
    // Learnt from its own life: joy the turn after it browsed.
    animal.has_needs = true;
    animal.last_choice = Browse;
    animal.joy_mark = 0.0;
    animal.reward = 0.5;
    simulation.sense(animal);
    CHECK(animal.want_deeds[Browse] == doctest::Approx(WANTING_RATE * 0.5));
    CHECK(animal.want_deeds[Rest] == 0.0);
    // Heard a deed-word for browsing last turn: it sparks a desire; nothing eases its needs, so the desire is its goal.
    animal.goal_kind = NoGoal;
    animal.goal_desire = false;
    animal.relief_deeds = {};
    animal.relief_things = {};
    animal.want_deeds = {};
    animal.want_deeds[Browse] = 0.5;
    animal.spark_deeds = {};
    animal.reward = animal.joy_mark = 0.0;
    animal.last_choice = Flee;
    animal.meant_turn = simulation.turn() - 1;
    animal.meant_by_deed = true;
    animal.meant_deed = Browse;
    auto first = simulation.sense(animal);
    const double spark = DESIRE * 0.5 * HEARD_CUE * (0.5 + animal.feeling(Curiosity));
    CHECK(animal.spark_deeds[Browse] == doctest::Approx(spark));
    REQUIRE(animal.goal_kind == GoalForDeed);
    CHECK(animal.goal_desire);
    CHECK(animal.goal_target == Browse);
    CHECK(animal.goal_need == -1);
    CHECK(animal.desires_formed == 1);
    CHECK(animal.desires_by_cue[CueHeard] == 1);  // woken by the word heard
    CHECK(animal.goal_urgency == doctest::Approx(spark));
    CHECK(first.senses[SenseGoal + GoalDesire] == 1.0);
    for (int need = 0; need < GOAL_NEEDS; ++need) CHECK(first.senses[SenseGoal + GoalNeed + need] == 0.0);
    // Its cue gone, the spark lingers, the less each turn.
    animal.meant_turn = -10;
    simulation.sense(animal);
    CHECK(animal.spark_deeds[Browse] == doctest::Approx(spark * DESIRE_LINGER));
    // Done: joy as much as its pleasure has not faded, and the pleasure fades.
    const double held = animal.goal_urgency;
    animal.goal_turn = simulation.turn() - 1;
    animal.last_choice = Browse;
    auto met = simulation.sense(animal);
    CHECK(animal.desires_reached == 1);
    CHECK(met.situation.goal_relief == doctest::Approx(GOAL_JOY * held));
    CHECK(animal.fade_deeds[Browse] == doctest::Approx(PLEASURE_FADE));
    // A newborn starts with a share of what its parents liked.
    Bitzkey& mother = simulation.add_agent(encode_dna(Species::Grazer), 20, 20);
    Bitzkey& father = simulation.add_agent(encode_dna(Species::Grazer), 21, 20);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Grazer), 22, 20);
    mother.want_things[4] = 0.4;
    father.want_things[4] = 0.2;
    simulation.inherit_relief(child, mother, &father);
    CHECK(child.want_things[4] == doctest::Approx(WANTING_INHERIT * 0.3));
}

TEST_CASE("remembered places: a thing close is remembered where it stood; out of sight the place wakes desire, sensed as a way") {
    Simulation simulation = world(80);
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 30, 30);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 31, 30);  // its herd, beside it
    simulation.index_cells();
    constexpr int herd = 7;
    auto near = simulation.sense(animal);
    REQUIRE(near.senses[OUTSIDE_SENSES[herd]] >= CLOSE_SEEN);
    CHECK(animal.place_x[herd] == 30);
    CHECK(animal.place_y[herd] == 30);
    CHECK(animal.place_turn[herd] == simulation.turn());
    // Far off, out of sight: the remembered place wakes its liking for the herd, and that is its goal, westward.
    animal.x = 60;
    simulation.index_cells();
    animal.goal_kind = NoGoal;
    animal.goal_desire = false;
    animal.relief_deeds = {};
    animal.relief_things = {};
    animal.relief_ones.clear();
    animal.want_things = {};
    animal.want_things[herd] = 0.5;
    animal.spark_things = {};
    animal.fade_things = {};
    animal.meant_turn = animal.called_turn = -10;
    auto away = simulation.sense(animal);
    REQUIRE(away.senses[OUTSIDE_SENSES[herd]] == 0.0);
    CHECK(animal.spark_things[herd] == doctest::Approx(DESIRE * 0.5 * REMEMBERED_CUE * (0.5 + animal.feeling(Curiosity))));
    REQUIRE(animal.goal_kind == GoalForThing);
    CHECK(animal.goal_target == herd);
    CHECK(animal.goal_desire);
    CHECK(animal.goal_remembered);
    CHECK(animal.desires_by_cue[CueRemembered] == 1);  // woken by the place remembered
    CHECK(away.senses[SenseGoal + GoalEast] == doctest::Approx(-1.0));
    CHECK(away.senses[SenseGoal + GoalSouth] == 0.0);
    // Back at the place and nothing there: forgotten.
    other.x = other.y = 75;  // gone elsewhere
    animal.x = 30;
    simulation.index_cells();
    simulation.sense(animal);
    CHECK(animal.place_turn[herd] == -1);
}

TEST_CASE("ingenuity: what opens what is learnt; a goal shut to it is sought by steps, each handing back when reached") {
    struct KeepRules { double depth = PLAN_DEPTH; ~KeepRules() { PLAN_DEPTH = depth; } } keep;
    Simulation simulation = world(80);
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer, {{"patience", 7}, {"curiosity", 7}}), 30, 30);
    simulation.index_cells();
    constexpr int bow = OUTSIDE_SEEN + MakeBow, wood = OUTSIDE_SEEN + TakeWood, east = OUTSIDE_SEEN + GoEast, rest = OUTSIDE_SEEN + Rest;
    // Learnt: it rested, and going east, shut to it before, is open now.
    simulation.sense(animal);
    animal.has_needs = animal.has_open = true;
    animal.was_open.fill(true);
    animal.was_open[static_cast<std::size_t>(east)] = false;
    animal.moved = {};
    animal.last_choice = Rest;
    animal.opens.clear();
    simulation.sense(animal);
    REQUIRE(animal.opens.size() == 1);
    CHECK(animal.opens[0].from == rest);
    CHECK(animal.opens[0].to == east);
    CHECK(animal.opens[0].strength == doctest::Approx(OPENS_RATE));
    // Its goal to make a bow, shut to it; it learnt wood taken opens bow-making, and going east opens taking wood.
    PLAN_DEPTH = 8.0;
    animal.opens = {OpensLink{wood, bow, 0.8, false}, OpensLink{east, wood, 0.8, false}};
    animal.goal_kind = GoalForDeed;
    animal.goal_target = MakeBow;
    animal.goal_desire = true;
    animal.goal_need = -1;
    animal.goal_turn = simulation.turn() - 1;
    animal.goal_urgency = 0.5;
    animal.relief_deeds = {};
    animal.relief_things = {};
    animal.want_deeds = {};
    animal.want_deeds[MakeBow] = 0.5;
    animal.spark_deeds = {};
    animal.spark_deeds[MakeBow] = 0.5;
    animal.last_choice = Rest;
    auto chained = simulation.sense(animal);
    REQUIRE(std::find(chained.options.begin(), chained.options.end(), MakeBow) == chained.options.end());
    REQUIRE(std::find(chained.options.begin(), chained.options.end(), TakeWood) == chained.options.end());
    REQUIRE(animal.goal_kind == GoalForDeed);
    CHECK(animal.goal_steps == std::vector<int>{wood, east});
    CHECK(animal.chains_begun == 1);
    CHECK(chained.senses[SenseGoal + GoalDeed + GoEast] == 1.0);
    CHECK(chained.senses[SenseGoal + GoalDeed + MakeBow] == 0.0);
    CHECK(chained.senses[SenseGoal + GoalDepth] == doctest::Approx(2.0 / 3.0));
    // Gone east: that step reached hands back; wood still shut to it, it goes east again.
    animal.last_choice = GoEast;
    animal.step_turn = simulation.turn() - 1;
    simulation.sense(animal);
    CHECK(animal.steps_reached == 1);
    CHECK(animal.links_first_followed == 1);
    CHECK(animal.opens[1].used);
    // Going east held too long: that step given up, its link weakened and set aside; no other way to wood, wood is its step.
    REQUIRE(animal.goal_steps == std::vector<int>{wood, east});
    const double strength = animal.opens[1].strength;
    animal.last_choice = Rest;
    animal.step_turn = simulation.turn() - 1000;
    simulation.sense(animal);
    CHECK(animal.steps_given_up == 1);
    CHECK(animal.goal_steps == std::vector<int>{wood});
    CHECK(animal.opens[1].strength < strength);
    CHECK(animal.failed_links == std::vector<std::pair<int, int>>{{east, wood}});
    // Its goal let go: no steps.
    animal.goal_kind = NoGoal;
    animal.goal_target = -1;
    animal.spark_deeds = {};
    animal.want_deeds = {};
    simulation.sense(animal);
    CHECK(animal.goal_steps.empty());
    CHECK(animal.chains_unfinished == 1);  // it ended with a step open
    // A newborn starts with a share of what its parents learnt opens what.
    Bitzkey& mother = simulation.add_agent(encode_dna(Species::Grazer), 20, 20);
    Bitzkey& father = simulation.add_agent(encode_dna(Species::Grazer), 21, 20);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Grazer), 22, 20);
    mother.opens = {OpensLink{wood, bow, 0.4, true}};
    father.opens = {OpensLink{wood, bow, 0.2, false}};
    simulation.inherit_relief(child, mother, &father);
    REQUIRE(child.opens.size() == 1);
    CHECK(child.opens[0].strength == doctest::Approx(OPENS_INHERIT * 0.3));
    CHECK(!child.opens[0].used);
}

TEST_CASE("a grazer eating cooked meat leans toward meat, half as much as from marrow, and in time turns omnivore") {
    Simulation simulation(10, 40, 0, 1);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}, {"carrion", 7}}), 2, 20);
    simulation.index_cells();
    grazer.cooked_meat = 2;
    simulation.eat_carried(grazer);
    CHECK(grazer.cooked_meat == 1);
    CHECK(grazer.meat_lean == doctest::Approx(MARROW_LEAN * COOKED_LEAN));
    grazer.meat_lean = 1.0 - MARROW_LEAN * COOKED_LEAN / 2;
    simulation.eat_carried(grazer);
    CHECK(grazer.species == Species::Omnivore);
    CHECK(grazer.meat_lean == 0);
}

TEST_CASE("a predator may eat cooked fruit, not raw, fed a share, and leans toward omnivore") {
    Simulation simulation(10, 40, 0, 1);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 2, 20);
    simulation.index_cells();
    predator.carried_fruit = 1;
    CHECK(Simulation::fruit_share(predator, false) == 0.0);
    CHECK(Simulation::fruit_share(predator, true) == doctest::Approx(BROWSING[static_cast<std::size_t>(Species::Omnivore)] * PREDATOR_COOKED_FRUIT));
    predator.cooked_fruit = 2;
    predator.hunger = 50;
    simulation.eat_carried(predator);
    CHECK(predator.cooked_fruit == 1);
    CHECK(predator.carried_fruit == 1);  // raw, uneaten
    CHECK(predator.hunger < 50);
    CHECK(predator.meat_lean == doctest::Approx(MARROW_LEAN * COOKED_LEAN));
    predator.meat_lean = 1.0 - MARROW_LEAN * COOKED_LEAN / 2;
    simulation.eat_carried(predator);
    CHECK(predator.species == Species::Omnivore);
}

TEST_CASE("asking: a stuck goal is counted, calls while stuck are counted, and come free with one beside after a call it is relief") {
    Simulation simulation = world(80);
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer, {{"sociability", 7}}), 30, 30);
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Grazer, {{"sociability", 7}}), 31, 30);
    simulation.index_cells();
    animal.goal_kind = GoalForDeed;  // making a bow: shut to it
    animal.goal_target = MakeBow;
    animal.goal_desire = true;
    animal.goal_need = -1;
    animal.goal_turn = simulation.turn() - 1;
    animal.want_deeds = {};
    animal.want_deeds[MakeBow] = 0.5;
    animal.spark_deeds = {};
    animal.spark_deeds[MakeBow] = 0.5;
    animal.relief_deeds = {};
    animal.relief_things = {};
    auto stuck = simulation.sense(animal);
    REQUIRE(animal.goal_kind == GoalForDeed);
    CHECK(animal.stuck);
    CHECK(stuck.senses[SenseGoal + GoalStuck] == 1.0);  // it senses its goal stuck
    CHECK(animal.stuck_turns == 1);
    // It called while stuck; one that heard it gives to it, beside it: held to be judged.
    animal.help_call_turn = simulation.turn();
    friend_.help_to = animal.identifier;
    friend_.help_deed = Give;
    friend_.help_kind = HelpGave;
    friend_.help_turn = simulation.turn();
    friend_.help_pending = false;
    simulation.settle_help();
    REQUIRE(friend_.help_pending);
    // The next turn its goal is no longer shut: the help was useful, to both, and counted.
    friend_.help_turn = simulation.turn() - 1;
    animal.goal_target = GoEast;
    animal.want_deeds = {};  // nothing pulls it back to the bow
    animal.spark_deeds = {};
    simulation.sense(animal);
    CHECK(!animal.stuck);
    CHECK(animal.unstuck_after_call == 1);
    const double before = animal.reward, helper_before = friend_.reward;
    simulation.settle_help();
    CHECK(animal.helped == 1);
    CHECK(animal.helped_turn == simulation.turn());
    CHECK(animal.reward > before);
    CHECK(friend_.helping == 1);
    CHECK(friend_.help_given[HelpGave] == 1);
    CHECK(friend_.reward > helper_before);
    CHECK(friend_.help_to == -1);
    // Merely beside one that called, doing no helping deed: no help at all.
    animal.help_call_turn = simulation.turn();
    friend_.heard_from = animal.identifier;
    simulation.sense(friend_);
    CHECK(friend_.helping == 1);
}

TEST_CASE("projects: a long aim learnt from its life becomes its project, progress is felt, steps sought; leaders instruct; plans are confided") {
    struct KeepRules {
        int every = PROJECT_EVERY;
        double pull = PROJECT_PULL, instructed = INSTRUCTED_PULL;
        ~KeepRules() { PROJECT_EVERY = every; PROJECT_PULL = pull; INSTRUCTED_PULL = instructed; }
    } keep;
    PROJECT_EVERY = 1;
    PROJECT_PULL = 2.0;
    INSTRUCTED_PULL = 2.0;
    Simulation simulation = world(80);
    Bitzkey& leader = simulation.add_agent(encode_dna(Species::Grazer, {{"patience", 7}, {"curiosity", 7}}), 30, 30);
    Bitzkey& follower = simulation.add_agent(encode_dna(Species::Grazer), 31, 30);
    simulation.index_cells();
    // Learnt: its gear rose (a bow) while it felt good; that aim is worth enough, and it takes it up to raise it.
    leader.aim_sampled = true;
    leader.aim_agree = {};
    leader.aim_agree[SelfGear] = 0.9;  // it has moved its way, with good, nearly always
    leader.aim_last = {};
    leader.aim_good = 4.0;
    leader.aim_good_drift = 0.0;
    leader.bow = true;
    simulation.sense(leader);
    CHECK(leader.aim_value[SelfGear] > 0.0);
    REQUIRE(leader.project_aim == SelfGear);
    CHECK(leader.project_dir == 1);
    CHECK(leader.projects_taken == 1);
    // Progress felt as its gear rises again.
    leader.project_last = 0.0;
    auto progressed = simulation.sense(leader);
    CHECK(leader.project_progress_turns >= 1);
    CHECK(progressed.situation.goal_relief >= PROJECT_PROGRESS - 1e-9);
    CHECK(progressed.senses[SensePlan + PlanHeld] == 1.0);
    CHECK(progressed.senses[SensePlan + PlanSelf] == 1.0);
    // It learnt resting raises it: resting is its goal, a step of its project.
    leader.project_deeds = {};
    leader.project_deeds[Rest] = 0.5;
    leader.goal_kind = NoGoal;
    auto stepped = simulation.sense(leader);
    REQUIRE(leader.goal_kind == GoalForDeed);
    CHECK(leader.goal_target == Rest);
    CHECK(leader.goal_project);
    CHECK(stepped.senses[SenseGoal + GoalProject] == 1.0);
    // Doing it in its follower's sight shows it: the follower, regarding it, takes the step as an instruction.
    simulation.act(leader, Rest, stepped.situation);
    CHECK(leader.shown_step == Rest);
    CHECK(leader.plan_open);
    leader.shown_turn = simulation.turn() - 1;  // shown last turn
    follower.follows = leader.identifier;
    follower.known.push_back(Acquaintance{leader.identifier, REGARD_STRONG, 0});
    auto told = simulation.sense(follower);
    REQUIRE(follower.goal_kind == GoalForDeed);
    CHECK(follower.goal_target == Rest);
    CHECK(follower.goal_instructed);
    CHECK(follower.instructed_by == leader.identifier);
    CHECK(told.senses[SenseGoal + GoalInstructed] == 1.0);
    // Confided: the follower knows the plan, gains a share of its worth, and pursues it as a plan confided.
    auto sensed = simulation.sense(leader);
    sensed.situation.addressee = &follower;
    follower.project_aim = -1;
    // and the words its plan needs (see CONFIDE_WORDS): a deed-word for a step, not one for a deed that moves nothing
    leader.project_deeds = {};
    leader.project_deeds[Rest] = 0.5;
    leader.goal_kind = NoGoal;
    leader.deeds = {LexiconWord{FirstCall, {1, -1}, Rest, 1.0, 0}, LexiconWord{FirstCall + 1, {2, -1}, Dig, 1.0, 0}};
    follower.deeds.clear();
    simulation.act(leader, Confide, sensed.situation);
    REQUIRE(follower.deeds.size() == 1);
    CHECK(follower.deeds[0].thing == Rest);
    CHECK(follower.deeds[0].call == FirstCall);
    CHECK(simulation.deed_tally()[static_cast<std::size_t>(Species::Grazer)].confided == 1);
    CHECK(follower.project_deeds[Rest] == 0.5);  // and the steps (see CONFIDE_STEPS)
    CHECK(follower.project_deeds[Dig] == 0.0);
    CHECK(leader.confided == 1);
    CHECK(follower.confided_to == 1);
    CHECK(follower.project_aim == SelfGear);
    CHECK(follower.project_confided);
    CHECK(follower.project_from == leader.identifier);
    CHECK(follower.aim_value[SelfGear] > 0.0);
    // A project to thin its own group is dropped once it is fed (see HOSTILITY_IN_WANT).
    follower.project_aim = GroupOwn;
    follower.project_dir = -1;
    follower.project_confided = false;
    follower.in_want = false;
    simulation.sense(follower);
    CHECK(follower.project_aim != GroupOwn);
}

TEST_CASE("vendetta: one that struck it is an enemy; seen, its grudge sparks a goal to go after it; a challenge is a duel to submission, the loser shamed") {
    Simulation simulation = world(80);
    Bitzkey& victim = simulation.add_agent(encode_dna(Species::Grazer, {{"aggression", 7}, {"size", 7}}), 30, 30);
    Bitzkey& striker = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 0}}), 31, 30);
    simulation.index_cells();
    simulation.attack(striker, victim);
    REQUIRE(victim.alive());
    REQUIRE(victim.enemies.size() == 1);
    CHECK(victim.enemies[0].one == striker.identifier);
    CHECK(victim.enemies[0].grudge == doctest::Approx(ENEMY_STRUCK));
    // Seen, the grudge sparks; with nothing else pulling, going after it is its goal, a vendetta.
    victim.enemies[0].grudge = 1.0;
    victim.relief_deeds = {};
    victim.relief_things = {};
    victim.want_deeds = {};
    victim.want_things = {};
    victim.relief_ones.clear();
    victim.goal_kind = NoGoal;
    auto sensed = simulation.sense(victim);
    CHECK(victim.enemies[0].spark > 0.0);
    REQUIRE(victim.goal_kind == GoalForOne);
    CHECK(victim.goal_target == striker.identifier);
    CHECK(victim.goal_vendetta);
    CHECK(victim.vendettas_formed == 1);
    CHECK(sensed.senses[SenseGoal + GoalEnemy] == 1.0);
    // A challenge: fought to submission; the loser humbled and shamed before those who saw it.
    Bitzkey& leader = simulation.add_agent(encode_dna(Species::Grazer), 40, 40);
    Bitzkey& rival = simulation.add_agent(encode_dna(Species::Grazer), 41, 40);
    Bitzkey& onlooker = simulation.add_agent(encode_dna(Species::Grazer), 42, 40);
    simulation.index_cells();
    leader.realm = rival.realm = onlooker.realm = 7;
    leader.leader = true;
    auto offered = simulation.sense(rival);
    REQUIRE(offered.situation.challenge_to == &leader);
    CHECK(std::find(offered.options.begin(), offered.options.end(), Challenge) != offered.options.end());
    simulation.act(rival, Challenge, offered.situation);
    CHECK(rival.challenges_made == 1);
    rival.health = rival.max_health * 0.4;  // beaten
    simulation.settle_fights();
    CHECK(leader.challenges_faced == 1);
    CHECK(leader.challenges_held == 1);
    CHECK(rival.humbled_until == simulation.turn() + CHALLENGE_HUMBLED);
    const auto regard = [&](const Bitzkey& of) {
        for (const Acquaintance& known : onlooker.known) if (known.identifier == of.identifier) return known.regard;
        return 0.0;
    };
    CHECK(regard(rival) < 0.0);
    CHECK(regard(leader) > 0.0);
}

TEST_CASE("the map blind rule withholds the mental map and the way back to a meal") {
    struct KeepRules { int blind = MAP_BLIND; ~KeepRules() { MAP_BLIND = blind; } } keep;
    Simulation simulation = world(60);
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.index_cells();
    animal.places.push_back(MapPlace{1, 1, 0, {true, true, true, true}, {0.9, 0.9, 0.9, 0.9}, {}, {}});
    animal.food_memory = Place{12, 12};
    MAP_BLIND = 0;
    auto seeing = simulation.sense(animal);
    CHECK(seeing.senses[SenseMapFood] > 0.0);
    MAP_BLIND = 1;
    auto blind = simulation.sense(animal);
    CHECK(blind.senses[SenseMapFood] == 0.0);
    CHECK(std::find(blind.options.begin(), blind.options.end(), Revisit) == blind.options.end());
}

TEST_CASE("an animal addressing one always says something: silence and the alert are not among its calls") {
    Simulation simulation = world(40);
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    simulation.index_cells();
    for (int turn = 0; turn < 40; ++turn) {
        for (int action = 0; action < ACTION_COUNT; ++action) speaker.brain->output_biases[action] = action == Address ? 50.0 : -50.0;
        speaker.brain->output_biases[call_output(Silent)] = 50.0;  // it would rather keep quiet
        simulation.advance();
        if (!speaker.alive()) break;
        if (speaker.last_choice == Address && speaker.call_turn == simulation.turn() - 1 && speaker.call_kind == 0) {
            CHECK(speaker.call >= FirstCall);
        }
    }
}

TEST_CASE("an animal calls alongside its action: silence and the five calls always open, the alert when it has news") {
    CHECK(std::find(ACTIONS.begin(), ACTIONS.end(), "alert") == ACTIONS.end());  // no longer an action
    CHECK(OUTPUTS[call_output(AlertCall)] == "alert");
    struct Restore {
        int was = ALERTS;
        ~Restore() { ALERTS = was; }
    } restore;
    ALERTS = 1;
    Simulation simulation = world(30);
    const Dna dna = encode_dna(Species::Grazer, {{"sight", 7}});
    Bitzkey& grazer = simulation.add_agent(dna, 10, 10);
    simulation.add_agent(dna, 11, 10);  // its herd
    simulation.index_cells();
    auto calm = simulation.sense(grazer);
    CHECK(calm.calls == std::vector<int>{Silent, FirstCall, FirstCall + 1, FirstCall + 2, FirstCall + 3, FirstCall + 4});
    simulation.add_agent(encode_dna(Species::Predator), 10, 8);
    simulation.index_cells();
    auto alarmed = simulation.sense(grazer);
    REQUIRE(alarmed.situation.hunter != nullptr);
    CHECK(std::find(alarmed.calls.begin(), alarmed.calls.end(), AlertCall) != alarmed.calls.end());
    for (int turn = 0; turn < 20; ++turn) simulation.take_turn();  // and every animal that thinks calls something, or keeps silent
    for (const Bitzkey* agent : simulation.living()) CHECK((agent->call >= Silent && agent->call < CALL_OPTIONS));
}

struct NamingRules {  // the naming rules, as they were, after each test
    double naming = NAMING, keep = NAMING_KEEP, relief = NAMING_RELIEF;
    ~NamingRules() { NAMING = naming; NAMING_KEEP = keep; NAMING_RELIEF = relief; }
};

TEST_CASE("without naming no animal itches to tell or names anything") {
    NamingRules restore;
    NAMING = 0.0;
    Simulation simulation = world(30);
    for (int index = 0; index < 6; ++index) simulation.add_agent(encode_dna(Species::Grazer), 5 + index, 5);
    simulation.add_agent(encode_dna(Species::Predator), 8, 8);
    for (int turn = 0; turn < 10; ++turn) {
        simulation.take_turn();
        for (const Bitzkey* agent : simulation.living()) CHECK((agent->itch == 0.0 && agent->named == -1));
    }
}

TEST_CASE("with naming a herd beside a hunter is surprised and itches to tell, and the itch is kept with the world and passes when relieved") {
    NamingRules restore;
    NAMING = 1.0;
    Simulation simulation = world(30);
    const Dna bright = encode_dna(Species::Grazer, {{"intellect", 7}, {"sight", 7}});
    for (int index = 0; index < 8; ++index) simulation.add_agent(bright, 5 + index % 4, 5 + index / 4);
    simulation.add_agent(encode_dna(Species::Predator), 8, 9);
    double most = 0.0;
    for (int turn = 0; turn < 30; ++turn) {
        simulation.take_turn();
        for (const Bitzkey* agent : simulation.living()) {
            CHECK((agent->itch >= 0.0 && agent->itch <= 1.0));
            if (agent->named >= 0) CHECK(agent->named < OUTSIDE_SEEN);  // the thing that most surprised it
            CHECK((agent->outside_surprise >= 0.0 && agent->outside_surprise <= 1.0));
            if (agent->species == Species::Grazer) most = std::max(most, agent->itch);
        }
    }
    CHECK(most > 0.0);
    Bitzkey* agent = simulation.living().front();
    agent->itch = 0.75;
    agent->named = 1;
    agent->named_turn = 42;
    agent->surprised[3] = 0.5;
    agent->foresaw[2] = 0.25;
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    const Bitzkey* again = loaded->find_agent(agent->identifier);
    REQUIRE(again);
    CHECK((again->itch == doctest::Approx(0.75) && again->named == 1 && again->named_turn == 42));
    CHECK((again->surprised[3] == doctest::Approx(0.5) && again->foresaw[2] == doctest::Approx(0.25)));
    agent->relieved = true;
    simulation.settle_call(*agent);
    CHECK((agent->itch == 0.0 && !agent->relieved));
}

struct CueRules {  // the cue rules, as they were, after each test
    int cues = CUES;
    double urge = CUE_URGE, copy = CUE_COPY, drift = CRY_DRIFT;
    ~CueRules() { CUES = cues; CUE_URGE = urge; CUE_COPY = copy; CRY_DRIFT = drift; }
};

TEST_CASE("without cues an animal's calls are its brain's alone") {
    CueRules restore;
    CUES = 0;
    Simulation simulation = world(30);
    for (int index = 0; index < 6; ++index) simulation.add_agent(encode_dna(Species::Grazer), 5 + index, 5);
    for (int turn = 0; turn < 10; ++turn) simulation.take_turn();
    for (const Bitzkey* agent : simulation.living()) CHECK(agent->call_kind == 0);
}

TEST_CASE("with cues the dullest voice the cue of what they do by instinct, or keep silent, and the struck cry out") {
    CueRules restore;
    CUES = 1;
    CUE_URGE = 1.0;
    CUE_COPY = 0.0;
    Simulation simulation = world(30);
    const Dna dull = encode_dna(Species::Grazer, {{"intellect", 0}});
    std::set<int> dullards;  // these alone: any young born may be brighter
    for (int index = 0; index < 6; ++index) dullards.insert(simulation.add_agent(dull, 5 + index, 5).identifier);
    int instinct = 0, cries = 0;
    for (int turn = 0; turn < 10; ++turn) {
        if (turn == 5) simulation.living().front()->struck_turn = simulation.turn();
        simulation.take_turn();
        for (const Bitzkey* agent : simulation.living()) {
            if (!dullards.contains(agent->identifier)) continue;
            if (agent->call_kind == 2) {
                ++instinct;
                CHECK(agent->call == agent->cue(agent->last_choice));
            } else if (agent->call_kind == 1) {
                ++cries;
                CHECK(agent->call == agent->own_cry());
            }
            CHECK(agent->call_kind != 3);  // none chooses
        }
    }
    CHECK(instinct > 0);
    CHECK(cries > 0);
    CUE_URGE = 0.0;  // by instinct, with no urge, silent
    simulation.take_turn();
    for (const Bitzkey* agent : simulation.living()) {
        if (agent->call_kind == 2) CHECK(agent->call == Silent);
    }
}

TEST_CASE("with cues the brightest choose their calls, and cues are taken on from others and kept with the world") {
    CueRules restore;
    CUES = 1;
    CUE_COPY = 1.0;
    Simulation simulation = world(30);
    const Dna bright = encode_dna(Species::Grazer, {{"intellect", 7}, {"sight", 7}});
    for (int index = 0; index < 8; ++index) simulation.add_agent(bright, 5 + index % 4, 5 + index / 4);
    bool taken = false;
    for (int turn = 0; turn < 30 && !taken; ++turn) {
        simulation.take_turn();
        for (const Bitzkey* agent : simulation.living()) {
            if (agent->call_kind == 2) CHECK(agent->intelligence() < 1.0);  // only those short of the brightest act by instinct
            taken = taken || std::any_of(agent->cues.begin(), agent->cues.end(), [](std::int8_t cue) { return cue >= 0; });
        }
    }
    CHECK(taken);
    Bitzkey* agent = simulation.living().front();
    agent->cues[Eat] = FirstCall + 2;
    agent->cry = FirstCall + 3;
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    const Bitzkey* again = loaded->find_agent(agent->identifier);
    REQUIRE(again);
    CHECK((again->cues == agent->cues && again->cry == FirstCall + 3 && again->cue(Eat) == FirstCall + 2));
}

TEST_CASE("a world keeps its calls when saved and loaded") {
    Simulation simulation = world(20);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    caller.call = FirstCall + 4;
    caller.call_turn = 7;
    caller.last_call = FirstCall + 4;
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    const Bitzkey* again = loaded->find_agent(caller.identifier);
    REQUIRE(again);
    CHECK((again->call == FirstCall + 4 && again->call_turn == 7 && again->last_call == FirstCall + 4));
}

TEST_CASE("a brain saved before calls loads with its actions as they were and its calls unweighted") {
    PyRandom rng(4);
    const Brain brain = Brain::random(rng, 1, 20);
    nlohmann::ordered_json record = brain.to_record();
    auto& actions = record["actions"];
    auto& rows = record["output_weights"];
    auto& biases = record["output_biases"];
    actions.erase(actions.begin() + ACTION_COUNT + FirstCall, actions.end());  // its outputs to the alert, as they were
    rows.erase(rows.begin() + ACTION_COUNT + FirstCall, rows.end());
    biases.erase(biases.begin() + ACTION_COUNT + FirstCall, biases.end());
    const Brain old = Brain::from_record(nlohmann::json::parse(record.dump()));
    CHECK(old.output_weights[FeedYoung][3] == doctest::Approx(brain.output_weights[FeedYoung][3]));
    CHECK(old.output_biases[call_output(AlertCall)] == doctest::Approx(brain.output_biases[call_output(AlertCall)]));
    CHECK(old.output_biases[call_output(FirstCall)] == 0.0);
}

TEST_CASE("an animal's memory is written as it chooses, read back as it senses, and kept with the world") {
    Simulation simulation = world(30);
    for (int index = 0; index < 6; ++index) simulation.add_agent(encode_dna(Species::Grazer), 5 + index, 5);
    simulation.add_agent(encode_dna(Species::Predator), 20, 20);
    for (int turn = 0; turn < 6; ++turn) simulation.take_turn();
    const Bitzkey* grazer = nullptr;
    for (const Bitzkey* agent : simulation.living()) {
        if (agent->species == Species::Grazer && agent->last_wrote) grazer = agent;
    }
    REQUIRE(grazer);
    CHECK(std::any_of(grazer->held.begin(), grazer->held.end(), [](double held) { return held != 0.0; }));
    CHECK(grazer->past.size() <= static_cast<std::size_t>(MEMORY_STEPS));
    Bitzkey& reader = *simulation.find_agent(grazer->identifier);
    const auto sensed = simulation.sense(reader).senses;
    for (int held = 0; held < MEMORY_NEURONS; ++held) CHECK(sensed[SenseMemory + held] == grazer->held[held]);
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    const Bitzkey* again = loaded->find_agent(grazer->identifier);
    REQUIRE(again);
    CHECK((again->held == grazer->held && again->past == grazer->past && again->last_wrote == grazer->last_wrote));
}

TEST_CASE("an animal's mental map remembers each place by season, points to the best, and forgets the longest ago") {
    Simulation simulation = world(60);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 4, 4);
    simulation.index_cells();
    Senses found{};
    found[SenseGrassHere] = 1.0;  // food here
    found[SenseClimateDiscomfort] = 0.5;
    simulation.note_place(grazer, found);
    REQUIRE(grazer.places.size() == 1);
    const MapPlace& first = grazer.places[0];
    const auto quarter = static_cast<std::size_t>(season(simulation.turn()));
    CHECK((first.column == 0 && first.row == 0 && first.seen[quarter] && first.food[quarter] == 1.0 && first.comfort[quarter] == 0.5));
    found[SenseGrassHere] = 0.0;
    simulation.note_place(grazer, found);  // again, finding none: by Map learning toward it
    CHECK(grazer.places[0].food[quarter] == doctest::Approx(1 - MAP_LEARNING));
    grazer.x = 30;  // a patch with no food, far east of the first
    grazer.y = 4;
    found[SenseThreatCloseness] = 0.8;  // and a hunter close
    simulation.note_place(grazer, found);
    const auto senses = simulation.sense(grazer).senses;
    CHECK(senses[SenseMapFood] == doctest::Approx(1 - MAP_LEARNING));
    CHECK(senses[SenseMapFoodEast] < 0);  // the food lies back west
    CHECK(senses[SenseMapDanger] == doctest::Approx(0.8));
    CHECK(std::abs(senses[SenseMapDangerEast]) < 0.1);  // the danger is here
    CHECK(senses[SenseMapComfort] == 0.0);  // it has known no place next season
    const int places = MAP_PLACES;
    MAP_PLACES = 2;
    grazer.x = 50;
    simulation.note_place(grazer, found);  // a third place: the one longest ago is forgotten
    CHECK(grazer.places.size() == 2);
    CHECK(std::none_of(grazer.places.begin(), grazer.places.end(), [](const MapPlace& place) { return place.column == 0; }));
    MAP_PLACES = places;
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    CHECK(loaded->find_agent(grazer.identifier)->places == grazer.places);
}

TEST_CASE("an animal remembers others by what they did to it, senses the nearest, and knows a caller") {
    Simulation simulation = world(40);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 10, 10);
    Bitzkey& friendly = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    Bitzkey& brute = simulation.add_agent(encode_dna(Species::Predator), 10, 12);  // within earshot
    simulation.index_cells();
    simulation.note_deed(grazer, friendly, ALERT_DEED);  // it heeded an alert
    simulation.struck(grazer, brute);                    // and was struck
    REQUIRE(grazer.known.size() == 2);
    CHECK((grazer.known[0].identifier == friendly.identifier && grazer.known[0].regard == ALERT_DEED));
    CHECK(grazer.known[1].regard == BLOW_DEED);
    simulation.note_deed(grazer, friendly, FEEDING_DEED);  // a later deed moves its regard by Regard learning
    CHECK(grazer.known[0].regard == doctest::Approx(ALERT_DEED + REGARD_LEARNING * (FEEDING_DEED - ALERT_DEED)));
    auto senses = simulation.sense(grazer).senses;
    CHECK(senses[SenseKnownRegard] == doctest::Approx(grazer.known[0].regard));  // the nearest it knows: the friend, two east
    CHECK(senses[SenseKnownEast] > 0);
    CHECK(senses[SenseKnownCloseness] > 0);
    CHECK(senses[SenseCallerKnown] == 0.0);
    brute.call = FirstCall;  // the brute calls
    brute.call_turn = simulation.turn() - 1;
    senses = simulation.sense(grazer).senses;
    CHECK(senses[SenseCallerKnown] == 1.0);
    CHECK(senses[SenseCallerRegard] == doctest::Approx(BLOW_DEED));
    const int acquaintances = ACQUAINTANCES;
    ACQUAINTANCES = 2;
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Grazer), 20, 20);
    simulation.note_deed(grazer, stranger, MATING_DEED);  // a third: the one regarded least, either way, is forgotten
    CHECK(grazer.known.size() == 2);
    CHECK(std::none_of(grazer.known.begin(), grazer.known.end(), [&](const Acquaintance& one) { return one.identifier == friendly.identifier; }));
    ACQUAINTANCES = acquaintances;
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    CHECK(loaded->find_agent(grazer.identifier)->known == grazer.known);
}

TEST_CASE("stones lie scattered once, and bone and wood pile up where bodies fall") {
    Simulation simulation = world();
    int stones = 0;
    for (int y = 0; y < simulation.height(); ++y) {
        for (int x = 0; x < simulation.width(); ++x) stones += simulation.pile_at(x, y, StonePile);
    }
    CHECK(stones > 0);
    CHECK(stones <= simulation.width() * simulation.height() / STONE_SCATTER_PER);

    Bitzkey& carrier = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 3, 3);
    carrier.carried_stone = 1;
    carrier.carried_wood = 2;
    CHECK(carrier.load() == 3);

    simulation.add_to_pile(5, 5, WoodPile, 2);
    simulation.index_cells();
    simulation.take_turn();
    CHECK(simulation.pile_at(5, 5, WoodPile) == 2);  // not rotted yet
    const double wood_lasts = WOOD_LASTS;
    WOOD_LASTS = 0;
    simulation.index_cells();
    simulation.take_turn();
    WOOD_LASTS = wood_lasts;
    CHECK(simulation.pile_at(5, 5, WoodPile) == 0);
}

TEST_CASE("a deed seen counts for a share, a blow only against one's own kind, and lighting a fire pays") {
    Simulation simulation(40, 40, 0, 1);
    Bitzkey& doer = simulation.add_agent(encode_dna(Species::Omnivore, {{"sight", 7}}), 10, 10);
    Bitzkey& watcher = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 12, 10);
    Bitzkey& kin = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 11, 10);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Predator, {{"sight", 7}}), 10, 11);
    simulation.index_cells();
    simulation.deed_seen(doer, BLOW_DEED, &kin, HarmDeed);
    REQUIRE(watcher.known.size() == 1);
    CHECK(watcher.known[0].regard == doctest::Approx(BLOW_DEED * WITNESS_SHARE));
    CHECK(kin.known.empty());  // the victim's own regard is the blow's, not a witness's
    CHECK(watcher.known[0].danger == doctest::Approx(WITNESS_SHARE));
    const double regard_before = watcher.known[0].regard, danger_before = watcher.known[0].danger;
    simulation.deed_seen(doer, BLOW_DEED, &stranger, HarmDeed);
    CHECK(watcher.known[0].regard == regard_before);  // no wrong to it, not its own kind struck
    CHECK(watcher.known[0].danger > danger_before);   // yet it has seen what the doer can do
    doer.weapon = NoWeapon;
    const double skill_before = watcher.known[0].skill;
    simulation.note_deed(watcher, doer, CRAFT_DEED, 1.0, SkillDeed, false);
    CHECK(watcher.known[0].skill > skill_before);
    CHECK(simulation.sense(watcher).senses[SenseKnownSkill] == doctest::Approx(watcher.known[0].skill));
    CHECK(simulation.sense(watcher).senses[SenseKnownDanger] == doctest::Approx(watcher.known[0].danger));
    watcher.known[0].regard = regard_before;
    const double reward = doer.reward;
    doer.weapon = Club;
    ++doer.carried_wood;  // the second stick, rubbed against its club
    simulation.light_fire(doer);
    CHECK(doer.reward == doctest::Approx(reward + FIRE_JOY));
    CHECK(watcher.known[0].regard == doctest::Approx(regard_before + REGARD_LEARNING * WITNESS_SHARE * (FIRE_DEED - regard_before)));
    Bitzkey& crafter = simulation.add_agent(doer.dna, 14, 10);
    simulation.index_cells();
    simulation.deed_seen(crafter, CRAFT_DEED, nullptr, SkillDeed);
    simulation.deed_seen(crafter, CRAFT_DEED, nullptr, SkillDeed);
    const auto seen = std::find_if(watcher.known.begin(), watcher.known.end(), [&](const Acquaintance& one) { return one.identifier == crafter.identifier; });
    REQUIRE(seen != watcher.known.end());
    CHECK(seen->skill >= SKILL_HELD);  // two crafts seen are enough to be held skilled
    CHECK(seen->regard < REGARD_STRONG);  // though no friend for it
}

TEST_CASE("an enemy is no pleasure to see but a pleasure to strike, and a friend the reverse") {
    Simulation simulation(40, 40, 0, 1);
    Bitzkey& agent = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 10, 10);
    Simulation::Situation near;
    const double plain = simulation.comfort(agent, near);
    near.regard_near = 0.8;
    CHECK(simulation.comfort(agent, near) == doctest::Approx(plain + REGARD_COMFORT * 0.8 * (0.5 + agent.feeling(Trust))));
    near.regard_near = -0.8;
    CHECK(simulation.comfort(agent, near) == doctest::Approx(plain - REGARD_COMFORT * 0.8 * (0.5 + agent.fearfulness())));
    near.regard_near = 0.3;
    CHECK(simulation.comfort(agent, near) == doctest::Approx(plain));  // neither friend nor enemy
    CHECK(simulation.harm_felt(agent, -1.0) == doctest::Approx(GRUDGE_JOY * (0.5 + agent.feeling(Aggression))));
    CHECK(simulation.harm_felt(agent, 1.0) == doctest::Approx(-GRUDGE_JOY * (0.5 + agent.feeling(Empathy))));
    CHECK(simulation.harm_felt(agent, 0.2) == 0.0);
    CHECK(simulation.help_felt(agent, 1.0) == doctest::Approx(FRIEND_JOY * (0.5 + agent.feeling(Empathy))));
    CHECK(simulation.help_felt(agent, -1.0) == 0.0);
}

TEST_CASE("one held skilled comforts and is copied, a teacher anchors its student, and one to follow spares dread") {
    Simulation simulation(40, 40, 0, 1);
    Bitzkey& agent = simulation.add_agent(encode_dna(Species::Omnivore, {{"sight", 7}}), 10, 10);
    Simulation::Situation near;
    const double plain = simulation.comfort(agent, near);
    near.skill_near = 0.8;
    CHECK(simulation.comfort(agent, near) == doctest::Approx(plain + SKILL_COMFORT * 0.8 * (0.5 + agent.feeling(Curiosity))));
    near.skill_near = 0.3;
    CHECK(simulation.comfort(agent, near) == doctest::Approx(plain));  // not held skilled
    near.teacher_steps = ELDER_REACH;
    CHECK(simulation.comfort(agent, near) == doctest::Approx(plain + ELDER_COMFORT * (0.5 + agent.feeling(Trust))));
    near.teacher_steps = ELDER_REACH + 1;
    CHECK(simulation.comfort(agent, near) == doctest::Approx(plain));  // too far from it
    Simulation::Situation danger;
    danger.threats = 2;
    agent.mind[Fear] = 1.0;
    danger.regard_near = 0.8;
    const double alone = simulation.comfort(agent, danger);
    danger.known_steps = FOLLOW_REACH;
    CHECK(simulation.comfort(agent, danger) > alone);  // a friend beside it with danger in sight
    danger.threats = 0;
    const double calm = simulation.comfort(agent, danger);
    danger.known_steps = -1;
    CHECK(simulation.comfort(agent, danger) == doctest::Approx(calm));  // no danger, nothing spared

    Bitzkey& doer = simulation.add_agent(agent.dna, 12, 10);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 11, 11);
    simulation.index_cells();
    const double watching = WATCH_LEARNING;
    WATCH_LEARNING = 1.0;
    agent.known.push_back(Acquaintance{doer.identifier, -1.0, 0, 0.0, 0.0});
    stranger.known.push_back(Acquaintance{doer.identifier, 0.0, 0, 0.0, 0.9});
    simulation.deed_seen(doer, CRAFT_DEED, nullptr, SkillDeed, 1);
    CHECK((agent.crafts & 2) == 0);  // held a foe: nothing learnt from it
    CHECK((stranger.crafts & 2) == 0);  // not of its kind
    agent.known[0].regard = 0.0;  // no foe, skilled or not
    simulation.deed_seen(doer, CRAFT_DEED, nullptr, SkillDeed, 1);
    CHECK((agent.crafts & 2) != 0);
    CHECK(agent.craft_source[1] == 4);
    WATCH_LEARNING = watching;
}

TEST_CASE("an enemy's alert is refused, and a friend's is heeded from further") {
    Simulation simulation(40, 40, 0, 1);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 10, 10);
    Bitzkey& listener = simulation.add_agent(caller.dna, 11, 10);
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator), 20, 20);
    simulation.index_cells();
    REQUIRE(simulation.herd_mate(caller, listener));
    listener.known.push_back(Acquaintance{caller.identifier, -0.9, 0});
    simulation.alert(caller, hunter);
    CHECK_FALSE(listener.alarm);
    CHECK(simulation.regard_counts[Simulation::AlertsRefused].load() == 1);
    listener.known[0].regard = 0.9;
    listener.mind[Trust] = 0;  // no trust of its own: only a friend's word reaches it
    simulation.alert(caller, hunter);
    CHECK(simulation.regard_counts[Simulation::AlertsFromFriends].load() == 1);
}

TEST_CASE("a deed colours the view of the doer's whole faction, and a stranger is taken at its colour's worth") {
    Simulation simulation(40, 40, 0, 1);
    Bitzkey& agent = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 7}}), 10, 10);
    Bitzkey& brute = simulation.add_agent(encode_dna(Species::Predator), 11, 10);
    Bitzkey& same = simulation.add_agent(brute.dna, 13, 10);
    Bitzkey& unlike = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"speed", 1}}), 10, 13);
    simulation.index_cells();
    simulation.note_deed(agent, brute, BLOW_DEED);
    REQUIRE(agent.factions.size() == 1);
    CHECK(simulation.regard_for(agent, brute) == doctest::Approx(BLOW_DEED));  // its own deed counts in full
    CHECK(simulation.regard_for(agent, same) == doctest::Approx(BLOW_DEED * FACTION_SHARE));
    if (ring_difference(unlike.dna, brute.dna) > FACTION_WIDTH) CHECK(simulation.regard_for(agent, unlike) == 0.0);
    agent.known.clear();
    Senses senses = simulation.sense(agent).senses;
    CHECK(senses[SenseKnownRegard] == doctest::Approx(BLOW_DEED * FACTION_SHARE));  // sensed as one it knows would be
    CHECK(senses[SenseKnownCloseness] > 0);
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    REQUIRE(loaded->find_agent(agent.identifier)->factions.size() == 1);
}

TEST_CASE("hot land near water grows grass as temperate land does, and can be tilled") {
    Simulation::Settings settings{80, 80, 0, 5};
    settings.ocean = 30;
    Simulation simulation(settings);
    const auto near_water = [&](int x, int y) {
        for (int dy = -WATERED_REACH; dy <= WATERED_REACH; ++dy) {
            for (int dx = std::abs(dy) - WATERED_REACH; dx <= WATERED_REACH - std::abs(dy); ++dx) {
                if (simulation.sea(py_mod(x + dx, 80), y + dy)) return true;
            }
        }
        return false;
    };
    Cell shore{-1, -1};
    for (int y = 0; y < 80; ++y) {
        int count = 0;
        for (int x = 0; x < 80; ++x) {
            const bool expected = zone_temperature(y, 80) == Hot && !simulation.sea(x, y) && near_water(x, y);
            CHECK(simulation.watered(x, y) == expected);
            count += expected;
            if (expected) shore = {x, y};
        }
        CHECK(simulation.watered_in_row(y) == count);
    }
    REQUIRE(shore.x >= 0);
    CHECK(simulation.growth_at(shore.x, shore.y) == 1.0);
    CHECK(std::find(simulation.grass_rows().begin(), simulation.grass_rows().end(), shore.y) != simulation.grass_rows().end());
    Bitzkey& farmer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), shore.x, shore.y);
    farmer.weapon = Club;
    simulation.dig(farmer);
    CHECK(simulation.arable_at(shore.x, shore.y));

    const int reach = WATERED_REACH;
    WATERED_REACH = 0;
    simulation.take_turn();
    CHECK_FALSE(simulation.watered(shore.x, shore.y));  // none, by the rule
    WATERED_REACH = reach;
}

TEST_CASE("fruit leaves a seed, a tool works temperate land, and a seed is planted there or eaten") {
    Simulation simulation(40, 40, 0, 1);
    int temperate = -1, hot = -1;
    for (int y = 0; y < 40; ++y) {
        if (zone_temperature(y, 40) == Medium) temperate = y;
        if (zone_temperature(y, 40) == Hot) hot = y;
    }
    REQUIRE((temperate >= 0 && hot >= 0));
    Bitzkey& farmer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, temperate);
    Bitzkey& nomad = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, hot);
    farmer.weapon = nomad.weapon = Club;
    simulation.dig(farmer);
    simulation.dig(nomad);
    CHECK(simulation.arable_at(5, temperate));
    CHECK_FALSE(simulation.arable_at(5, hot));
    farmer.carried_fruit = 1;
    simulation.eat_carried(farmer);
    CHECK(farmer.carried_seed == 1);
    farmer.cooked_fruit = 1;
    simulation.eat_carried(farmer);
    CHECK(farmer.carried_seed == 1);  // cooking ends a seed
    const double reward = farmer.reward;
    const std::size_t seeds = simulation.seeds().size();
    simulation.plant_seed(farmer);
    CHECK(simulation.seeds().size() == seeds + 1);
    CHECK(farmer.carried_seed == 0);
    CHECK(farmer.reward == doctest::Approx(reward + PLANTING_JOY * (0.5 + farmer.feeling(Curiosity))));
    farmer.carried_seed = 1;
    farmer.hunger = 50;
    simulation.eat_seed(farmer);
    CHECK(farmer.carried_seed == 0);
    CHECK(farmer.hunger < 50);
}

TEST_CASE("possessions are demanded, fought over, stolen and given; foes, victory and cowardice move regard") {
    Simulation simulation = world();
    Bitzkey& taker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& owner = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    Bitzkey& onlooker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 6);
    simulation.index_cells();
    for (Bitzkey* one : {&taker, &owner, &onlooker}) {
        for (int trait : {Aggression, Dominance, Empathy, Sociability}) one->mind[trait] = 0.0;
    }
    CHECK(Simulation::foe_level(onlooker) == doctest::Approx(0.5 * FOE_LEVEL));
    onlooker.known.push_back(Acquaintance{owner.identifier, -0.9, 0});
    CHECK(simulation.is_foe(onlooker, owner));
    onlooker.known.back().regard = 0.0;

    owner.hide = static_cast<int>(Species::Predator);
    owner.weapon = StoneAxe;
    CHECK(Simulation::better_possession(taker, owner) == HidePossession);  // the hide is most better
    simulation.demand(taker, owner, HidePossession);  // asked, a meek owner yields
    CHECK(taker.hide == static_cast<int>(Species::Predator));
    CHECK(owner.hide == 0);
    CHECK(simulation.fights().empty());

    owner.mind[Aggression] = 7.0;  // a fierce owner fights
    simulation.demand(taker, owner, WeaponPossession);
    REQUIRE(simulation.fights().size() == 1);
    CHECK(simulation.regard_for(onlooker, taker) == -1.0);  // a foe while it fights to take
    taker.mind[Aggression] = 7.0;
    Simulation::Sensed sensed = simulation.sense(taker);
    simulation.act(taker, Rest, sensed.situation);  // in a fight, it fights
    CHECK(taker.last_action == "fought");
    CHECK(owner.health < owner.max_health);
    owner.health = owner.max_health / 2;  // beaten
    simulation.settle_fights();
    CHECK(simulation.fights().empty());
    CHECK(taker.weapon == StoneAxe);
    CHECK(owner.weapon == NoWeapon);
    CHECK(simulation.regard_for(onlooker, taker) > -1.0);  // the fight over

    owner.health = owner.max_health;
    owner.armour = WoodArmour;
    const double before = simulation.regard_for(onlooker, taker);
    simulation.steal(taker, owner, ArmourPossession);  // a theft seen
    CHECK(taker.armour == WoodArmour);
    const auto held = [&](const Bitzkey& by) {  // as remembered, the fight aside
        for (const Acquaintance& one : by.known) {
            if (one.identifier == taker.identifier) return one.regard;
        }
        return 0.0;
    };
    CHECK(held(onlooker) < before);
    CHECK(held(owner) < held(onlooker));  // twice the wrong to its victim
    REQUIRE(simulation.fights().size() == 1);  // and it fights to get it back
    taker.last_action = "fled";  // the thief runs
    simulation.settle_fights();
    CHECK(owner.armour == WoodArmour);  // and gives it up

    const auto seen = std::find_if(onlooker.known.begin(), onlooker.known.end(), [&](const Acquaintance& one) { return one.identifier == taker.identifier; });
    REQUIRE(seen != onlooker.known.end());
    seen->regard = REGARD_STRONG;  // a friend
    simulation.deed_seen(taker, 0.0, nullptr, CowardDeed);  // a friend's cowardice
    CHECK(seen->regard < REGARD_STRONG);

    onlooker.mind[Empathy] = 7.0;  // a kind one gives a friend what it lacks
    owner.known.push_back(Acquaintance{onlooker.identifier, 0.0, 0});
    onlooker.known.push_back(Acquaintance{owner.identifier, REGARD_STRONG, 0});
    onlooker.hide = static_cast<int>(Species::Grazer);
    simulation.give(onlooker, owner, HidePossession);
    CHECK(owner.hide == static_cast<int>(Species::Grazer));
    CHECK(onlooker.hide == 0);
    CHECK(simulation.regard_for(owner, onlooker) > 0);
}

TEST_CASE("fights are settled after every turn, however it is acted, one fight at a time for each") {
    Simulation simulation = world();
    Bitzkey& taker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& owner = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 7, 5);
    simulation.index_cells();
    simulation.begin_fight({taker.identifier, owner.identifier, WeaponPossession, false});
    simulation.begin_fight({taker.identifier, other.identifier, WeaponPossession, false});  // a second, for the same one
    simulation.begin_fight({other.identifier, owner.identifier, HidePossession, false});
    simulation.settle_fights();
    CHECK(simulation.fights().size() == 1);  // the rest dropped
    owner.health = owner.max_health / 2;
    simulation.take_turn();
    CHECK(simulation.fights().empty());  // won, and settled with the turn
}

TEST_CASE("a hide skinned from a fresh body warms, armours and draws regard; fleeing in it is a lie, and the envious want it") {
    Simulation simulation = world();
    Bitzkey& skinner = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 5);
    Bitzkey& seer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 5);
    Bitzkey& body = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}, {"armour", 6}}), 5, 6);
    simulation.index_cells();
    simulation.die(body, "killed");
    skinner.weapon = StoneAxe;
    const double bare = Simulation::gear_toughness(skinner);
    simulation.skin(skinner, body);
    CHECK(skinner.hide == static_cast<int>(Species::Predator));
    CHECK(skinner.hide_armour == doctest::Approx(HIDE_ARMOUR_SHARE * body.physique(Armour)));
    CHECK(body.skinned);
    CHECK(Simulation::gear_toughness(skinner) == doctest::Approx(bare + (1 - SIZE_IN_MIGHT) * skinner.hide_armour));
    const double home = skinner.climate.temperature;
    CHECK(skinner.climate_steps(home + 1) == 0);  // a step colder, kept out
    CHECK(skinner.climate_steps(home + 2) == doctest::Approx(1.0));
    CHECK(skinner.climate_steps(home - 1) == doctest::Approx(1.0));  // but not heat
    simulation.skin(seer, body);
    CHECK(seer.hide == 0);  // already skinned
    CHECK(seer.last_action == "sought a body");

    REQUIRE(seer.known.size() == 1);  // it saw the skinning, a craft
    const double skilled = seer.known[0].regard;
    for (int turn = 0; turn < 5; ++turn) simulation.deed_seen(skinner, PRESTIGE_GARB, nullptr, GarbDeed);
    const double won = seer.known[0].regard - skilled;
    CHECK(won > 0);
    CHECK(seer.known[0].garb == doctest::Approx(won));
    simulation.index_cells();
    CHECK(skinner.regarded == doctest::Approx(skilled + won));  // as it is held, by the one who knows it
    simulation.deed_seen(skinner, 0.0, nullptr, LieDeed);  // seen fleeing a fight in it
    CHECK(seer.known[0].regard == doctest::Approx(skilled - LIE_DISREGARD * won));
    CHECK(seer.known[0].liar);
    simulation.deed_seen(skinner, PRESTIGE_GARB, nullptr, GarbDeed);
    CHECK(seer.known[0].regard == doctest::Approx(skilled - LIE_DISREGARD * won));  // a liar's garb wins nothing

    seer.mind[Dominance] = 7.0;
    seer.mind[Moodiness] = 0.0;
    skinner.mind[Dominance] = skinner.mind[Moodiness] = 0.0;
    simulation.index_cells();  // envy goes by rank within its kind: the moodier or more dominant of the two
    CHECK(simulation.envy_of(seer) == doctest::Approx(1.0));
    CHECK(simulation.envy_of(skinner) == 0);
    Simulation::Sensed sensed = simulation.sense(seer);
    CHECK(sensed.situation.envy == doctest::Approx(Simulation::possessions(skinner)));  // a hide and an axe it lacks
    Simulation::Situation calm = sensed.situation;
    calm.envy = 0.0;
    CHECK(simulation.comfort(seer, calm) - simulation.comfort(seer, sensed.situation) == doctest::Approx(ENVY_UNEASE * sensed.situation.envy));
    seer.mind[Dominance] = 0.0;
    skinner.mind[Dominance] = 7.0;
    simulation.index_cells();
    CHECK(simulation.envy_of(seer) == 0);
    CHECK(simulation.envy_of(skinner) == doctest::Approx(1.0));
}

TEST_CASE("a plant's fruit is picked unhurt while it has any, and grows back one a morning until full") {
    Simulation simulation(30, 40, 0, 1);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {{"size", 7}}), 10, 20);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 11, 20);
    simulation.index_cells();
    const int full = Simulation::fruit_capacity(plant);
    CHECK(full == static_cast<int>(plant.max_health / PLANT_BITE));
    const double health = plant.health;
    for (int bite = 0; bite < full; ++bite) {
        grazer.hunger = 90;
        simulation.browse(grazer, plant);
        CHECK(grazer.last_action == "browsed");
    }
    CHECK(plant.health == health);  // unhurt
    CHECK(Simulation::fruit_left(plant) == 0);
    simulation.browse(grazer, plant);
    CHECK(grazer.last_action == "sought plants");  // none left to pick
    int mornings = 0;
    for (int turn = 0; turn < 2 * DAY_LENGTH; ++turn) {
        simulation.advance();
        if (!plant.alive()) break;
        mornings = Simulation::fruit_left(plant);
    }
    if (plant.alive() && plant.last_action == "photosynthesized") CHECK(mornings >= 1);
    CHECK(Simulation::fruit_left(plant) <= 2);  // one a morning
}

TEST_CASE("each species esteems its own culture seen among its kind, twice from family or a predator's pack") {
    Simulation simulation(30, 40, 0, 1);
    Bitzkey& sower = simulation.add_agent(encode_dna(Species::Grazer), 10, 20);
    Bitzkey& seer = simulation.add_agent(encode_dna(Species::Grazer), 11, 20);
    Bitzkey& sibling = simulation.add_agent(encode_dna(Species::Grazer), 12, 20);
    sower.mother = sibling.mother = 999;
    simulation.index_cells();
    simulation.culture_seen(seer, sower, SowingCulture);
    CHECK(simulation.regard_for(seer, sower) == doctest::Approx(CULTURE_REGARD));  // a first deed sets it
    simulation.culture_seen(seer, sower, CraftCulture);  // not a grazer's
    CHECK(simulation.regard_for(seer, sower) == doctest::Approx(CULTURE_REGARD));
    simulation.culture_seen(sibling, sower, SowingCulture);
    CHECK(simulation.regard_for(sibling, sower) == doctest::Approx(2 * CULTURE_REGARD));  // family, twice
    CHECK(Simulation::family(sower, sibling));
    CHECK(!Simulation::family(sower, seer));
}

TEST_CASE("a hunter senses its pack beside its prey, and striking alongside one gladdens it") {
    Simulation simulation(30, 40, 0, 1);
    const Dna hunter_dna = encode_dna(Species::Predator, {{"empathy", 7}, {"patience", 7}});
    Bitzkey& hunter = simulation.add_agent(hunter_dna, 10, 20);
    Bitzkey& prey = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 11, 20);
    simulation.index_cells();
    REQUIRE(simulation.sense(hunter).situation.prey == &prey);
    CHECK(simulation.sense(hunter).senses[SensePreyFlanked] == 0);
    hunter.reward = 0;
    simulation.attack(hunter, prey, "hunting");
    const double alone = hunter.reward;
    Bitzkey& mate = simulation.add_agent(hunter_dna, 12, 20);  // the pack-mate on the far side
    simulation.index_cells();
    REQUIRE(simulation.herd_mate(hunter, mate));
    CHECK(simulation.sense(hunter).senses[SensePreyFlanked] == doctest::Approx(0.5));
    prey.health = prey.max_health;
    hunter.reward = 0;
    simulation.attack(hunter, prey, "hunting");
    CHECK(hunter.reward - alone == doctest::Approx(JOINED_HUNT_JOY * (0.5 + hunter.herd_instinct())).epsilon(0.05));

    Bitzkey& rival = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}}), 15, 25);  // a rival, in a fight with it
    Bitzkey& flanker = simulation.add_agent(hunter_dna, 16, 25);
    hunter.x = 14;
    hunter.y = 25;
    simulation.die(prey, "killed");  // no prey left: only the rival
    simulation.index_cells();
    simulation.begin_fight({hunter.identifier, rival.identifier, WeaponPossession, false});
    const Simulation::Sensed sensed = simulation.sense(hunter);
    REQUIRE(sensed.situation.prey == nullptr);
    REQUIRE(sensed.situation.quarry == nullptr);
    REQUIRE(simulation.herd_mate(hunter, flanker));
    CHECK(sensed.senses[SensePreyFlanked] == doctest::Approx(0.5));  // its pack beside its opponent
}

TEST_CASE("a child is held at half how its parents are held, regard and reputation, until judged by its own deeds") {
    Simulation simulation(30, 40, 0, 1);
    const Dna dna = encode_dna(Species::Grazer);
    Bitzkey& seer = simulation.add_agent(dna, 5, 20);
    Bitzkey& mother = simulation.add_agent(dna, 6, 20);
    Bitzkey& father = simulation.add_agent(dna, 7, 20);
    Bitzkey& child = simulation.add_agent(dna, 8, 20);
    Bitzkey& stranger = simulation.add_agent(dna, 9, 20);
    child.mother = mother.identifier;
    child.father = father.identifier;
    simulation.index_cells();
    seer.known = {Acquaintance{mother.identifier, 0.8, 0, 0.2, 0.6}, Acquaintance{father.identifier, 0.4, 0, 0.0, 0.2}};
    CHECK(simulation.regard_for(seer, child) == doctest::Approx(INHERITED_REGARD * 0.6));  // half the mean of the two
    CHECK(simulation.skill_held(seer, child) == doctest::Approx(INHERITED_REGARD * 0.4));
    CHECK(simulation.regard_for(seer, stranger) == 0);
    simulation.note_deed(seer, child, 1.0, 1.0, PlainDeed);  // its own deed, from where its parents left it
    const double start = INHERITED_REGARD * 0.6;
    CHECK(simulation.regard_for(seer, child) == doctest::Approx(start + REGARD_LEARNING * (1.0 - start)));
}

TEST_CASE("lessons of restraint: a kill where prey are few, the last bite in sight, a sown seed come up, a famine seen, and a sense of plenty") {
    Simulation simulation(30, 40, 0, 1);
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"sight", 0}}), 10, 20);
    Bitzkey& victim = simulation.add_agent(encode_dna(Species::Grazer), 11, 20);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Grazer), 12, 20);
    simulation.index_cells();
    hunter.reward = 0;
    simulation.die(victim, "killed", &hunter, "hunting");  // one other left of four
    CHECK(hunter.reward == doctest::Approx(-HUNTER_RESTRAINT * 0.75));
    hunter.reward = 0;
    simulation.die(other, "killed", &hunter, "hunting");  // none left
    CHECK(hunter.reward == doctest::Approx(-HUNTER_RESTRAINT));

    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 20, 20);
    simulation.index_cells();
    grazer.reward = 0;
    simulation.last_bite(grazer);
    CHECK(grazer.reward == doctest::Approx(simulation.food_in_sight(grazer) ? 0.0 : -LAST_BITE));

    simulation.survey(grazer);
    CHECK(grazer.plenty_known == doctest::Approx(grazer.plenty));  // its first reading is its memory
    CHECK(simulation.sense(grazer).senses[SenseFoodPlenty] == doctest::Approx(grazer.plenty > 0 ? 0.5 : 0.5));
    grazer.plenty_known = 2 * grazer.plenty + 2;  // it remembers more than it finds
    const double before = grazer.plenty_known;
    const Simulation::Sensed sensed = simulation.sense(grazer);
    CHECK(sensed.senses[SenseFoodPlenty] < 0.5);
    CHECK(grazer.plenty_known < before);  // the memory follows the food

    grazer.carried_seed = 1;
    simulation.plant_seed(grazer);
    REQUIRE(simulation.seeds().size() == 1);
    CHECK(simulation.seeds()[0].sower == grazer.identifier);
}

TEST_CASE("cooked food is a growing delight, raw a letdown once it is known, cooking a pleasure, and cooking smelt afar") {
    Simulation simulation(30, 40, 0, 1);
    Bitzkey& eater = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}, {"sight", 0}}), 5, 20);
    simulation.index_cells();
    eater.hunger = 90;
    eater.reward = 0;
    const double tasty = TASTE_JOY * eater.feeling(Appetite);
    simulation.taste(eater, false);  // raw, knowing nothing better: only untasty
    CHECK(eater.reward == doctest::Approx(-tasty));
    eater.cooked_meat = 1;
    simulation.eat_carried(eater);  // a cooked portion eaten tastes
    CHECK(eater.cooked_known == doctest::Approx(COOKED_TASTE));
    eater.reward = 0;
    simulation.taste(eater, true);
    CHECK(eater.reward == doctest::Approx(tasty + COOKED_JOY * (0.5 + 2 * COOKED_TASTE)));  // tasty, and growing with the taste
    eater.reward = 0;
    simulation.taste(eater, false);
    CHECK(eater.reward == doctest::Approx(-tasty - RAW_DISTASTE * 2 * COOKED_TASTE));  // raw, untasty and now a letdown

    simulation.add_to_pile(6, 20, true);  // raw meat and cooked meat beside it: the cooked first
    simulation.add_to_pile(6, 20, CookedMeatPile);
    simulation.index_cells();
    Simulation::Situation s = simulation.sense(eater).situation;
    REQUIRE(s.eat_meat);
    simulation.eat_pile(eater, s);
    CHECK(simulation.pile_at(6, 20, CookedMeatPile) == 0);
    CHECK(simulation.pile_at(6, 20, MeatPile) == 1);
    CHECK(simulation.sense(eater).situation.cooking_smell == 0);

    const int sight = eater.sight;
    simulation.add_to_pile(5 + sight + 2, 20, CookedMeatPile);  // beyond sight, within smell
    simulation.index_cells();
    s = simulation.sense(eater).situation;
    CHECK(s.cooking_smell > 0);
    CHECK(s.cooking_smell < 1);
    REQUIRE(s.eat_meat);
    CHECK(s.eat_meat->x == 6);  // the raw in sight before cooked only smelt

    eater.carried_meat = 1;
    eater.reward = 0;
    simulation.cook(eater, Cell{5, 21});
    CHECK(eater.reward == doctest::Approx(COOK_JOY * (0.5 + 3 * COOKED_TASTE)));  // three cooked portions tasted
    CHECK(eater.cooked_meat == 1);
}

TEST_CASE("a grazer eating marrow edges toward meat until it gives in and turns omnivore, in its genes too") {
    Simulation simulation(10, 40, 0, 1);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}, {"carrion", 7}}), 2, 20);
    simulation.index_cells();
    REQUIRE(grazer.species == Species::Grazer);
    grazer.carried_stone = 1;
    const int meals = static_cast<int>(std::lround(1.0 / MARROW_LEAN));
    for (int meal = 1; meal < meals; ++meal) {
        grazer.carried_bone = 1;
        simulation.eat_marrow(grazer);
    }
    CHECK(grazer.species == Species::Grazer);
    CHECK(grazer.meat_lean == doctest::Approx((meals - 1) * MARROW_LEAN));
    grazer.carried_bone = 1;
    simulation.eat_marrow(grazer);
    CHECK(grazer.species == Species::Omnivore);
    CHECK(static_cast<Species>(decode_body(grazer.dna)[SpeciesTrait]) == Species::Omnivore);  // its young will be too
    CHECK(grazer.meat_lean == 0);
    grazer.carried_bone = 1;
    simulation.eat_marrow(grazer);
    CHECK(grazer.meat_lean == 0);  // only grazers lean
}

TEST_CASE("bone crushed with a stone, club or stone axe gives a scavenger marrow, or fertilizes worked land") {
    Simulation simulation(10, 40, 0, 1);
    int temperate = -1;
    for (int y = 0; y < 40; ++y) {
        if (zone_temperature(y, 40) == Medium) temperate = y;
    }
    REQUIRE(temperate >= 0);
    Bitzkey& scavenger = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}, {"carrion", 7}}), 2, temperate);
    Bitzkey& farmer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}, {"carrion", 0}}), 6, temperate);
    simulation.index_cells();
    REQUIRE(scavenger.scavenger() > 0);
    REQUIRE(farmer.scavenger() == 0);
    scavenger.carried_bone = 1;
    CHECK_FALSE(simulation.can_crush(scavenger));  // nothing to crush it with
    scavenger.carried_stone = 1;
    CHECK(simulation.can_crush(scavenger));
    scavenger.hunger = 90;
    simulation.eat_marrow(scavenger);
    CHECK(scavenger.carried_bone == 0);
    CHECK(scavenger.carried_stone == 1);  // the stone kept
    CHECK(scavenger.hunger < 90);
    CHECK(scavenger.last_action == "ate marrow");
    simulation.add_to_pile(2, temperate, BonePile, 1);  // or a bone from the pile it stands on
    CHECK(simulation.can_crush(scavenger));
    simulation.eat_marrow(scavenger);
    CHECK(simulation.pile_at(2, temperate, BonePile) == 0);
    const double fed = scavenger.hunger;
    simulation.eat_marrow(scavenger);  // as when another took the last bone first this turn
    CHECK(scavenger.last_action == "found no bone");
    CHECK(scavenger.hunger == fed);
    CHECK(simulation.pile_at(2, temperate, BonePile) == 0);

    farmer.weapon = Club;
    simulation.dig(farmer);
    REQUIRE(simulation.arable_at(6, temperate));
    farmer.carried_bone = 1;
    farmer.reward = 0;
    simulation.fertilize(farmer);
    CHECK(simulation.fertilized_at(6, temperate));
    CHECK(farmer.carried_bone == 0);
    CHECK(farmer.reward == doctest::Approx(FERTILIZING_JOY * (0.5 + farmer.feeling(Curiosity))));
    farmer.carried_seed = 1;
    simulation.plant_seed(farmer);  // fed with bone
    simulation.dig(scavenger);
    scavenger.carried_seed = 1;
    simulation.plant_seed(scavenger);  // not
    const auto sown = [&](int x) {
        return std::count_if(simulation.seeds().begin(), simulation.seeds().end(), [&](const auto& seed) { return seed.x == x && seed.y == temperate; });
    };
    REQUIRE(sown(6) == 1);
    REQUIRE(sown(2) == 1);
    scavenger.health = farmer.health = 0;  // out of the way
    simulation.index_cells();
    for (int turn = 0; turn <= PLANT_GESTATION / 2; ++turn) simulation.take_turn();
    CHECK(sown(6) == 0);  // sprouted in half the time
    CHECK_FALSE(simulation.fertilized_at(6, temperate));  // the bone spent on it
    CHECK(sown(2) == 1);
}

TEST_CASE("bone rots like wood") {
    Simulation simulation(10, 10, 0, 1);
    simulation.add_to_pile(5, 5, BonePile, 2);
    simulation.index_cells();
    simulation.take_turn();
    CHECK(simulation.pile_at(5, 5, BonePile) == 2);  // not rotted yet
    const double wood_lasts = WOOD_LASTS;
    WOOD_LASTS = 0;
    simulation.index_cells();
    simulation.take_turn();
    WOOD_LASTS = wood_lasts;
    CHECK(simulation.pile_at(5, 5, BonePile) == 0);
}

TEST_CASE("stones fall where the Python version's do") {
    Simulation simulation(30, 30, 0, 1);
    int stones = 0;
    for (int y = 0; y < 30; ++y) {
        for (int x = 0; x < 30; ++x) stones += simulation.pile_at(x, y, StonePile);
    }
    CHECK(stones == 9);
    for (const auto& [x, y] : {std::pair{0, 17}, {2, 14}, {5, 24}, {9, 22}, {11, 0}, {20, 1}, {21, 27}, {23, 12}, {26, 26}}) CHECK(simulation.pile_at(x, y, StonePile) == 1);
}

TEST_CASE("gear doubles a blow and armour, and bone and wood break after three uses") {
    Bitzkey hitter(1, encode_dna(Species::Predator, {}), 0, 0), target(2, encode_dna(Species::Grazer, {{"armour", 0}}), 1, 0);
    const double plain = Simulation::damage(hitter, target);
    hitter.carried_stone = 1;
    CHECK(Simulation::damage(hitter, target) == doctest::Approx(1.5 * plain));
    hitter.weapon = StoneAxe;
    CHECK(Simulation::damage(hitter, target) == doctest::Approx(2 * plain));
    hitter.weapon = NoWeapon;
    hitter.carried_stone = 0;
    target.armour = WoodArmour;
    CHECK(Simulation::damage(hitter, target) < plain);

    hitter.weapon = Club;
    for (int use = 0; use < GEAR_USES - 1; ++use) Simulation::wear_weapon(hitter);
    CHECK(hitter.weapon == Club);
    Simulation::wear_weapon(hitter);
    CHECK(hitter.weapon == NoWeapon);
    hitter.weapon = StoneAxe;
    for (int use = 0; use < 10; ++use) Simulation::wear_weapon(hitter);
    CHECK(hitter.weapon == StoneAxe);
    for (int use = 0; use < GEAR_USES; ++use) Simulation::wear_armour(target);
    CHECK(target.armour == NoArmour);
}

TEST_CASE("an axe's cut fells a plant for its wood, and digging finds a stone") {
    Bitzkey digger(1, encode_dna(Species::Predator, {}), 0, 0);
    digger.weapon = Club;
    Simulation simulation = world();
    const double chance = DIG_CHANCE;
    DIG_CHANCE = 1;
    simulation.dig(digger);
    DIG_CHANCE = chance;
    CHECK(digger.carried_stone == 1);
    CHECK(digger.weapon_uses == 1);
}

TEST_CASE("two stones strike a fire and are kept; a club and a wood rubbed together light one, the wood spent") {
    Simulation simulation = world();
    Bitzkey& striker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    simulation.index_cells();
    const auto can_light = [&] {
        const std::vector<int> options = simulation.sense(striker).options;
        return std::find(options.begin(), options.end(), static_cast<int>(LightFire)) != options.end();
    };
    striker.carried_stone = 1;
    CHECK_FALSE(can_light());
    striker.carried_stone = FIRE_STONES;
    striker.weapon = Club;
    CHECK(can_light());
    simulation.light_fire(striker);
    CHECK(simulation.fire_at(5, 5) == simulation.turn() + FIRE_TURNS);
    CHECK(striker.carried_stone == FIRE_STONES);  // kept
    CHECK(striker.weapon == Club);  // kept too: the stones struck it
}

TEST_CASE("a fire lasts a day, fed for longer, and cooks food that never spoils") {
    Simulation simulation = world();
    Bitzkey& lighter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    lighter.weapon = Club;
    ++lighter.carried_wood;  // the second stick, rubbed against its club
    simulation.light_fire(lighter);
    CHECK(lighter.weapon == Club);  // kept, the wood spent
    CHECK(simulation.fire_at(5, 5) == simulation.turn() + FIRE_TURNS);
    lighter.carried_wood = 1;
    simulation.feed_fire(lighter, Cell{5, 5});
    CHECK(lighter.carried_wood == 0);
    CHECK(simulation.fire_at(5, 5) == simulation.turn() + 2 * FIRE_TURNS);
    lighter.carried_meat = 1;
    simulation.cook(lighter, Cell{5, 5});
    CHECK(lighter.carried_meat == 0);
    CHECK(lighter.cooked_meat == 1);
    CHECK(simulation.warmed_by_fire(lighter, lighter.climate.temperature + 1));
    CHECK_FALSE(simulation.warmed_by_fire(lighter, lighter.climate.temperature));
}

TEST_CASE("beside a fire, an animal cooks food at hand without carrying it there") {
    Simulation simulation = world();
    Bitzkey& cook = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    cook.weapon = Club;
    ++cook.carried_wood;  // the second stick, rubbed against its club
    simulation.light_fire(cook);
    simulation.add_to_pile(6, 5, false, 2);
    simulation.index_cells();
    Simulation::Sensed sensed = simulation.sense(cook);
    REQUIRE(simulation.food_to_cook(cook, sensed.situation) == Simulation::HandFood::FruitPile);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), Cook) != sensed.options.end());
    simulation.cook(cook, sensed.situation);
    CHECK(simulation.fruit_pile_at(6, 5) == 1);
    CHECK(cook.carried_fruit == 0);
    CHECK(cook.cooked_fruit == 1);
}

TEST_CASE("food gone between choosing and acting is never taken below nothing") {
    Simulation simulation = world();
    Bitzkey& eater = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    simulation.eat_carried(eater);
    simulation.cook(eater, Cell{5, 5});
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.pass_good(eater, other, MeatGood);
    CHECK(eater.carried_meat == 0);
    CHECK(eater.carried_fruit == 0);
    CHECK(eater.cooked_meat == 0);
    CHECK(other.carried_meat == 0);
}

TEST_CASE("a fire of its own or its herd's comforts whoever sees it, as a stranger's does not") {
    Simulation simulation = world();
    Bitzkey& lighter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 20, 20);
    lighter.weapon = Club;
    ++lighter.carried_wood;  // the second stick, rubbed against its club
    simulation.light_fire(lighter);
    Simulation::Situation without, seen;
    seen.fire = Cell{5, 5};
    CHECK(simulation.comfort(lighter, seen) - simulation.comfort(lighter, without) == doctest::Approx(FIRE_COMFORT));
    CHECK(simulation.comfort(stranger, seen) == doctest::Approx(simulation.comfort(stranger, without)));
}

TEST_CASE("a call that keeps to its caller's habits pleases; one that breaks them, or the same call everywhere, does not") {
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    Senses one{}, other{};
    one.fill(1.0);  // two situations as unlike as can be
    const auto say = [&](int call, const Senses& senses) {
        caller.call = FirstCall + call;
        caller.sounds = {-1, -1};
        Simulation::keep_habit(caller, senses);
        return caller.habit_pull;
    };
    for (int time = 0; time < 3; ++time) {
        say(0, one);
        say(1, other);
    }
    CHECK(say(0, one) > 0.1);    // its call for the like situation
    CHECK(say(1, one) < -0.05);  // the other's call, there
    CHECK(caller.habits.size() == 8);
    Bitzkey& parrot = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 6, 5);
    for (int time = 0; time < 6; ++time) {
        parrot.call = FirstCall + 2;
        Simulation::keep_habit(parrot, time % 2 ? one : other);
    }
    CHECK(parrot.habit_pull == doctest::Approx(0.0));  // one call for everything tells nothing: no pleasure in it
    caller.call = Silent;
    Simulation::keep_habit(caller, one);
    CHECK(caller.habit_pull == 0.0);  // silence is no habit
    CHECK(caller.habits.size() == 8);
}

TEST_CASE("a call tires its caller: each sound costs CALL_FATIGUE stamina, as an action's tiredness is counted, and CALL_COST hunger") {
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    const double fatigue_was = CALL_FATIGUE, cost_was = CALL_COST;
    CALL_FATIGUE = 5.0;
    CALL_COST = 0.0;
    caller.stamina = 50.0;
    caller.hunger = 10.0;
    caller.call = FirstCall + 1;
    caller.sounds = {2, -1};  // two sounds
    caller.call_turn = simulation.turn();
    Simulation::Situation nothing;
    simulation.act(caller, Rest, nothing);
    CHECK(caller.stamina == doctest::Approx(std::min(FULL_STAMINA, 50.0 - fatigue(caller, 10.0) + rest_recovery())));
    CHECK(caller.hunger == doctest::Approx(10.0).epsilon(0.05));  // no hunger for it, by default now
    CALL_FATIGUE = fatigue_was;
    CALL_COST = cost_was;
}
TEST_CASE("tiredness is felt: FATIGUE_UNEASE x the cube of the stamina spent, the resilient minding it least") {
    struct Keep { double was = FATIGUE_UNEASE; ~Keep() { FATIGUE_UNEASE = was; } } keep;
    FATIGUE_UNEASE = 1.0;
    Simulation simulation = world();
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    animal.hunger = 0.0;
    animal.stamina = FULL_STAMINA;
    const double fresh = simulation.wellbeing(animal);
    animal.stamina = FULL_STAMINA / 2;
    const double half = simulation.wellbeing(animal);
    animal.stamina = 0.0;
    const double spent = simulation.wellbeing(animal);
    const double mind = 1.5 - animal.feeling(Resilience);
    CHECK(fresh - half == doctest::Approx(mind * 0.125));
    CHECK(fresh - spent == doctest::Approx(mind));
    FATIGUE_UNEASE = 0.0;
    CHECK(simulation.wellbeing(animal) == doctest::Approx(fresh));
}
TEST_CASE("each call teaches silence what keeping quiet would have brought: without the call's cost or its habit pleasure") {
    struct KeepCost { double was = CALL_COST; ~KeepCost() { CALL_COST = was; } } keep_cost;  // as it was before 3.214, so the cost shows
    CALL_COST = 0.3;
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    caller.last_call = Silent;
    CHECK_FALSE(Simulation::silence_target(caller, 3.0));  // silence teaches itself
    caller.last_call = FirstCall + 1;
    caller.last_sounds = {3, -1};  // two sounds
    caller.habit_pull = 0.2;
    const double cost = (0.5 + caller.feeling(Appetite)) * CALL_COST * 2 / 100 + CALL_EFFORT;  // its hunger and its effort
    caller.call_whole = 3.0;  // the whole turn, as its call would learn it
    CALL_BASELINE = 0.0;
    CHECK(*Simulation::silence_target(caller, 3.0) == doctest::Approx(3.0 - CALL_HABIT * 0.2 + cost));
    CALL_BASELINE = 1.0;
    CHECK(*Simulation::silence_target(caller, 3.0) == doctest::Approx(0.0));  // silence's own part is nothing
    SILENCE_LESSON = 0.0;
    CHECK_FALSE(Simulation::silence_target(caller, 3.0));
    SILENCE_LESSON = 1.0;
}

TEST_CASE("by the call baseline a call learns only its own part: its pleasures and habit, less its cost; a copier takes the caller's") {
    struct KeepCost { double was = CALL_COST; ~KeepCost() { CALL_COST = was; } } keep_cost;  // as it was before 3.214, so the cost shows
    struct KeepEffort { double was = CALL_EFFORT; ~KeepEffort() { CALL_EFFORT = was; } } keep_effort;
    CALL_COST = 0.3;
    CALL_EFFORT = 0.0;
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    caller.last_call = AlertCall;
    const double alert_cost = (0.5 + caller.feeling(Appetite)) * CALL_COST / 100;
    CHECK(Simulation::call_cost(caller) == doctest::Approx(alert_cost));  // the alert is one sound
    caller.last_call = FirstCall + 2;
    caller.last_sounds = {1, 4};  // three sounds
    CHECK(Simulation::call_cost(caller) == doctest::Approx(3 * alert_cost));
    CALL_EFFORT = 0.2;  // the effort, once a call however long
    CHECK(Simulation::call_cost(caller) == doctest::Approx(3 * alert_cost + 0.2));
    CALL_EFFORT = 0.0;
    caller.last_call = Silent;
    CHECK(Simulation::call_cost(caller) == 0.0);
    Bitzkey& learner = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 6, 5);
    caller.call_part = 0.4;
    learner.call_part = -0.1;
    CALL_BASELINE = 1.0;
    CHECK(Simulation::copied_call_target(learner, caller, -0.1) == doctest::Approx(0.4));  // as the caller valued it
    CALL_BASELINE = 0.0;
    CHECK(Simulation::copied_call_target(learner, caller, 30.0) == doctest::Approx(30.0));  // the learner's own turn, as before
    CALL_BASELINE = 1.0;
}

TEST_CASE("calls are chosen at their own temperature") {
    Values values{};
    values[call_output(Silent)] = 0.0;
    values[call_output(FirstCall)] = 0.2;
    const std::array<int, 2> options{call_output(Silent), call_output(FirstCall)};
    const auto loose = choice_odds(values, options, 0.5), tight = choice_odds(values, options, 0.1);
    CHECK(loose[1].second == doctest::Approx(1 / (1 + std::exp(-0.4))));
    CHECK(tight[1].second == doctest::Approx(1 / (1 + std::exp(-2.0))));
    CHECK(choice_odds(values, options)[1].second == doctest::Approx(choice_odds(values, options, TEMPERATURE)[1].second));
}

TEST_CASE("echo makes the sound heard before a surprise readier, keeping the odds of silence and of calling") {
    struct Keep { double echo = ECHO, temperature = CALL_TEMPERATURE; ~Keep() { ECHO = echo; CALL_TEMPERATURE = temperature; } } keep;
    ECHO = 1.0;
    CALL_TEMPERATURE = 0.5;
    std::vector<std::pair<int, double>> odds = {{call_output(Silent), 0.4}, {call_output(AlertCall), 0.1}};
    for (int call = FirstCall; call < CALL_OPTIONS; ++call) odds.emplace_back(call_output(call), 0.1);
    echo_odds(odds, call_output(FirstCall + 2), call_output(FirstCall), call_output(CALL_OPTIONS - 1));
    double sounds = 0.0;
    for (const auto& [output, chance] : odds) if (output >= call_output(FirstCall)) sounds += chance;
    CHECK(odds[0].second == doctest::Approx(0.4));  // silence and the alert as they were
    CHECK(odds[1].second == doctest::Approx(0.1));
    CHECK(sounds == doctest::Approx(0.5));  // calling as likely as before
    const double favoured = odds[static_cast<std::size_t>(2 + 2)].second, other = odds[2].second;
    CHECK(favoured / other == doctest::Approx(std::exp(1.0 / 0.5)));  // as if valued ECHO higher
    // In a world: animals that heard a call before a surprise keep it against the thing that surprised them.
    struct KeepNaming { double was = NAMING; ~KeepNaming() { NAMING = was; } } keep_naming;
    NAMING = 1.0;
    Simulation simulation = world(20);
    for (int index = 0; index < 12; ++index) simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 7}, {"sight", 7}}), 4 + index % 4, 4 + index / 4);
    simulation.add_agent(encode_dna(Species::Predator), 10, 10);
    bool kept = false;
    for (int turn = 0; turn < 40 && !kept; ++turn) {
        simulation.take_turn();
        for (const Bitzkey* agent : simulation.living())
            for (const auto& thing : agent->echo_of)
                if (thing[0] > 0) {
                    kept = true;
                    CHECK(thing[0] <= CALL_COUNT);
                }
    }
    CHECK(kept);
}

TEST_CASE("intent: a hearer's deeds are read as its caller's wishes name them, and callers come to want things of their hearers") {
    Simulation simulation = world(20);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 13, 10);
    hearer.last_choice = GoWest;  // toward the caller, to the west of it: nearer, and so come as one who would breed
    CHECK(simulation.deeds_of(hearer, caller) == ((1U << WishNear) | (1U << WishBreed)));
    hearer.cooldown = 5;  // not ready itself: coming nearer is only coming nearer (see BREED_WISH_READY)
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishNear));
    BREED_WISH_READY = 0.0;
    CHECK(simulation.deeds_of(hearer, caller) == ((1U << WishNear) | (1U << WishBreed)));
    BREED_WISH_READY = 1.0;
    hearer.cooldown = 0;
    hearer.last_choice = WalkEast;
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishAway));
    hearer.last_choice = GoNorth;  // neither nearer nor further
    CHECK(simulation.deeds_of(hearer, caller) == 0U);
    hearer.last_choice = Flee;
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishFlee));
    hearer.last_choice = Browse;
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishEat));
    hearer.last_choice = Offer;
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishTrade));
    hearer.acted_on = caller.identifier;  // offered to the caller itself: fed it
    CHECK(simulation.deeds_of(hearer, caller) == ((1U << WishTrade) | (1U << WishFeed)));
    hearer.last_choice = Breed;  // bred with the caller
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishBreed));
    hearer.last_choice = Hunt;  // hunted, the caller having pointed at prey: what it pointed at
    hearer.acted_on = caller.identifier + 100;
    caller.held_point = OutsidePrey;
    CHECK(simulation.deeds_of(hearer, caller) == ((1U << WishFight) | (1U << WishAttackThat)));
    caller.held_point = -1;  // pointing at nothing: a fight, not what it pointed at
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishFight));
    hearer.last_choice = Defend;  // struck at one beside the caller
    CHECK(simulation.deeds_of(hearer, caller) == ((1U << WishFight) | (1U << WishDefend)));
    hearer.x = 18;  // too far off to be defending it
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishFight));
    hearer.last_choice = Construct;
    CHECK(simulation.deeds_of(hearer, caller) == (1U << WishBuild));
    hearer.x = 13;
    hearer.acted_on = -1;
    CHECK(OUTPUTS[WISH] == "wish_near");
    CHECK(OUTPUTS[WISH + WISHES - 1] == "wish_build");
    // In a world: callers hold an intent, and their hearers' deeds are tallied against it.
    struct Keep { double intent = INTENT, wishes = WISH_LEARNING; ~Keep() { INTENT = intent; WISH_LEARNING = wishes; } } keep;
    INTENT = 1.0;
    WISH_LEARNING = 1.0;
    Simulation herd = world(20);
    for (int index = 0; index < 12; ++index) herd.add_agent(encode_dna(Species::Grazer, {{"intellect", 7}, {"sight", 7}}), 4 + index % 4, 4 + index / 4);
    herd.add_agent(encode_dna(Species::Predator), 10, 10);
    herd.gather_intent(true);
    bool intended = false;
    for (int turn = 0; turn < 60; ++turn) {
        herd.take_turn();
        for (const Bitzkey* agent : herd.living()) {
            CHECK(agent->intent < WISHES);
            if (agent->intent >= 0) {
                intended = true;
                CHECK(agent->call >= FirstCall);
            }
        }
    }
    CHECK(intended);
    const Simulation::IntentTally& tally = herd.intent_tally()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(tally.hearers > 0);
    CHECK(tally.met <= tally.hearers);
    const Simulation::IntentWindow& window = herd.intent_window()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(window.heard.hearers == tally.hearers);  // the window opened as the world began
    CHECK(window.unheard.hearers + window.other.hearers > 0);  // and bystanders were found beside the hearers
    CHECK(window.unheard.met <= window.unheard.hearers);
    long long by_sound = 0;  // every hearer counted under its caller's first sound
    for (const auto& tally : window.heard_by_sound) by_sound += tally.hearers;
    CHECK(by_sound == window.heard.hearers);
    long long by_band = 0;  // and under how far it stood
    for (const auto& tally : window.heard_by_band) by_band += tally.hearers;
    CHECK(by_band == window.heard.hearers);
    long long by_hunter = 0, other_by_hunter = 0;  // and under whether it saw a hunter, hearers and bystanders alike
    for (const auto& bands : window.heard_by_hunter) for (const auto& tally : bands) by_hunter += tally.hearers;
    for (const auto& bands : window.other_by_hunter) for (const auto& tally : bands) other_by_hunter += tally.hearers;
    CHECK(by_hunter == window.heard.hearers);
    CHECK(other_by_hunter == window.other.hearers);
    CHECK(Simulation::distance_band(1.0) == 0);
    CHECK(Simulation::distance_band(3.0) == 2);
    CHECK(Simulation::distance_band(12.0) == 4);
    herd.gather_intent(false);
    const long long counted = window.heard.hearers;
    for (int turn = 0; turn < 10; ++turn) herd.take_turn();
    CHECK(window.heard.hearers == counted);  // closed, it counts no more
}

TEST_CASE("pointing: a caller points at one outside thing, its hearers read the finger, and how well they understood is tallied") {
    CHECK(OUTPUTS[POINT] == "point_threat");
    CHECK(OUTPUTS[ATTEND - 1] == "point_comfort");
    CHECK(OUTPUTS[ATTEND + AttendYes] == "attend");
    CHECK(OUTPUTS[ATTEND + AttendNo] == "ignore");
    CHECK(OUTPUTS[POINT_ONE] == "point_one");  // and pointing at one animal (see NAMES_SIZE)
    CHECK(OUTPUTS[POINT_SELF] == "point_self");  // and at itself (see DEEDS_SIZE)
    CHECK(OUTPUTS[MESSAGE_UNIT - 1] == "sixth_call_5");  // then a second word's sounds (see CALL_WORDS)
    CHECK(OUTPUTS[VOLUME_OUTPUT - 1] == "unit_concept_word");  // then a message's units (see MESSAGE_UNITS)
    CHECK(OUTPUTS[OWN_CHOICE - 1] == "volume_shout");  // then its volume (see VOLUME)
    CHECK(OUTPUTS[OWN_CHOICE] == "own_choice_1");  // then the self-model (see SELF_FORESIGHT)
    CHECK(OUTPUTS[UNSURE_OUTPUT] == "foresee_surprise");
    CHECK(OUTPUTS[OTHER_CHOICE + 6] == "other_choice_7");
    CHECK(OUTPUTS[FOCUS + FocusThings] == "focus_things");
    CHECK(OUTPUTS[OTHER_FOCUS - 1] == "schema_things");
    CHECK(OUTPUTS[OUTPUT_COUNT - 1] == "let_focus_go");  // then another's focus foreseen (see OTHER_FOCUS_FORESIGHT)
    CHECK(SENSES[SenseAgency] == "agency");
    CHECK(SENSES[SenseGaze - 1] == "fights_won");
    CHECK(SENSES[SenseGazedAt] == "gazed_at");
    CHECK(SENSES[INPUT_SIZE - 1] == "focus_held");
    CHECK(SENSE_READINGS[SenseGazedAt] == SparseReading);
    CHECK(SENSES[SenseTheirHide] == "their_hide");
    CHECK(SENSES[SenseSchema + FOCUS_KINDS - 1] == "schema_things_sensed");
    CHECK(SENSE_READINGS[SenseAgency] == SignedReading);
    CHECK(SENSE_READINGS[SenseUnsure] == CentredReading);
    CHECK(OUTPUT_COUNT == POINT + OUTSIDE_SEEN + ATTEND_OPTIONS + 2 + MAX_SOUNDS * SOUND_CHOICES + UNIT_CHOICES + VOLUME_CHOICES + 7 + 1 + 7 + 3 * FOCUS_KINDS + HOLD_OPTIONS);
    CHECK(SENSES[SensePointed + PointedAny] == "pointed");
    CHECK(SENSES[SensePointed + PointedCloseness] == "pointed_closeness");
    CHECK(SENSES[SensePointed + Attending] == "attending");
    CHECK(SENSES[SensePointed + SeesPointing] == "sees_pointing");
    CHECK(SENSES[SensePointed + Watched] == "watched");
    Simulation lone = world(20);
    Bitzkey& caller = lone.add_agent(encode_dna(Species::Grazer), 10, 10);
    caller.point = 4;
    caller.point_turn = 10;
    caller.prior_point = 2;
    caller.prior_point_turn = 9;
    CHECK(caller.pointed_at(10) == 4);
    CHECK(caller.pointed_at(9) == 2);  // a call before, read though it has called again
    CHECK(caller.pointed_at(8) == -1);
    // Willing to learn from another: by sociability and intellect, 1 for the middling.
    {
        Bitzkey& dull = lone.add_agent(encode_dna(Species::Grazer, {{"sociability", 1}, {"intellect", 1}}), 3, 3);
        Bitzkey& keen = lone.add_agent(encode_dna(Species::Grazer, {{"sociability", 7}, {"intellect", 7}}), 15, 15);
        CHECK(Simulation::willing_to_learn(keen) > Simulation::willing_to_learn(dull));
        CHECK(Simulation::willing_to_learn(dull) >= 0.25);
        CHECK(Simulation::willing_to_learn(keen) <= 2.25);
    }
    struct Keep { double pointing = POINTING, understood = UNDERSTOOD; ~Keep() { POINTING = pointing; UNDERSTOOD = understood; } } keep;
    POINTING = 1.0;
    UNDERSTOOD = 4.0;
    Simulation herd = world(20);
    for (int index = 0; index < 12; ++index) herd.add_agent(encode_dna(Species::Grazer, {{"intellect", 7}, {"sight", 7}}), 4 + index % 4, 4 + index / 4);
    herd.add_agent(encode_dna(Species::Predator), 10, 10);
    bool pointed = false, read = false, attended = false;
    for (int turn = 0; turn < 60; ++turn) {
        herd.take_turn();
        for (const Bitzkey* agent : herd.living()) {
            if (agent->attend_turn >= 0) attended = true;
            if (agent->pointed_turn >= 0 && agent->pointed_turn == herd.turn()) {  // read a finger this turn: having attended before
                CHECK(agent->attend_turn >= 0);
                CHECK(agent->attend_turn >= agent->pointed_turn - 1);
                CHECK(agent->pointed_by >= 0);
            }
            CHECK(agent->point <= PointSelf);
            if (agent->point == PointOne) CHECK(agent->point_one >= 0);
            if (agent->point >= 0) {
                pointed = true;
                CHECK(agent->point_turn <= agent->call_turn);  // only a call points
            }
            if (agent->point_turn == herd.turn() && agent->call_turn == herd.turn()) CHECK(agent->last_call >= FirstCall);  // pointed as it called this turn
            if (agent->pointed_turn >= 0) {
                read = true;
                CHECK(agent->pointed_thing >= 0);
                CHECK(agent->pointed_off <= 1.0);
            }
        }
    }
    CHECK(pointed);
    CHECK(attended);
    CHECK(read);
    const Simulation::PointTally& tally = herd.point_tally()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(tally.calls > 0);
    CHECK(tally.attend_chances > 0);
    CHECK(tally.attended <= tally.attend_chances);
    long long points = 0, judged = 0;
    for (std::size_t thing = 0; thing < tally.points.size(); ++thing) {
        points += tally.points[thing];
        judged += tally.judged[thing];
        CHECK(tally.judged[thing] <= tally.points[thing]);
        CHECK(std::abs(tally.understood[thing]) <= static_cast<double>(tally.judged[thing]));  // each within -1..1
    }
    CHECK(points == tally.calls);
    CHECK(judged > 0);
}

TEST_CASE("a call carries a tag every hearer reads: the caller's colours, alike to its own and as they are, pitch, harshness and urgency") {
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}, {"aggression", 7}}), 5, 5);
    Bitzkey& listener = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    caller.call = FirstCall + 1;
    caller.call_turn = simulation.turn() - 1;
    caller.call_urgency = 0.7;
    caller.hunger = 0.0;
    caller.health = caller.max_health;
    const Senses senses = simulation.sense(listener).senses;
    const CallTag tag = call_tag(caller, listener);
    for (int part = 0; part < VOICE_SENSES; ++part) CHECK(senses[voice_sense(part)] == doctest::Approx(tag[static_cast<std::size_t>(part)]));
    CHECK(tag[VoiceUrgency] == doctest::Approx(0.7));
    CHECK(tag[VoiceHarshness] == doctest::Approx(0.5 * caller.feeling(Aggression)));
    CHECK(tag[VoicePitch] == doctest::Approx(0.25 * decode_voice(caller.dna) / 7.0));  // the largest: low, but for its voice
    CHECK(call_tag(caller, caller)[VoiceRingLikeness] == doctest::Approx(1.0));
    CHECK(tag[VoiceRingRed] == doctest::Approx(color_from_word(body_word(caller.dna)).r / 255.0));
    caller.call_turn = simulation.turn() - 5;  // no call heard: no tag
    const Senses unheard = simulation.sense(listener).senses;
    for (int part = 0; part < VOICE_SENSES; ++part) CHECK(unheard[voice_sense(part)] == 0.0);
}

TEST_CASE("a call may run to three sounds, heard in order, each sound heard as if alone, and learnt whole") {
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 5, 5);
    Bitzkey& listener = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    caller.call = FirstCall + 1;  // "2-5-1"
    caller.sounds = {4, 0};
    caller.call_turn = simulation.turn() - 1;
    CHECK(Simulation::sounds_made(caller) == 3);
    const Senses senses = simulation.sense(listener).senses;
    CHECK(senses[utterance_sense(0, 1)] == 1.0);
    CHECK(senses[utterance_sense(1, 4)] == 1.0);
    CHECK(senses[utterance_sense(2, 0)] == 1.0);
    CHECK(senses[utterance_sense(1, 1)] == 0.0);
    for (const int call : std::array<int, 3>{FirstCall + 1, FirstCall + 4, FirstCall}) CHECK(senses[heard_sense(call, HeardLoudness)] > 0.0);
    CHECK(senses[heard_sense(FirstCall + 2, HeardLoudness)] == 0.0);
    caller.last_call = caller.call;
    caller.last_sounds = caller.sounds;
    CHECK(Simulation::utterance_outputs(caller) == std::array<int, MAX_SOUNDS>{call_output(FirstCall + 1), sound_output(1, 4), sound_output(2, 0)});
    caller.last_sounds = {-1, -1};  // it stopped after one: that stop is learnt, the third place never reached
    CHECK(Simulation::utterance_outputs(caller) == std::array<int, MAX_SOUNDS>{call_output(FirstCall + 1), sound_output(1, -1), -1});
    CALL_LENGTH = 1;  // single sounds only: nothing after the first is learnt
    CHECK(Simulation::utterance_outputs(caller) == std::array<int, MAX_SOUNDS>{call_output(FirstCall + 1), -1, -1});
    CALL_LENGTH = 3;
    PyRandom rng(7);
    const Brain fresh = Brain::random(rng);  // a new brain stops rather than run on, till taught
    CHECK(fresh.output_biases[sound_output(1, -1)] > fresh.output_biases[sound_output(1, 2)]);
}

TEST_CASE("what a friend's craft used since one chose is not spent again: no pack goes below nothing") {
    Simulation simulation = world();
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    simulation.index_cells();
    animal.weapon = Club;
    simulation.light_fire(animal);  // nothing to light it with: no fire
    animal.carried_wood = 0;
    simulation.feed_fire(animal, Cell{5, 5});
    CHECK(animal.carried_wood == 0);
    CHECK(animal.last_action == "had nothing to feed the fire with");
    simulation.construct(animal);
    CHECK(animal.carried_stone == 0);
    CHECK(animal.carried_wood == 0);
    CHECK(animal.last_action == "had nothing to build with");
    animal.weapon = StoneAxe;
    simulation.build_road(animal);
    CHECK(animal.carried_stone == 0);
    CHECK(animal.last_action == "had nothing to build with");
}

TEST_CASE("feeding a fire pays, a friend's fire welcomes, and a fire shared bonds") {
    Simulation simulation = world();
    Bitzkey& lighter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    lighter.weapon = Club;
    lighter.carried_wood = 1;
    ++lighter.carried_wood;  // the second stick, rubbed against its club
    simulation.light_fire(lighter);
    lighter.reward = 0;
    simulation.feed_fire(lighter, Cell{5, 5});
    CHECK(lighter.reward == doctest::Approx(FIRE_FEED_JOY));
    CHECK_FALSE(simulation.fire_friendly(friend_, Cell{5, 5}));  // omnivores live alone: a stranger's fire
    for (int deed = 0; deed < 20; ++deed) simulation.note_deed(friend_, lighter, 1.0);
    CHECK(simulation.fire_friendly(friend_, Cell{5, 5}));  // a friend's welcomes
    const double before = simulation.regard_for(lighter, friend_);
    std::vector<Simulation::Sensed> plans(2);
    plans[0].situation.fire = plans[1].situation.fire = Cell{5, 5};
    simulation.share_hearths({&lighter, &friend_}, plans);
    CHECK(simulation.regard_for(lighter, friend_) > before);
}

TEST_CASE("an option never taken is hoped for as well as the average of those taken, until tried") {
    Simulation simulation = world();
    Bitzkey& animal = simulation.add_agent(encode_dna(Species::Omnivore), 5, 5);
    Values valued{};
    valued[Eat] = 20;
    valued[Rest] = 10;
    valued[FeedFire] = -3;
    const std::vector<int> options = {Eat, Rest, FeedFire};
    Values untouched = valued;
    hope_for_untried(animal, untouched, options);
    CHECK(untouched[FeedFire] == -3);  // nothing tried yet: nothing to hope by
    animal.last_tried[Eat] = animal.last_tried[Rest] = 1;
    hope_for_untried(animal, valued, options);
    CHECK(valued[FeedFire] == doctest::Approx(15));
    CHECK(valued[Eat] == 20);
    animal.last_tried[FeedFire] = 2;  // tried: its brain alone, from now on
    Values again{};
    again[Eat] = 20, again[Rest] = 10, again[FeedFire] = -3;
    hope_for_untried(animal, again, options);
    CHECK(again[FeedFire] == -3);
}

TEST_CASE("defending a herd-mate bonds the defended most, and the defender too") {
    Simulation simulation = world();
    Bitzkey& victim = simulation.add_agent(encode_dna(Species::Grazer), 5, 10);
    Bitzkey& defender = simulation.add_agent(encode_dna(Species::Grazer), 6, 10);
    Bitzkey& attacker = simulation.add_agent(encode_dna(Species::Predator, {{"size", 7}}), 7, 10);
    simulation.index_cells();
    victim.assailant = attacker.identifier;
    simulation.defend(defender, attacker, true);
    const double grateful = simulation.regard_for(victim, defender), bonded = simulation.regard_for(defender, victim);
    CHECK(bonded > 0);
    CHECK(grateful > bonded);
}

TEST_CASE("seven units make a shelter, which doubles a square and keeps wood from rotting") {
    Simulation simulation = world();
    Bitzkey& builder = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}}), 5, 5);
    simulation.index_cells();
    const int open = simulation.room_in(Cell{5, 5});
    builder.carried_stone = 4;
    builder.carried_wood = 3;
    builder.weapon = StoneAxe;
    builder.mind[Curiosity] = 7.0;
    const double thrill = BUILD_THRILL * builder.feeling(Curiosity);
    double last = 0;
    for (int unit = 0; unit < SHELTER_UNITS - 1; ++unit) {
        builder.reward = 0;
        simulation.construct(builder);
        CHECK(builder.reward == doctest::Approx(thrill * (unit + 1) / SHELTER_UNITS));  // each stage thrills more
        CHECK(builder.reward > last);
        last = builder.reward;
    }
    CHECK(simulation.room_in(Cell{5, 5}) == open - (SHELTER_UNITS - 1));
    CHECK_FALSE(simulation.shelter_at(5, 5));
    builder.reward = 0;
    simulation.construct(builder);
    CHECK(builder.reward == doctest::Approx(2 * thrill));  // finishing thrills twice the whole
    CHECK(builder.reward > last);
    CHECK(simulation.shelter_at(5, 5));
    CHECK(builder.load() == 0);
    CHECK(simulation.room_in(Cell{5, 5}) == open + CELL_SPACE);

    simulation.add_to_pile(5, 5, BonePile, 2);  // nor does a shelter let bone or wood rot
    simulation.add_to_pile(5, 5, WoodPile, 2);
    const double wood_lasts = WOOD_LASTS;
    WOOD_LASTS = 0;
    simulation.spoil_piles();  // alone: its builder might otherwise take from the pile
    WOOD_LASTS = wood_lasts;
    CHECK(simulation.pile_at(5, 5, BonePile) == 2);
    CHECK(simulation.pile_at(5, 5, WoodPile) == 2);
}

TEST_CASE("a shelter keeps the weather off, is a comfort to rest in, and one who has rested in it longs to build") {
    Simulation simulation = world();
    Bitzkey& rester = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"temperature", Hot}}), 5, 3);  // out of its temperature
    Bitzkey& outside = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"temperature", Hot}}), 9, 3);
    simulation.index_cells();
    rester.carried_stone = SHELTER_UNITS;
    rester.weapon = StoneAxe;
    for (int unit = 0; unit < SHELTER_UNITS; ++unit) simulation.construct(rester);
    REQUIRE(simulation.shelter_at(5, 3));
    rester.last_choice = Rest;
    Simulation::Sensed in = simulation.sense(rester);
    const Simulation::Sensed out = simulation.sense(outside);
    CHECK(out.situation.exposure > 0);
    CHECK(in.situation.exposure == 0);  // no weather felt inside
    CHECK(in.situation.spared == doctest::Approx(out.situation.exposure));  // but the relief of being spared it
    CHECK(in.situation.inside == 2);
    Simulation::Situation sheltered, bare;
    sheltered.spared = 0.5;
    sheltered.inside = 2;
    CHECK(simulation.comfort(rester, sheltered) - simulation.comfort(rester, bare) == doctest::Approx(0.5 * PROTECTION_JOY + SHELTER_COMFORT));
    simulation.act(rester, Rest, in.situation);
    CHECK(rester.shelter_known == doctest::Approx(1.0 / DAY_LENGTH));  // a turn inside, remembered

    outside.carried_stone = 1;  // one who knows a shelter is thrilled to build, whatever its curiosity
    outside.carried_wood = 1;
    outside.weapon = StoneAxe;
    outside.shelter_known = 1.0;
    outside.reward = 0;
    simulation.construct(outside);
    CHECK(outside.reward == doctest::Approx(BUILD_THRILL * (outside.feeling(Curiosity) + SHELTER_LONGING) / SHELTER_UNITS));
    simulation.construct(outside);
    const int site_turns = SITE_TURNS;
    SITE_TURNS = 0;
    simulation.spoil_piles();  // left unfinished, it falls in, and its stone and wood lie in piles
    SITE_TURNS = site_turns;
    CHECK(simulation.site_at(9, 3) == 0);
    CHECK(simulation.pile_at(9, 3, StonePile) == 1);
    CHECK(simulation.pile_at(9, 3, WoodPile) == 1);
}

TEST_CASE("a road takes three turns with a stone axe, clears its square, joins shelters, and is easy going") {
    Simulation simulation = world();
    Bitzkey& builder = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}}), 3, 5);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {}), 5, 5);
    simulation.index_cells();
    const auto go = [&](Bitzkey& animal, int x, int y) {
        animal.x = x;
        animal.y = y;
        simulation.index_cells();
    };
    builder.weapon = StoneAxe;
    builder.carried_stone = 2 * SHELTER_UNITS;
    for (int unit = 0; unit < SHELTER_UNITS; ++unit) simulation.construct(builder);
    go(builder, 7, 5);
    for (int unit = 0; unit < SHELTER_UNITS; ++unit) simulation.construct(builder);
    REQUIRE(simulation.shelter_at(3, 5));
    REQUIRE(simulation.shelter_at(7, 5));
    builder.mind[Curiosity] = 7.0;
    const double inspiration = ROAD_THRILL * builder.feeling(Curiosity);
    const auto lay = [&](int x) {  // a whole section at x, 5; the reward of its last turn
        go(builder, x, 5);
        for (int turn = 1; turn < ROAD_TURNS; ++turn) {
            builder.reward = 0;
            simulation.build_road(builder);
            CHECK(builder.reward == doctest::Approx(inspiration * turn / ROAD_TURNS));
            CHECK_FALSE(simulation.road_at(x, 5));
        }
        builder.reward = 0;
        const int stone = builder.carried_stone;
        simulation.build_road(builder);
        CHECK(simulation.road_at(x, 5));
        CHECK(builder.carried_stone == stone - ROAD_STONES);  // laid into it
        return builder.reward;
    };
    builder.carried_stone = 3 * ROAD_STONES;
    simulation.grass_cell(5, 5) = 3;
    CHECK(lay(4) == doctest::Approx(2 * inspiration));  // beside one shelter only
    CHECK(lay(5) == doctest::Approx(2 * inspiration));
    CHECK(simulation.grass_at(5, 5) == 0);  // cleared
    CHECK_FALSE(plant.alive());
    CHECK(lay(6) == doctest::Approx(2 * inspiration + ROAD_LINK_JOY * (0.5 + builder.feeling(Curiosity))));  // the two joined
    CHECK(builder.last_action == "joined shelters by road");

    Bitzkey& walker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}}), 4, 5);
    Bitzkey& rambler = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}}), 4, 8);
    simulation.index_cells();
    Simulation::Sensed on = simulation.sense(walker), off = simulation.sense(rambler);
    simulation.act(walker, WalkEast, on.situation);
    simulation.act(rambler, WalkEast, off.situation);
    CHECK(walker.x == 5);
    CHECK(FULL_STAMINA - walker.stamina < FULL_STAMINA - rambler.stamina);  // half a step's cost by road
    CHECK(walker.road_known == doctest::Approx(1.0 / DAY_LENGTH));  // remembered
    CHECK(rambler.road_known == 0);
    walker.road_known = 1.0;  // one who knows roads longs to lay them, whatever its curiosity
    walker.weapon = StoneAxe;
    walker.mind[Curiosity] = 0.0;
    walker.carried_stone = ROAD_STONES;  // what a road needs, carried
    go(walker, 9, 9);
    walker.reward = 0;
    simulation.build_road(walker);
    CHECK(walker.reward == doctest::Approx(ROAD_THRILL * (walker.feeling(Curiosity) + ROAD_LONGING) / ROAD_TURNS));
}

TEST_CASE("a craft is discovered, then mastered by trying, the tenth try sure, and a failure thrills the curious") {
    Simulation simulation = world();
    Bitzkey& crafter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}, {"intellect", 7}}), 5, 5);
    crafter.carried_wood = 2;
    crafter.crafts = 1 << (MakeClub - MakeBoneAxe);
    crafter.craft_tries[MakeClub - MakeBoneAxe] = CRAFT_TRIES - 1;
    simulation.make_gear(crafter, MakeClub);
    CHECK(crafter.weapon == Club);
    CHECK(crafter.carried_wood == 1);
    const double chance = DISCOVERY_CHANCE;
    DISCOVERY_CHANCE = 1000;
    crafter.carried_stone = 1;
    crafter.mind[Curiosity] = 7.0;
    const double before = crafter.reward, curiosity = crafter.feeling(Curiosity);
    simulation.discover(crafter);
    DISCOVERY_CHANCE = chance;
    CHECK((crafter.crafts & (1 << (MakeStoneAxe - MakeBoneAxe))) != 0);
    CHECK(crafter.reward - before >= DISCOVERY_JOY * (0.5 + curiosity) - 1e-9);  // and finding it was a joy
}

TEST_CASE("a craft that works, a weapon's harm and armour's saving are each a joy") {
    Simulation simulation = world();
    Bitzkey& crafter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    crafter.mind[Curiosity] = 7.0;
    crafter.carried_wood = 1;
    crafter.carried_bone = 1;
    crafter.craft_tries[MakeClub - MakeBoneAxe] = CRAFT_TRIES - 1;
    crafter.reward = 0;
    simulation.make_gear(crafter, MakeClub);
    CHECK(crafter.reward == doctest::Approx(CRAFT_JOY * 1.5 + DON_JOY * TOOL_JOY));  // half plus a full curiosity, and glad of a weapon
    crafter.craft_tries[MakeBoneArmour - MakeBoneAxe] = CRAFT_TRIES - 1;
    crafter.reward = 0;
    simulation.make_gear(crafter, MakeBoneArmour);
    CHECK(crafter.reward == doctest::Approx(CRAFT_JOY * 0.75 + DON_JOY * ARMOUR_JOY));  // armour, half, and glad of it

    Bitzkey& striker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 8, 8);
    Bitzkey& victim = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 8, 9);
    striker.reward = victim.reward = 0;
    Simulation::gear_pays(striker, victim, 3.0);
    CHECK(striker.reward == 0);  // bare-handed
    CHECK(victim.reward == 0);
    striker.weapon = Club;
    Simulation::gear_pays(striker, victim, 3.0);
    CHECK(striker.reward == doctest::Approx(TOOL_JOY * 3.0 * (1 - 1 / WEAPON_FORCE) / victim.max_health));
    CHECK(victim.reward == 0);
    victim.armour = BoneArmour;
    Simulation::gear_pays(striker, victim, 3.0);
    CHECK(victim.reward > 0);
    const double saved = victim.reward;
    Simulation::gear_pays(striker, victim, 6.0);
    CHECK(victim.reward == doctest::Approx(3 * saved));  // the bigger the blow, the more it saved
}

TEST_CASE("leaders who follow one another hold no rank over each other; the first king of a group is crowned its emperor") {
    Simulation simulation = world(60);
    const auto leader_at = [&](int x, int y, int followers) {
        Bitzkey& one = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), x, y);
        one.age = static_cast<decltype(one.age)>(one.infancy() + 1);
        for (int index = 0; index < followers; ++index) simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), x, y + 1).standout = one.identifier;
        return &one;
    };
    Bitzkey& a = *leader_at(2, 2, LEADER_FOLLOWERS - 1);
    Bitzkey& b = *leader_at(4, 2, LEADER_FOLLOWERS - 1);
    a.standout = b.identifier;
    b.standout = a.identifier;
    simulation.recognise_leaders();
    CHECK(a.rank == 1);  // a loop: neither above the other
    CHECK(b.rank == 1);
    std::vector<Bitzkey*> chain;
    for (int link = 0; link < KING_RANK; ++link) chain.push_back(leader_at(10 + 3 * link, 20, link == 0 ? LEADER_FOLLOWERS : LEADER_FOLLOWERS - 1));
    for (int link = 0; link + 1 < KING_RANK; ++link) chain[static_cast<std::size_t>(link)]->standout = chain[static_cast<std::size_t>(link + 1)]->identifier;
    simulation.recognise_leaders();
    CHECK(chain.back()->emperor);  // reached king, crowned
    CHECK(chain.back()->rank == EMPEROR_RANK);
    CHECK(TITLES[EMPEROR_RANK] == "emperor");
    CHECK(chain[KING_RANK - 2]->rank == 5);  // a duke beneath it
    chain.back()->standout = a.identifier;  // an emperor follows none
    simulation.recognise_leaders();
    CHECK(chain.back()->follows == -1);
    CHECK(chain.back()->rank == EMPEROR_RANK);
}

TEST_CASE("a leader followed by leaders ranks above them, and its bonuses grow with its rank") {
    Simulation simulation = world(30);
    std::vector<Bitzkey*> made;
    for (int one = 0; one < 3; ++one) made.push_back(&simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5 + one, 5));
    Bitzkey& king = *made[0];
    Bitzkey& lord = *made[1];
    Bitzkey& chief = *made[2];
    for (Bitzkey* one : made) one->age = static_cast<decltype(one->age)>(one->infancy() + 1);  // grown
    for (int one = 0; one < LEADER_FOLLOWERS; ++one) simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 10 + one, 10).standout = chief.identifier;
    for (int one = 0; one < LEADER_FOLLOWERS - 1; ++one) simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 10 + one, 12).standout = lord.identifier;
    for (int one = 0; one < LEADER_FOLLOWERS - 1; ++one) simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 10 + one, 14).standout = king.identifier;
    chief.standout = lord.identifier;
    lord.standout = king.identifier;
    simulation.recognise_leaders();  // each a leader, with its followers
    CHECK(chief.rank == 1);
    simulation.recognise_leaders();  // the chief following the lord, and the lord the king
    CHECK(chief.rank == 1);
    CHECK(lord.rank == 2);
    CHECK(king.rank == 3);
    CHECK(TITLES[static_cast<std::size_t>(king.rank)] == "baron");
    CHECK(king.rank_factor() == doctest::Approx(1 + 2 * RANK_BONUS));
    CHECK(chief.rank_factor() == 1.0);
}

TEST_CASE("seeing a friend treat another well or ill colours the watcher's view of that other; a foe's deeds do not") {
    Simulation simulation = world(20);
    Bitzkey& watcher = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 5);
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 5);
    Bitzkey& foe = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 6);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 6);
    simulation.note_deed(watcher, friend_, 1.0, 0.8, PlainDeed, true);
    simulation.note_deed(watcher, foe, -1.0, 1.0, PlainDeed, true);
    simulation.note_deed(watcher, other, 0.0, 1.0, PlainDeed, true);  // known, held neither way
    const double before = simulation.regard_for(watcher, other);
    simulation.deed_seen(foe, 1.0, &other, PlainDeed);
    CHECK(simulation.regard_for(watcher, other) == before);  // one it holds no friend teaches it nothing
    simulation.deed_seen(friend_, 1.0, &other, PlainDeed);  // a friend's kindness to it
    const double kind = simulation.regard_for(watcher, other);
    CHECK(kind > before);
    simulation.deed_seen(friend_, -1.0, &other, HarmDeed);  // and a friend's blow
    CHECK(simulation.regard_for(watcher, other) < kind);
}

TEST_CASE("a standout is remembered out of sight until one in sight is esteemed more, and its call is known") {
    Simulation simulation = world(60);
    Bitzkey& follower = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 5);
    Bitzkey& leader = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 5);
    simulation.note_deed(follower, leader, 1.0, 0.8, PlainDeed, true);
    simulation.sense(follower, true);
    REQUIRE(follower.standout == leader.identifier);
    leader.x = 40;  // far out of sight
    leader.call = FirstCall;
    leader.call_turn = simulation.turn() - 1;
    const Simulation::Sensed far = simulation.sense(follower, true);
    CHECK(follower.standout == leader.identifier);  // remembered
    CHECK(far.senses[SenseStandoutCloseness] == 0.0);
    CHECK(far.situation.standout == 0.0);  // no ease out of its presence
    Bitzkey& rival = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 6);
    simulation.note_deed(follower, rival, 1.0, 0.3, PlainDeed, true);
    simulation.sense(follower, true);
    CHECK(follower.standout == leader.identifier);  // esteemed less: no better
    follower.follows = leader.identifier;  // as if counted its leader
    for (int deed = 0; deed < 40; ++deed) simulation.note_deed(follower, rival, 1.0, 1.0, PlainDeed, true);  // many good turns
    simulation.sense(follower, true);
    CHECK(follower.standout == rival.identifier);  // proved the better
    CHECK(follower.left_leader == 3);  // its leader outshone
}

TEST_CASE("a wagon is made of two stones and three wood with an axe; hitched it follows, holds more and shelters, unhitched it keeps what it held") {
    Simulation simulation = world();
    Bitzkey& maker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    maker.weapon = BoneAxe;
    maker.carried_stone = WAGON_STONE;
    maker.carried_wood = WAGON_WOOD;
    maker.crafts = 1 << (MakeWagon - MakeBoneAxe);
    maker.craft_tries[MakeWagon - MakeBoneAxe] = CRAFT_TRIES;
    simulation.make_gear(maker, MakeWagon);
    REQUIRE(simulation.wagons().size() == 1);
    CHECK(maker.carried_stone + maker.carried_wood == 0);
    CHECK(maker.weapon == BoneAxe);  // the axe kept
    CHECK(maker.wagon == -1);  // left for any to hitch
    const int alone = maker.capacity();
    simulation.hitch(maker, 0);
    CHECK(maker.wagon == 0);
    CHECK(maker.capacity() == alone + SHELTER_UNITS);
    CHECK(simulation.under_cover(maker));
    maker.carried_stone = alone + 2;  // more than it can carry alone
    simulation.unhitch(maker);
    CHECK(maker.wagon == -1);
    CHECK(maker.load() <= alone);
    CHECK(simulation.wagons()[0].goods[0] == 2);  // the stones it could not carry, left in the wagon
    CHECK(simulation.under_cover(maker));  // standing by it
    CHECK(Simulation::value_of(maker, WagonGood) == 0);
    simulation.hitch(maker, 0);
    CHECK(maker.carried_stone == alone + 2);  // and taken up again
    CHECK(Simulation::value_of(maker, WagonGood) == 1);
}

TEST_CASE("a whole fruit may be planted, and feeds the ground as if fertilized; a seed is planted first") {
    Simulation simulation = world(30);
    Bitzkey& farmer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    farmer.carried_fruit = 1;
    farmer.carried_seed = 1;
    simulation.plant_seed(farmer);
    CHECK(farmer.carried_seed == 0);
    CHECK(farmer.carried_fruit == 1);  // the seed first
    CHECK_FALSE(simulation.fertilized_at(5, 5));
    farmer.x = 7;
    simulation.plant_seed(farmer);
    CHECK(farmer.carried_fruit == 0);
    CHECK(farmer.last_action == "planted a fruit");
    CHECK(simulation.fertilized_at(7, 5));
    simulation.plant_seed(farmer);
    CHECK(farmer.last_action == "had nothing to plant");
}

TEST_CASE("felling a plant gives a seed for each fruit it would bear, as many as its feller can carry") {
    Simulation simulation = world(30);
    Bitzkey& feller = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}}), 5, 5);
    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant), 6, 5);
    feller.weapon = StoneAxe;
    simulation.index_cells();
    const int fruit = Simulation::fruit_capacity(plant);
    simulation.cut(feller, plant);
    CHECK_FALSE(plant.alive());
    CHECK(feller.carried_seed == std::min(fruit, feller.capacity()));
}

TEST_CASE("struck from afar, it answers: shoots back if it has arrows, else charges and strikes once there") {
    Simulation simulation = world(30);
    Bitzkey& archer = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 5, 5);
    Bitzkey& target = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 7}, {"sight", 4}}), 9, 5);
    simulation.index_cells();
    target.assailant = archer.identifier;  // as if an arrow had struck it
    auto sensed = simulation.sense(target);
    REQUIRE(sensed.situation.defend_target == &archer);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), static_cast<int>(Defend)) != sensed.options.end());
    simulation.act(target, Defend, sensed.situation);
    CHECK(target.last_action == "charged");
    CHECK(std::abs(target.x - archer.x) + std::abs(target.y - archer.y) < 4);  // closer
    target.x = 9;
    target.bow = true;
    target.bow_uses = 5;
    sensed = simulation.sense(target);
    simulation.act(target, Defend, sensed.situation);
    CHECK(target.bow_uses == 4);  // an arrow back
    Bitzkey& weak = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}, {"strength", 0}}), 6, 5);  // too weak to strike back
    simulation.index_cells();
    weak.assailant = archer.identifier;
    sensed = simulation.sense(weak);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), static_cast<int>(Defend)) == sensed.options.end());
    weak.bow = true;
    weak.bow_uses = 3;  // but any with arrows may answer, however weak, close by too
    sensed = simulation.sense(weak);
    CHECK(std::find(sensed.options.begin(), sensed.options.end(), static_cast<int>(Defend)) != sensed.options.end());
    simulation.act(weak, Defend, sensed.situation);
    CHECK(weak.bow_uses == 2);
}

TEST_CASE("one who sees the caller it hears may read what it meant, by its intellect; unseen, or dull, it learns nothing of it") {
    const int gpu = USE_GPU;
    USE_GPU = 0;  // its lessons learnt at once, on the CPU
    Simulation simulation = world(30);
    USE_GPU = gpu;
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 10, 10);
    Bitzkey& listener = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}, {"sight", 4}}), 12, 10);
    simulation.index_cells();
    caller.last_senses = simulation.sense(caller).senses;
    caller.has_last_senses = true;
    caller.last_call = FirstCall;
    caller.last_choice = Hunt;
    caller.intent = WishEat;
    caller.point = 0;  // the first outside thing
    caller.point_turn = simulation.turn() - 1;
    listener.last_senses = simulation.sense(listener).senses;
    listener.has_last_senses = true;
    listener.heard_from = caller.identifier;
    listener.heard_turn = simulation.turn();
    const auto call_value = [&] { return listener.brain->values(listener.last_senses)[call_output(FirstCall)]; };
    const auto point_value = [&] { return listener.brain->values(listener.last_senses)[POINT + 0]; };
    const double before_call = call_value();
    const double before_point = point_value();
    listener.mind[Intellect] = 0.0;  // none of it, however plainly seen
    simulation.read_body_language(listener, 1.0, before_call + 5.0, 0.05);
    CHECK(call_value() == doctest::Approx(before_call));
    CHECK(point_value() == doctest::Approx(before_point));
    const double chance = BODY_LANGUAGE;
    BODY_LANGUAGE = 1.0;  // read whenever seen, at any intellect
    listener.mind[Intellect] = 7.0;
    listener.x = 25;  // out of sight: only heard
    simulation.read_body_language(listener, 1.0, before_call + 5.0, 0.05);
    CHECK(call_value() == doctest::Approx(before_call));
    CHECK(point_value() == doctest::Approx(before_point));
    listener.x = 12;  // seen
    simulation.read_body_language(listener, 1.0, before_call + 5.0, 0.05);
    BODY_LANGUAGE = chance;
    CHECK(call_value() > before_call);  // learnt to make the call where the caller made it
    CHECK(point_value() > before_point);  // learnt what the caller pointed at
}

TEST_CASE("pointing alone is read through body language") {
    const int gpu = USE_GPU;
    USE_GPU = 0;  // its lessons learnt at once, on the CPU
    Simulation simulation = world(30);
    USE_GPU = gpu;
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 10, 10);
    Bitzkey& listener = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}, {"sight", 4}}), 12, 10);
    simulation.index_cells();
    caller.last_senses = simulation.sense(caller).senses;
    caller.has_last_senses = true;
    caller.last_call = FirstCall;
    caller.last_choice = Hunt;
    caller.intent = -1;  // no intent
    caller.point = 0;  // the first outside thing
    caller.point_turn = simulation.turn() - 1;
    listener.last_senses = simulation.sense(listener).senses;
    listener.has_last_senses = true;
    listener.heard_from = caller.identifier;
    listener.heard_turn = simulation.turn();
    const auto call_value = [&] { return listener.brain->values(listener.last_senses)[call_output(FirstCall)]; };
    const auto point_value = [&] { return listener.brain->values(listener.last_senses)[POINT + 0]; };
    const double before_call = call_value();
    const double before_point = point_value();
    listener.mind[Intellect] = 0.0;
    simulation.read_body_language(listener, 1.0, before_call + 5.0, 0.05);
    CHECK(call_value() == doctest::Approx(before_call));
    CHECK(point_value() == doctest::Approx(before_point));
    const double chance = BODY_LANGUAGE;
    BODY_LANGUAGE = 1.0;
    listener.mind[Intellect] = 7.0;
    simulation.read_body_language(listener, 1.0, before_call + 5.0, 0.05);
    BODY_LANGUAGE = chance;
    CHECK(call_value() > before_call);
    CHECK(point_value() > before_point);  // learnt what the caller pointed at, without any intent
}

TEST_CASE("the call it made is pictured too, so foresight learns what follows a call; what it meant is read from its brain") {
    const int gpu = USE_GPU;
    USE_GPU = 0;  // its lessons learnt at once, on the CPU
    Simulation simulation = world(30);
    USE_GPU = gpu;
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 5, 5);
    simulation.index_cells();
    REQUIRE(caller.brain);
    caller.mind[Intellect] = 7.0;  // one that learns
    caller.last_senses = simulation.sense(caller).senses;
    caller.has_last_senses = true;
    caller.last_choice = Rest;
    caller.last_call = FirstCall;
    const Senses called = imagining(caller.last_senses, imagined_call(FirstCall));
    const int thing = py_mod(simulation.turn(), FORESEEN);
    const double before = caller.brain->values(called)[FORESIGHT + thing];
    Foresight change{};
    change.fill(before < 0.5 ? 1.0 : -1.0);
    simulation.foresee(caller, change, caller.last_senses);
    const double after = caller.brain->values(called)[FORESIGHT + thing];
    CHECK(std::abs(after - change[0]) < std::abs(before - change[0]));  // learnt toward what followed the call
    const CallIntent intent = call_intent(*caller.brain, caller.last_senses, FirstCall);
    const Values valued = caller.brain->values(caller.last_senses);
    CHECK(intent.margin == doctest::Approx(valued[call_output(FirstCall)] - valued[call_output(Silent)]));
    for (std::size_t index = 0; index < intent.drivers.size(); ++index) {
        CHECK(intent.drivers[index].second > 0);  // each raised the call over silence, the largest first
        if (index) CHECK(intent.drivers[index - 1].second >= intent.drivers[index].second);
    }
}

TEST_CASE("arrows: a wood at hand restores a bow to its full uses, its own or another's beside it, empty or not, a craft toward mastering the bow") {
    Simulation simulation = world(30);
    Bitzkey& archer = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 5, 5);
    archer.crafts = 1 << (MakeBow - MakeBoneAxe);
    archer.bow = true;
    archer.bow_uses = 3;
    archer.carried_wood = 1;
    simulation.index_cells();
    simulation.craft_arrows(archer, archer);
    CHECK(archer.bow_uses == BOW_USES);
    CHECK(archer.carried_wood == 0);
    CHECK(archer.craft_tries[MakeBow - MakeBoneAxe] == 1);  // a step toward mastery
    CHECK(archer.reward > 0);                               // a craft's joy
    CHECK(archer.last_action == "crafted arrows");
    Bitzkey& fletcher = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 10, 10);
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 11, 10);
    fletcher.crafts = 1 << (MakeBow - MakeBoneAxe);
    simulation.add_to_pile(10, 11, WoodPile, 1);  // a wood at hand, not carried
    friend_.bow = true;
    friend_.bow_uses = 2;
    simulation.index_cells();
    const double regard = simulation.regard_for(friend_, fletcher);
    simulation.craft_arrows(fletcher, friend_);
    CHECK(friend_.bow_uses == BOW_USES);
    CHECK(simulation.pile_at(10, 11, WoodPile) == 0);
    CHECK(simulation.regard_for(friend_, fletcher) > regard);  // a gift
    friend_.bow_uses = 0;  // its arrows spent, the bow kept, empty
    simulation.add_to_pile(10, 11, WoodPile, 1);
    simulation.craft_arrows(fletcher, friend_);
    CHECK(friend_.bow_uses == BOW_USES);
    friend_.bow = false;  // no bow at all: nothing to make arrows for
    friend_.bow_uses = 0;
    simulation.add_to_pile(10, 11, WoodPile, 1);
    simulation.craft_arrows(fletcher, friend_);
    CHECK(friend_.bow_uses == 0);
    CHECK(fletcher.last_action == "had nothing to craft");
}

TEST_CASE("each pack-mate alongside the prey adds to the blow, up to three; each sees less out of its own hours") {
    struct Restore {
        double was = OFF_HOURS_SIGHT;
        ~Restore() { OFF_HOURS_SIGHT = was; }
    } restore;
    OFF_HOURS_SIGHT = 0.5;  // the rule as it stands, here alone
    const auto blow_with = [](int mates) {
        Simulation simulation = world(30);
        const Dna dna = encode_dna(Species::Predator, {{"empathy", 7}, {"patience", 7}, {"sight", 1}});
        Bitzkey& hunter = simulation.add_agent(dna, 10, 10);
        Bitzkey& prey = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 7}}), 10, 11);
        const std::array<std::pair<int, int>, 4> beside{{{11, 11}, {9, 11}, {10, 12}, {11, 12}}};
        for (int mate = 0; mate < mates; ++mate) simulation.add_agent(dna, beside[static_cast<std::size_t>(mate)].first, beside[static_cast<std::size_t>(mate)].second);
        simulation.index_cells();
        const double health = prey.health;
        simulation.attack(hunter, prey, "hunting");
        return health - prey.health;
    };
    const double alone = blow_with(0);
    REQUIRE(alone > 0);
    CHECK(blow_with(1) == doctest::Approx(alone * (1 + PACK_BONUS)));
    CHECK(blow_with(2) == doctest::Approx(alone * (1 + 2 * PACK_BONUS)));
    CHECK(blow_with(4) == doctest::Approx(alone * (1 + PACK_MATES * PACK_BONUS)));  // three at most
    Simulation simulation = world(30);
    int dark = 0;
    while (!simulation.night(dark)) ++dark;
    int light = 0;
    while (simulation.night(light)) ++light;
    Bitzkey& day = simulation.add_agent(encode_dna(Species::Grazer, {{"sight", 4}}), dark, 5);
    REQUIRE_FALSE(day.nocturnal);
    CHECK(simulation.sight_now(day) == std::max(1, static_cast<int>(py_round(day.sight * OFF_HOURS_SIGHT))));
    CHECK(simulation.sight_now(day) < day.sight);
    day.x = light;
    CHECK(simulation.sight_now(day) == day.sight);
    day.nocturnal = true;
    CHECK(simulation.sight_now(day) < day.sight);  // the nocturnal, dazzled by day
    day.x = dark;
    CHECK(simulation.sight_now(day) == day.sight);  // and at home in the dark
}

TEST_CASE("gluttony rises with appetite and falls with kinship; a meal eaten less than half hungry is an unease by what it lacks of it, the more the fuller") {
    Simulation simulation = world();
    Bitzkey& agent = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 5);
    agent.mind[Appetite] = 7.0;
    agent.mind[Kinship] = 0.0;
    CHECK(Simulation::gluttony(agent) == doctest::Approx(1.0));
    CHECK(Simulation::gluttony_unease(agent, 0.0) == doctest::Approx(0.0));  // the wholly gluttonous feel none
    agent.mind[Appetite] = 0.0;
    agent.mind[Kinship] = 7.0;
    CHECK(Simulation::gluttony(agent) == doctest::Approx(0.0));
    CHECK(Simulation::gluttony_unease(agent, 0.0) == doctest::Approx(GLUTTONY_UNEASE));
    CHECK(Simulation::gluttony_unease(agent, GLUTTONY_HUNGER / 2) == doctest::Approx(GLUTTONY_UNEASE / 2));  // fading as it hungers
    CHECK(Simulation::gluttony_unease(agent, GLUTTONY_HUNGER) == doctest::Approx(0.0));  // hungry enough, none
    agent.mind[Appetite] = 3.5;
    agent.mind[Kinship] = 3.5;
    CHECK(Simulation::gluttony_unease(agent, 0.0) == doctest::Approx(0.5 * GLUTTONY_UNEASE));
}

TEST_CASE("crafting takes from piles at hand, work begun on the square and friends' packs; a bow or wagon can be worked on in parts") {
    Simulation simulation = world(30);
    const auto knows = [](Bitzkey& agent, int action) {
        agent.crafts |= 1 << (action - MakeBoneAxe);
        agent.craft_tries[action - MakeBoneAxe] = CRAFT_TRIES;
    };
    // From a pile beside it.
    Bitzkey& archer = simulation.add_agent(encode_dna(Species::Predator, {{"size", 1}}), 5, 5);
    archer.weapon = StoneAxe;
    archer.hide = static_cast<int>(Species::Grazer);
    knows(archer, MakeBow);
    simulation.add_to_pile(6, 5, WoodPile, BOW_WOOD);
    simulation.index_cells();
    CHECK(simulation.can_finish(archer, MakeBow));
    simulation.make_gear(archer, MakeBow);
    CHECK(archer.bow_uses == BOW_USES);
    CHECK(simulation.pile_at(6, 5, WoodPile) == 0);
    // Worked on in parts: two without the tool put in wood and a hide; one with a stone axe and nothing else finishes it.
    Bitzkey& first = simulation.add_agent(encode_dna(Species::Predator, {{"size", 1}}), 10, 10);
    Bitzkey& second = simulation.add_agent(encode_dna(Species::Predator, {{"size", 1}}), 10, 10);
    Bitzkey& finisher = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 10, 10);
    for (Bitzkey* one : {&first, &second, &finisher}) knows(*one, MakeBow);
    first.carried_wood = 1;
    second.carried_wood = 3;
    second.spare_hides.push_back({static_cast<int>(Species::Grazer), 0.1});
    finisher.weapon = StoneAxe;
    simulation.index_cells();
    CHECK_FALSE(simulation.can_finish(first, MakeBow));
    CHECK(simulation.can_add(first, MakeBow - MakeBoneAxe));
    simulation.make_gear(first, MakeBow);
    CHECK(first.carried_wood == 0);
    CHECK(first.last_action == "worked on a craft");
    CHECK(simulation.work_at(10, 10).craft == MakeBow - MakeBoneAxe);
    simulation.make_gear(second, MakeBow);
    CHECK(second.carried_wood == 2);  // only what the work lacked
    CHECK(second.spare_hides.empty());
    CHECK(simulation.work_at(10, 10).wood == BOW_WOOD);
    CHECK(simulation.work_at(10, 10).hide == 1);
    CHECK_FALSE(simulation.can_add(second, MakeBow - MakeBoneAxe));  // nothing more it needs
    second.carried_wood = 0;
    CHECK(simulation.can_finish(finisher, MakeBow));
    simulation.make_gear(finisher, MakeBow);
    CHECK(finisher.bow_uses == BOW_USES);
    CHECK(simulation.work_at(10, 10).craft == -1);  // finished
    // From a friend's pack beside it, who shares in the making.
    Bitzkey& wright = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 15, 15);
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 16, 15);
    wright.weapon = BoneAxe;
    knows(wright, MakeWagon);
    friend_.crafts = 1 << (MakeWagon - MakeBoneAxe);
    friend_.carried_stone = WAGON_STONE;
    friend_.carried_wood = WAGON_WOOD;
    simulation.index_cells();
    CHECK_FALSE(simulation.can_finish(wright, MakeWagon));  // a stranger's pack is not at hand
    wright.known.push_back(Acquaintance{friend_.identifier, REGARD_STRONG, 0});
    CHECK(simulation.can_finish(wright, MakeWagon));
    simulation.make_gear(wright, MakeWagon);
    CHECK(simulation.wagons().size() == 1);
    CHECK(friend_.carried_stone + friend_.carried_wood == 0);
    CHECK(friend_.craft_tries[MakeWagon - MakeBoneAxe] == 1);  // a hand in it
    CHECK(friend_.reward == doctest::Approx(SHARE_JOY * Simulation::generosity(friend_)));
    // Left untouched, work falls apart into piles.
    Bitzkey& idler = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 20, 20);
    knows(idler, MakeWagon);
    idler.carried_stone = 1;
    simulation.make_gear(idler, MakeWagon);
    CHECK(simulation.work_at(20, 20).stone == 1);
    const int site_turns = SITE_TURNS;
    SITE_TURNS = 0;
    simulation.rot_works();
    SITE_TURNS = site_turns;
    CHECK(simulation.work_at(20, 20).craft == -1);
    CHECK(simulation.pile_at(20, 20, StonePile) == 1);
}

TEST_CASE("tools and hides are carried beside those in hand and worn; the best is used, and any serves for crafting") {
    Simulation simulation = world();
    Bitzkey& agent = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 5, 5);
    agent.weapon = BoneAxe;
    agent.hide = static_cast<int>(Species::Predator);
    agent.spare_tools.push_back({StoneAxe, 0});
    agent.spare_hides.push_back({static_cast<int>(Species::Grazer), 0.1});
    simulation.arrange(agent);
    CHECK(agent.weapon == StoneAxe);  // the better to hand
    REQUIRE(agent.spare_tools.size() == 1);
    CHECK(agent.spare_tools[0].kind == BoneAxe);
    CHECK(agent.hide == static_cast<int>(Species::Predator));  // the finer worn
    CHECK(agent.load() == 2);
    agent.armour = BoneArmour;
    agent.weapon = NoWeapon;
    agent.spare_tools = {{BoneAxe, 0}};
    simulation.arrange(agent);
    CHECK(agent.weapon == NoWeapon);  // no bone axe in hand with armour on, but carried
    CHECK(agent.has_tool(BoneAxe));
    agent.armour = NoArmour;
    agent.spare_tools = {{StoneAxe, 0}};
    agent.weapon = Club;
    agent.carried_wood = BOW_WOOD;
    agent.crafts = 1 << (MakeBow - MakeBoneAxe);
    agent.craft_tries[MakeBow - MakeBoneAxe] = CRAFT_TRIES;
    simulation.arrange(agent);
    simulation.make_gear(agent, MakeBow);  // the stone axe carried serves, and the poorer hide is spent
    CHECK(agent.bow_uses == BOW_USES);
    CHECK(agent.spare_hides.empty());
    CHECK(agent.hide == static_cast<int>(Species::Predator));
    for (int many = 0; many < 20; ++many) agent.spare_hides.push_back({static_cast<int>(Species::Grazer), 0.1});
    simulation.arrange(agent);
    CHECK(agent.load() <= agent.capacity());  // what it cannot carry falls
}

TEST_CASE("holding all a known thing needs is a joy by its parts; only what it knows counts") {
    Simulation simulation = world();
    Bitzkey& crafter = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 5, 5);
    crafter.carried_wood = 2;
    crafter.carried_stone = 2;
    crafter.hide = 1;
    crafter.weapon = StoneAxe;
    CHECK(Simulation::ready_sets(crafter) == 0);  // it knows nothing to make of them
    crafter.crafts = 1 << (MakeClub - MakeBoneAxe) | 1 << (MakeBow - MakeBoneAxe);
    const int sets = Simulation::ready_sets(crafter);
    CHECK(sets == (1 << (MakeClub - MakeBoneAxe) | 1 << (MakeBow - MakeBoneAxe)));
    const double club = Simulation::ready_worth(crafter, 1 << (MakeClub - MakeBoneAxe));
    CHECK(club > 0);
    CHECK(Simulation::ready_worth(crafter, 1 << (MakeBow - MakeBoneAxe)) == doctest::Approx(4 * club));  // a bow, four parts
    crafter.road_known = 0.5;
    CHECK((Simulation::ready_sets(crafter) >> (CRAFT_COUNT + 1) & 1) == 1);  // a road section's stones, with a stone axe
    CHECK((Simulation::ready_sets(crafter) >> CRAFT_COUNT & 1) == 0);  // not a shelter's worth, nor known
}

TEST_CASE("a call answered by a deed good for both is a joy to each, of its own gain; one ill for either is answered unrewarded") {
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& listener = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 5);
    listener.answer_to = caller.identifier;
    listener.answer_call = FirstCall + 1;
    caller.reward = listener.reward = 0;
    simulation.answered(listener, caller, 1.0, 0.0);
    CHECK(listener.answer_to == caller.identifier);  // the caller untouched: still to answer
    CHECK(listener.reward == 0);
    simulation.answered(listener, caller, 1.0, 2.0);
    CHECK(listener.reward == doctest::Approx(COMMUNICATION_JOY * 1.0));
    CHECK(caller.reward == doctest::Approx(COMMUNICATION_JOY * 2.0));
    CHECK(listener.answer_to == -1);  // answered
    CHECK(simulation.call_payoffs()[static_cast<std::size_t>(Species::Omnivore)][1][2] == 1);
    listener.answer_to = caller.identifier;
    caller.reward = listener.reward = 0;
    simulation.answered(listener, caller, 1.0, -2.0);
    CHECK(listener.reward == 0);  // ill for the caller
    CHECK(caller.reward == 0);
    CHECK(listener.answer_to == -1);
    listener.answer_to = caller.identifier;
    simulation.answered(listener, caller, -1.0, 2.0);
    CHECK(caller.reward == 0);  // ill for the listener
}

TEST_CASE("seeing gear pay off stirs a desire for it, friend or foe, and desire weighs in envy") {
    Simulation simulation = world();
    Bitzkey& striker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& struck = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 6);
    Bitzkey& watcher = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 6, 5);
    striker.weapon = StoneAxe;
    struck.armour = BoneArmour;
    simulation.gear_witnessed(striker, struck);
    CHECK(watcher.desire[WeaponDesire] == doctest::Approx(GEAR_DESIRE));
    CHECK(watcher.desire[ArmourDesire] == doctest::Approx(GEAR_DESIRE));
    CHECK(watcher.desire[BowDesire] == 0);
    CHECK(striker.desire[WeaponDesire] == 0);  // not stirred by its own blow
    CHECK(Simulation::possessions(striker, watcher) == doctest::Approx(Simulation::possessions(striker) + GEAR_DESIRE));
    for (int sight = 0; sight < 100; ++sight) simulation.gear_witnessed(striker, struck);
    CHECK(watcher.desire[WeaponDesire] == doctest::Approx(1.0));  // up to 1
}

TEST_CASE("a parent teaches its infant once, crafts and all, and an elder may teach it again") {
    Simulation simulation = world();
    Bitzkey& parent = simulation.add_agent(encode_dna(Species::Omnivore, {{"intellect", 4}}), 5, 5);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Omnivore, {{"intellect", 4}}), 5, 6);
    child.mother = parent.identifier;
    parent.crafts = 1 << 2;
    parent.craft_tries[2] = CRAFT_TRIES;
    child.age = 0;
    const double youth = FEEBLE_YOUTH;
    FEEBLE_YOUTH = 0.5;
    child.derive();
    REQUIRE(child.infant());
    CHECK(simulation.willing_student(parent, child));
    simulation.teach(parent, child);
    simulation.teach_all();
    CHECK(child.infant_taught);
    CHECK(child.taught_by == -1);  // its second chance still to come
    CHECK(child.crafts == parent.crafts);
    CHECK(child.craft_tries[2] == CRAFT_TRIES);
    CHECK(child.craft_source[2] == 2);  // from its parent, and nothing else
    CHECK(child.craft_source[0] == 0);
    CHECK(child.craft_chain[2] == 1);
    CHECK(std::any_of(simulation.diary().begin(), simulation.diary().end(), [](const Simulation::Milestone& entry) { return entry.event == "taught_by_parent" && entry.craft == "make_club"; }));
    const std::size_t written = simulation.diary().size();
    simulation.note_first("taught_by_parent", child.species, child.identifier, "make_club");
    CHECK(simulation.diary().size() == written);  // once only
    CHECK_FALSE(simulation.willing_student(parent, child));
    FEEBLE_YOUTH = youth;
}

TEST_CASE("a defeat earns a mark of the victor, kept for life, esteemed by those who see it and dreaded by its foes") {
    Simulation simulation = world();
    Bitzkey& victor = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 5, 5);
    Bitzkey& omnivore = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 7, 5);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 7);
    Bitzkey& friend_ = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 4, 5);
    Bitzkey& foe = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 4);
    simulation.index_cells();
    CHECK(victor.mark == NoMark);
    omnivore.health = 0;
    simulation.die(omnivore, "killed", &victor);
    CHECK(victor.mark == WarriorMark);  // the warrior's, for an omnivore
    predator.health = 0;
    simulation.die(predator, "killed", &victor);
    CHECK(victor.mark == PrestigeMark);  // prestige, for a predator
    grazer.health = 0;
    simulation.die(grazer, "killed", &victor);
    CHECK(victor.mark == PrestigeMark);  // kept: a lesser defeat takes nothing away
    CHECK(Simulation::mark_worth(victor.mark) == PRESTIGE_MARK);

    foe.known.push_back(Acquaintance{victor.identifier, -0.9, 0});
    REQUIRE(simulation.is_foe(foe, victor));
    simulation.deed_seen(victor, Simulation::mark_worth(victor.mark), nullptr, MarkDeed);
    CHECK(simulation.regard_for(friend_, victor) > 0.0);  // esteemed
    const auto held = [&](const Bitzkey& by) {
        return *std::find_if(by.known.begin(), by.known.end(), [&](const Acquaintance& one) { return one.identifier == victor.identifier; });
    };
    CHECK(held(foe).regard == doctest::Approx(-0.9));  // a foe esteems it no more
    CHECK(held(foe).danger > 0.0);  // but holds it the more dangerous
    CHECK(foe.reward < 0.0);  // and dreads it
    simulation.deed_seen(victor, 0.0, nullptr, CowardDeed);
    CHECK(victor.mark == PrestigeMark);  // never lost
}

// Lands rules for a test: small groups claim, and the old values come back after.
struct SmallLands {
    int size = LAND_SIZE, hold = LAND_HOLD, patch = LAND_PATCH, kills = WAR_KILLS;
    double fade = WAR_FADE;
    SmallLands() {
        LAND_SIZE = 3;
        LAND_HOLD = 2;
        LAND_PATCH = 8;
        WAR_KILLS = 2;
    }
    ~SmallLands() {
        LAND_SIZE = size;
        LAND_HOLD = hold;
        LAND_PATCH = patch;
        WAR_KILLS = kills;
        WAR_FADE = fade;
    }
};

TEST_CASE("a colour group large enough claims the land it stands in, defends it, and goes to war over contested land") {
    SmallLands lands;
    Simulation simulation = world(24);
    const Dna red = encode_dna(Species::Omnivore, {{"size", 3}});
    const Dna blue = flipped(red, std::uint64_t{0xFFFF0000} << 32);
    REQUIRE(colour_difference(body_word(red), body_word(blue)) > FACTION_WIDTH);
    std::vector<Bitzkey*> reds, blues;
    for (const auto& [x, y] : {std::pair{2, 2}, std::pair{3, 2}, std::pair{2, 3}}) reds.push_back(&simulation.add_agent(red, x, y));
    Bitzkey& outsider = simulation.add_agent(blue, 3, 3);
    simulation.index_cells();
    simulation.count_lands();
    const int realm = reds[0]->realm;
    CHECK(realm >= 0);
    CHECK(reds[1]->realm == realm);
    CHECK(outsider.realm != realm);  // another colour, another group
    CHECK(simulation.realms().at(realm).members == 3);
    REQUIRE(simulation.claims_at(2, 2) != nullptr);
    CHECK(Simulation::claims(*simulation.claims_at(7, 7), realm));  // the whole square, to its edge
    CHECK_FALSE(Simulation::claims(*simulation.claims_at(8, 8), realm));
    CHECK(simulation.realms().at(realm).patches.size() == 1);
    CHECK(simulation.in_own_land(*reds[0]));
    CHECK(simulation.trespassing(outsider));

    // In its land: harder to harm, steadier, its herd the more, and at ease
    CHECK(simulation.land_guard(*reds[0], outsider) == doctest::Approx(1 - LAND_DEFENCE));
    CHECK(simulation.land_guard(*reds[0], *reds[1]) == 1.0);  // its own group are no outsiders
    CHECK(simulation.nerve(*reds[0], &outsider) == doctest::Approx(1 - LAND_RALLY));
    CHECK(simulation.land_herd(*reds[0]) == doctest::Approx(1 + LAND_HERD));
    CHECK(simulation.nerve(outsider, reds[0]) == 1.0);
    Simulation::Sensed sensed = simulation.sense(*reds[0]);
    CHECK(sensed.senses[SenseOwnLand] == 1.0);
    CHECK(sensed.senses[SenseTrespasser] > 0.0);
    CHECK(sensed.situation.land == 1.0);
    Simulation::Sensed away = simulation.sense(outsider);
    CHECK(away.senses[SenseForeignLand] == 1.0);

    // A trespasser is thought the worse of each turn it stays, the more each turn
    simulation.trespass(outsider);
    const double first = simulation.regard_for(*reds[0], outsider);
    CHECK(first < 0.0);
    CHECK(outsider.trespass == 1);
    for (int turn = 0; turn < 20; ++turn) simulation.trespass(outsider);
    CHECK(simulation.regard_for(*reds[0], outsider) < first);
    CHECK(simulation.is_foe(*reds[0], outsider));  // until it is a foe
    CHECK(simulation.drives_out(*reds[0], outsider));  // to be struck down in the land
    CHECK_FALSE(simulation.drives_out(*reds[0], *reds[1]));

    // A second group standing there in strength contests it: war
    for (const auto& [x, y] : {std::pair{4, 3}, std::pair{3, 4}}) blues.push_back(&simulation.add_agent(blue, x, y));
    simulation.index_cells();
    simulation.count_lands();
    const int enemy = outsider.realm;
    REQUIRE(simulation.realms().at(enemy).members == 3);
    const LandClaims& contested = *simulation.claims_at(2, 2);
    CHECK(Simulation::claims(contested, realm));
    CHECK(Simulation::claims(contested, enemy));
    REQUIRE(simulation.wars().size() == 1);
    CHECK(simulation.war_standing(realm) == 0);  // too few deaths yet to tell
    blues[0]->health = 0;
    simulation.die(*blues[0], "killed", reds[0]);
    blues[1]->health = 0;
    simulation.die(*blues[1], "killed", reds[1]);
    CHECK(simulation.war_standing(realm) == 1);  // clearly winning
    CHECK(simulation.war_standing(enemy) == -1);  // clearly losing
    CHECK(simulation.nerve(outsider, &outsider) > 1.0);  // and shaken by it, where it can't rally
    CHECK(reds[0]->mark == WarriorMark);  // each a victor too
    // The loser gives up its claim, fading over the counts, though one of it stands there still
    for (int count = 0; count < LAND_MEMORY; ++count) simulation.count_lands();
    CHECK_FALSE(Simulation::claims(*simulation.claims_at(2, 2), enemy));
    CHECK(simulation.wars().empty());  // and the war is over
    CHECK(Simulation::claims(*simulation.claims_at(2, 2), realm));
}

TEST_CASE("a beaten group may not take back the winner's land until the war's kills have faded, and then it is over") {
    SmallLands lands;
    WAR_FADE = 0.0;
    Simulation simulation = world(24);
    const Dna red = encode_dna(Species::Omnivore, {{"size", 3}});
    const Dna blue = flipped(red, std::uint64_t{0xFFFF0000} << 32);
    std::vector<Bitzkey*> reds, blues;
    for (const auto& [x, y] : {std::pair{2, 2}, std::pair{3, 2}, std::pair{2, 3}}) reds.push_back(&simulation.add_agent(red, x, y));
    for (const auto& [x, y] : {std::pair{4, 3}, std::pair{3, 4}, std::pair{4, 4}, std::pair{5, 4}, std::pair{4, 5}}) blues.push_back(&simulation.add_agent(blue, x, y));
    simulation.index_cells();
    simulation.count_lands();
    simulation.count_lands();  // the one claims, then the other contests it
    const int realm = reds[0]->realm, enemy = blues[0]->realm;
    REQUIRE(simulation.wars().size() == 1);
    for (int fallen = 0; fallen < 2; ++fallen) {
        blues[static_cast<std::size_t>(fallen)]->health = 0;
        simulation.die(*blues[static_cast<std::size_t>(fallen)], "killed", reds[0]);
    }
    REQUIRE(simulation.war_standing(enemy) == -1);
    for (int count = 0; count < 2 * LAND_MEMORY; ++count) simulation.count_lands();
    CHECK(Simulation::claims(*simulation.claims_at(2, 2), realm));
    CHECK_FALSE(Simulation::claims(*simulation.claims_at(2, 2), enemy));  // still there in strength, but beaten
    CHECK(simulation.wars().size() == 1);  // and the war remembered
    WAR_FADE = 1.0;
    simulation.count_lands();
    CHECK(simulation.wars().empty());  // its kills forgotten, the war is over
    simulation.count_lands();
    CHECK(Simulation::claims(*simulation.claims_at(2, 2), enemy));  // and the land may be fought for again
}

TEST_CASE("a grazer may attack a foe within reach, at half the base force, and makes no meal of it") {
    Simulation simulation = world();
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 5);
    Bitzkey& foe = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 6, 5);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 6);
    Bitzkey& hunter = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 4, 5);
    simulation.index_cells();
    CHECK_FALSE(simulation.preys_on(grazer, foe));
    grazer.known.push_back(Acquaintance{foe.identifier, -0.9, 0});
    REQUIRE(simulation.is_foe(grazer, foe));
    CHECK(simulation.preys_on(grazer, foe));  // a foe, it may strike
    CHECK_FALSE(simulation.preys_on(grazer, stranger));  // not one it holds nothing against
    CHECK(simulation.sense(grazer).situation.prey == &foe);
    // Weak: half the base force of a hunter its like
    Bitzkey twin = grazer;
    twin.species = Species::Omnivore;
    const double weapons = 1 + 0.75 * Simulation::armed(grazer), alike = 1 + 0.75 * Simulation::armed(twin);
    CHECK(Simulation::damage(grazer, foe) / weapons == doctest::Approx(GRAZER_FORCE * Simulation::damage(twin, foe) / alike));
    CHECK(Simulation::damage(grazer, hunter, true) > Simulation::damage(grazer, hunter));  // but not in defence
    const double hunger = grazer.hunger, health = foe.health;
    simulation.attack(grazer, foe);
    CHECK(foe.health < health);
    CHECK(grazer.hunger >= hunger);  // no meal of it
}

TEST_CASE("lands, groups and wars are saved with the world and loaded back") {
    SmallLands lands;
    Simulation simulation = world(24);
    const Dna red = encode_dna(Species::Omnivore, {{"size", 3}});
    for (const auto& [x, y] : {std::pair{2, 2}, std::pair{3, 2}, std::pair{2, 3}}) simulation.add_agent(red, x, y);
    simulation.index_cells();
    simulation.count_lands();
    simulation.living().front()->mark = PrestigeMark;
    const auto loaded = WorldFile::from_bytes(WorldFile::bytes(simulation));
    CHECK(loaded->realms().size() == simulation.realms().size());
    CHECK(loaded->land_patch() == simulation.land_patch());
    CHECK(loaded->wars() == simulation.wars());
    CHECK(Simulation::claims(*loaded->claims_at(2, 2), loaded->living().front()->realm));
    CHECK(loaded->realms().begin()->second.patches == simulation.realms().begin()->second.patches);
    CHECK(loaded->living().front()->mark == PrestigeMark);
}

TEST_CASE("an animal senses its standout, is at ease near it, and is glad to be held a friend") {
    Simulation simulation = world();
    Bitzkey& follower = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& esteemed = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 6);
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 4, 5);
    simulation.index_cells();
    Simulation::Sensed alone = simulation.sense(follower);
    CHECK(alone.senses[SenseStandoutEsteem] == 0.0);  // none esteemed above none
    follower.known.push_back(Acquaintance{esteemed.identifier, 0.8, 0});
    follower.known.push_back(Acquaintance{stranger.identifier, 0.2, 0});
    esteemed.known.push_back(Acquaintance{follower.identifier, 0.9, 0});
    Simulation::Sensed sensed = simulation.sense(follower);
    CHECK(sensed.senses[SenseStandoutEsteem] == doctest::Approx(0.8));  // the one it esteems most
    CHECK(sensed.senses[SenseStandoutCloseness] > 0.0);
    CHECK(sensed.senses[SenseStandoutEast] > 0.0);
    CHECK(sensed.senses[SenseStandoutSouth] > 0.0);
    CHECK(sensed.situation.admired == doctest::Approx(1.0 / 3));  // one about it holds it a friend
    CHECK(simulation.comfort(follower, sensed.situation) > simulation.comfort(follower, alone.situation));
}

TEST_CASE("hawking: a deal made with one that heard the owner call from afar and came is hawked, and taught once; one already beside is not") {
    for (const bool came : {true, false}) {
        Simulation simulation = world();
        Bitzkey& trader = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
        Bitzkey& owner = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
        simulation.index_cells();
        for (Bitzkey* one : {&trader, &owner}) {
            for (int trait : {Aggression, Dominance, Empathy}) one->mind[trait] = 0.0;
            one->mind[Intellect] = 7.0;
            one->mind[Sociability] = TRAIT_MAX;
            one->mind[Curiosity] = TRAIT_MAX;
        }
        trader.weapon = StoneAxe;
        owner.armour = WoodArmour;
        owner.mind[Aggression] = 7.0;
        const int now = simulation.turn();
        owner.hawk_call_turn = owner.voiced_turn = now;  // it called, holding its armour
        owner.habits.push_back(Bitzkey::CallHabit{{}, {2, 1, -1}});
        if (came) {  // the trader heard it from four away and moved
            trader.hawk_to = owner.identifier;
            trader.hawk_deed = GoEast;
            trader.hawk_move_turn = now;
            trader.hawk_far = 4;
        }
        simulation.offer(trader, owner, ArmourPossession, WeaponPossession);
        REQUIRE(trader.last_action == "traded");
        const auto trades = simulation.trades_so_far();
        REQUIRE(!trades.empty());
        CHECK(trades.back().hawked == came);
        CHECK(owner.hawked_sales == (came ? 1 : 0));
        CHECK(trader.hawked_buys == (came ? 1 : 0));
        if (!came) continue;
        CHECK(trades.back().hawk_call == 2);
        CHECK(trades.back().hawk_far == 4);
        CHECK(owner.sold_said);
        CHECK(owner.sold_gain > 0.0);
        simulation.settle_call(owner);
        simulation.settle_call(trader);
        CHECK(owner.sold_taught_turn == now);
        CHECK(trader.bought_taught_turn == now);
    }
}

TEST_CASE("wooing: a mating with one that heard the caller from afar, ready, and came is wooed, and taught once; one already beside is not") {
    for (const bool came : {true, false}) {
        Simulation simulation = world();
        Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 5);
        Bitzkey& comer = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 6);
        simulation.index_cells();
        const int now = simulation.turn();
        caller.woo_call_turn = caller.voiced_turn = now;  // it called, ready to breed
        caller.habits.push_back(Bitzkey::CallHabit{{}, {3, 0, -1}});
        if (came) {  // the other heard it from five away and moved
            comer.woo_to = caller.identifier;
            comer.woo_deed = GoNorth;
            comer.woo_move_turn = now;
            comer.woo_far = 5;
        }
        simulation.breed(comer, caller);
        CHECK(caller.matings == 1);
        CHECK(comer.matings == 1);
        CHECK(caller.wooed_count == (came ? 1 : 0));
        CHECK(comer.came_count == (came ? 1 : 0));
        CHECK(comer.wooed_count == 0);  // the comer did not call
        if (!came) continue;
        CHECK(caller.wooed_said);
        CHECK(caller.woo_calls[3] == 1);
        CHECK(caller.wooed_far_total == 5);
        CHECK(comer.woo_to == -1);
        simulation.settle_call(caller);
        simulation.settle_call(comer);
        CHECK(caller.wooed_taught_turn == now);
        CHECK(comer.came_taught_turn == now);
    }
}

TEST_CASE("concept-words: coined from a call made, kept and said again, taken once by another, held by intellect, and the idea on its mind") {
    Simulation simulation = world();
    Bitzkey& one = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& other = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    for (Bitzkey* each : {&one, &other}) {
        each->mind[Intellect] = 7.0;
        each->mind[Sociability] = TRAIT_MAX;
    }
    // Concept-words: coined from the call made this turn, kept, and taken by one trusted.
    const int now = simulation.turn();
    one.call = FirstCall + 2;
    one.sounds = {1, -1};
    one.call_turn = now;
    const auto word = simulation.concept_word(one, SiteFires);
    REQUIRE(word.has_value());
    CHECK(word->thing == SiteFires);
    REQUIRE(one.concepts.size() == 1);
    one.call = Silent;
    CHECK(simulation.concept_word(one, SiteFires)->call == FirstCall + 2);  // held now, said again though silent
    CHECK(!simulation.concept_word(one, SiteRoads).has_value());  // silent and holding none: nothing
    CHECK(Simulation::take_concept(other, *word, 0.5));
    CHECK(!Simulation::take_concept(other, *word, 0.5));  // held already
    CHECK(Simulation::concepts_capacity(other) == static_cast<int>(std::lround(CONCEPTS_SIZE * 8.0)));
    one.project_aim = SiteFires;
    CHECK(Simulation::concept_on_mind(one) == SiteFires);
    one.project_aim = -1;
    one.values[GloryValue] = 2.0;
    CHECK(Simulation::concept_on_mind(one) == PROJECT_AIMS + GloryValue);
}

TEST_CASE("influence: deafened senses hear nothing; a call that moved a hearer is credited to its caller, capped, and DEAF hears none") {
    Senses heard{};
    heard.fill(0.5);
    const Senses deaf = Simulation::deafened(heard);
    CHECK(deaf[static_cast<std::size_t>(SenseHeardCall)] == 0.0);
    CHECK(deaf[static_cast<std::size_t>(utterance_sense(0, 0))] == 0.0);
    CHECK(deaf[static_cast<std::size_t>(SenseMeant + Meant)] == 0.0);
    CHECK(deaf[static_cast<std::size_t>(SenseNamed + Named)] == 0.0);
    CHECK(deaf[static_cast<std::size_t>(SenseMeantDeed)] == 0.0);
    CHECK(deaf[static_cast<std::size_t>(utterance2_sense(0, 0))] == 0.0);
    CHECK(deaf[static_cast<std::size_t>(SenseMemory)] == 0.5);  // memory kept: only this turn's hearing is taken out
    CHECK(deaf[static_cast<std::size_t>(SenseGoal)] == 0.5);
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    caller.mind[Sociability] = TRAIT_MAX;
    const int now = simulation.turn();
    hearer.has_last_senses = true;
    hearer.call_heeded = caller.identifier;
    hearer.chosen_turn = hearer.influence_turn = now - 1;
    hearer.influence_given = 0.4;
    caller.reward = 0.0;
    simulation.credit_callers({&caller, &hearer}, {0.0, 0.0});
    CHECK(caller.influence_hearers == 1);
    CHECK(caller.influence_credit == doctest::Approx(0.4));
    CHECK(caller.reward == doctest::Approx(INFLUENCE_JOY * 0.4 * SOCIAL_SCALE * (0.5 + hearer.feeling(Sociability)) * (0.5 + caller.feeling(Sociability)) * (0.5 + hearer.intelligence()) * (0.5 + caller.intelligence()) * caller.value(TalkValue)));
    CHECK(simulation.influence_tally()[static_cast<std::size_t>(Species::Omnivore)].moved == 1);
    hearer.influence_turn = now - 5;  // a choice it made before: nothing
    simulation.credit_callers({&caller, &hearer}, {0.0, 0.0});
    CHECK(caller.influence_credit == 0.0);
    // DEAF: a call made last turn is heard by none.
    caller.call = FirstCall;
    caller.call_turn = now - 1;
    DEAF = 1;
    simulation.reindex_callers();
    CHECK(simulation.callers_heard() == 0);
    DEAF = 0;
    simulation.reindex_callers();
    CHECK(simulation.callers_heard() == 1);
}

TEST_CASE("terrain: a ridge or thicket between hides a square, one into it or beside is seen, and one on a ridge sees over") {
    Simulation simulation = world();
    Bitzkey& seer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 2, 5);
    simulation.index_cells();
    CHECK(simulation.in_view(seer, 8, 5));
    simulation.set_relief(5, 5, 2);
    CHECK_FALSE(simulation.in_view(seer, 8, 5));
    CHECK(simulation.in_view(seer, 5, 5));
    CHECK(simulation.in_view(seer, 3, 5));
    CHECK(simulation.in_view(seer, 8, 8));
    simulation.set_relief(2, 5, 1);
    CHECK(simulation.in_view(seer, 8, 5));
    LINE_OF_SIGHT = 0;
    simulation.set_relief(2, 5, 0);
    CHECK(simulation.in_view(seer, 8, 5));
    LINE_OF_SIGHT = 1;
}

TEST_CASE("terrain: a pile behind a thicket is unseen, and a told place is sensed and sought though unseen") {
    Simulation simulation = world();
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 2, 5);
    simulation.index_cells();
    simulation.set_relief(4, 5, 2);
    simulation.add_to_pile(6, 5, FruitPile, 5);
    CHECK_FALSE(simulation.in_view(hearer, 6, 5));
    hearer.told_kind = FruitPile;
    hearer.told_x = 6;
    hearer.told_y = 5;
    hearer.told_until = simulation.turn() + 3;
    CHECK(simulation.told_pile(hearer, FruitPile) == std::optional<Cell>(Cell{6, 5}));
    CHECK_FALSE(simulation.told_pile(hearer, MeatPile));
    hearer.told_until = simulation.turn() - 1;
    CHECK_FALSE(simulation.told_pile(hearer, FruitPile));
}

TEST_CASE("windfalls fall only deep in a thicket, and none with no thicket") {
    Simulation simulation = world();
    const double days = WINDFALL_DAYS;
    WINDFALL_DAYS = 0.001;  // one every turn
    simulation.take_turn();
    CHECK(simulation.windfalls_lying() == 0);
    for (int y = 4; y <= 6; ++y) {
        for (int x = 4; x <= 6; ++x) simulation.set_relief(x, y, 2);
    }
    simulation.set_relief(9, 9, 2);
    simulation.take_turn();
    CHECK(simulation.windfalls_lying() == 1);
    CHECK(simulation.pile_at(5, 5, FruitPile) + simulation.pile_at(5, 5, MeatPile) > 0);
    CHECK(simulation.pile_at(9, 9, FruitPile) + simulation.pile_at(9, 9, MeatPile) == 0);
    WINDFALL_DAYS = days;
}

TEST_CASE("following a told place: arriving, the pile gone first and forgetting are each tallied, with how near it came") {
    Simulation simulation = world();
    Bitzkey& comer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 2, 5);
    Bitzkey& loser = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 2, 8);
    Bitzkey& forgetter = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 2, 10);
    simulation.index_cells();
    simulation.add_to_pile(8, 5, FruitPile, 5);
    simulation.add_to_pile(9, 10, FruitPile, 5);
    for (Bitzkey* hearer : {&comer, &loser, &forgetter}) {
        hearer->told_kind = FruitPile;
        hearer->told_until = simulation.turn() + 3;
        hearer->told_closest = hearer->told_from = 6;
    }
    comer.told_x = 8;
    comer.told_y = 5;
    loser.told_x = 8;
    loser.told_y = 8;  // no pile there
    forgetter.told_x = 9;
    forgetter.told_y = 10;
    forgetter.told_until = simulation.turn() - 1;
    comer.x = 7;
    simulation.settle_told();
    const Simulation::FollowTally& tally = simulation.follow_tally();
    CHECK(tally.ended == 3);
    CHECK(tally.arrived == 1);
    CHECK(tally.gone_first == 1);
    CHECK(tally.lapsed == 1);
    CHECK(tally.came_nearer == 1);
    CHECK(tally.from_steps == 18);
    CHECK(tally.closest_steps == 13);
    CHECK(comer.told_from == -1);
    simulation.settle_told();
    CHECK(tally.ended == 3);
}

TEST_CASE("order agreement: a hearer's agreement with its habit of hearing is credited to its caller it heard, felt and taught, either way") {
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    caller.mind[Sociability] = TRAIT_MAX;
    const int now = simulation.turn();
    hearer.has_last_senses = true;
    hearer.call_heeded = caller.identifier;
    hearer.chosen_turn = hearer.order_turn = now - 1;
    hearer.order_from = caller.identifier;
    hearer.order_agreed = -0.5;  // said against the way it is used to hearing
    caller.reward = 0.0;
    simulation.credit_callers({&caller, &hearer}, {0.0, 0.0});
    CHECK(caller.order_hearers == 1);
    CHECK(caller.order_credit == doctest::Approx(-0.5));
    CHECK(caller.reward == doctest::Approx(ORDER_JOY * -0.5 * SOCIAL_SCALE * (0.5 + hearer.feeling(Sociability)) * (0.5 + caller.feeling(Sociability)) * (0.5 + hearer.intelligence()) * (0.5 + caller.intelligence()) * caller.value(TalkValue)));
    hearer.order_from = caller.identifier + 1;  // heard from another: nothing to this one
    simulation.credit_callers({&caller, &hearer}, {0.0, 0.0});
    CHECK(caller.order_credit == 0.0);
}

TEST_CASE("messages: units said so far are sensed, heard units are known by kind, scrambled keeps the length and drops the words, reversed turns them about") {
    std::array<MessageUnit, MAX_UNITS> units{};
    units[0] = MessageUnit{UnitSound + 2, FirstCall + 2, {-1, -1}};
    units[1] = MessageUnit{UnitThing, FirstCall + 1, {3, -1}};
    Senses senses{};
    const Senses said = Simulation::with_said(senses, units, 2);
    CHECK(said[static_cast<std::size_t>(said_sense(0, UnitSound + 2 - 1))] == 1.0);
    CHECK(said[static_cast<std::size_t>(said_sense(1, UnitThing - 1))] == 1.0);
    CHECK(Simulation::with_said(senses, units, 1)[static_cast<std::size_t>(said_sense(1, UnitThing - 1))] == 0.0);
    Simulation simulation = world();
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    caller.units = units;
    caller.unit_count = 2;
    hearer.lexicon.push_back(LexiconWord{FirstCall + 1, {3, -1}, SenseGrassCloseness, 0.5, 0});
    Senses heard{};
    Simulation::hear_units(hearer, caller, heard);
    CHECK(heard[static_cast<std::size_t>(heard_unit_sense(0, 2))] == 1.0);  // the third sound
    CHECK(heard[static_cast<std::size_t>(heard_unit_sense(1, 1))] == 1.0);  // its first sound
    CHECK(heard[static_cast<std::size_t>(heard_unit_sense(1, UnitThing - 1))] == 1.0);  // known as a thing-word
    CHECK(heard[static_cast<std::size_t>(heard_unit_sense(0, UnitThing - 1))] == 0.0);
    const Senses turned = Simulation::reversed_units(heard, 2);
    CHECK(turned[static_cast<std::size_t>(heard_unit_sense(0, UnitThing - 1))] == 1.0);
    CHECK(turned[static_cast<std::size_t>(heard_unit_sense(1, 2))] == 1.0);
    heard[static_cast<std::size_t>(SenseMeant + Meant)] = 1.0;
    heard[static_cast<std::size_t>(utterance_sense(0, 1))] = 1.0;
    const Senses mixed = Simulation::scrambled(heard, 12345);
    CHECK(mixed[static_cast<std::size_t>(SenseMeant + Meant)] == 0.0);
    int place0 = 0, units_heard = 0, sounds_heard = 0;
    for (int sound = 0; sound < CALL_COUNT; ++sound) sounds_heard += mixed[static_cast<std::size_t>(utterance_sense(0, sound))] != 0.0;
    for (int place = 0; place < MAX_UNITS; ++place) {
        int here = 0;
        for (int kind = 0; kind < UNIT_KINDS; ++kind) here += mixed[static_cast<std::size_t>(heard_unit_sense(place, kind))] != 0.0;
        units_heard += here > 0;
        if (place == 0) place0 = here;
    }
    CHECK(sounds_heard == 1);  // the same length
    CHECK(units_heard == 2);
    CHECK(place0 == 1);  // a sound, known as no word
    CHECK(OUTPUTS[static_cast<std::size_t>(unit_output(UnitConcept))] == "unit_concept_word");
    CHECK(SENSES[static_cast<std::size_t>(heard_unit_sense(3, UnitConcept - 1))] == "heard_unit_4_concept_word");
}

TEST_CASE("values: inherited from both parents and mutated a little, taught by a trusted teller, and scaling the joys they name") {
    Simulation simulation = world();
    Bitzkey& mother = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& father = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    Bitzkey& child = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 7, 5);
    simulation.index_cells();
    CHECK(child.value(TradeValue) == 1.0);  // the first all hold 1
    mother.values.fill(2.0);
    father.values.fill(0.0);
    mother.taught.fill(0.4);
    simulation.inherit_values(child, mother, &father);
    for (int kind = 0; kind < VALUE_KINDS; ++kind) {
        CHECK(child.values[static_cast<std::size_t>(kind)] == doctest::Approx(1.0).epsilon(VALUE_MUTATION + 1e-9));
        CHECK(child.taught[static_cast<std::size_t>(kind)] == doctest::Approx(VALUE_INHERIT * 0.4));
    }
    // Taught: VALUE_TEACH of the way toward the teller's, times trust and its teachable value.
    child.values.fill(1.0);
    child.taught.fill(0.0);
    std::array<double, VALUE_KINDS> shown{};
    shown.fill(2.0);
    Simulation::teach_values(child, shown, 1.0);
    CHECK(child.taught[GloryValue] == doctest::Approx(VALUE_TEACH));
    CHECK(child.value(GloryValue) == doctest::Approx(1.0 + VALUE_TEACH));
    CHECK(child.value_lessons == 1);
    Simulation::teach_values(child, shown, 0.0);  // from one it does not trust, nothing
    CHECK(child.value_lessons == 1);
    // A joy scaled by its value: trade joy twice over for one that values trade at 2.
    Bitzkey& trader = mother;
    Bitzkey& owner = father;
    for (Bitzkey* one : {&trader, &owner}) {
        for (int trait : {Aggression, Dominance, Empathy, Sociability}) one->mind[trait] = 0.0;
        one->mind[Intellect] = 7.0;
        one->values.fill(1.0);
        one->taught.fill(0.0);
        one->reward = 0.0;
    }
    owner.values[TradeValue] = 2.0;
    trader.weapon = StoneAxe;
    owner.armour = WoodArmour;
    owner.mind[Aggression] = 7.0;
    simulation.offer(trader, owner, ArmourPossession, WeaponPossession);
    REQUIRE(trader.last_action == "traded");
    CHECK(owner.reward - trader.reward == doctest::Approx(TRADE_JOY));  // its trade joy twice over
}

TEST_CASE("an offer is weighed by both: a deal that seems a gain to each is made, one that doesn't refused") {
    Simulation simulation = world();
    Bitzkey& trader = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& owner = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    for (Bitzkey* one : {&trader, &owner}) {
        for (int trait : {Aggression, Dominance, Empathy, Sociability}) one->mind[trait] = 0.0;
        one->mind[Intellect] = 7.0;  // the sharpest misjudge nothing
    }
    trader.weapon = StoneAxe;     // worth 0.5 to the meek trader
    owner.armour = WoodArmour;    // worth 1 to either
    owner.mind[Aggression] = 7.0; // the axe worth 1.5 to the fierce owner
    const Simulation::Sensed sensed = simulation.sense(trader);
    CHECK(sensed.situation.trade_with == &owner);
    CHECK(sensed.situation.wanted == ArmourPossession);
    CHECK(sensed.situation.offered == WeaponPossession);
    simulation.offer(trader, owner, ArmourPossession, WeaponPossession);
    CHECK(trader.last_action == "traded");
    CHECK((trader.armour == WoodArmour && trader.weapon == NoWeapon));
    CHECK((owner.weapon == StoneAxe && owner.armour == NoArmour));
    CHECK(simulation.regard_for(owner, trader) > 0.0);  // a kindness both ways
    CHECK(simulation.regard_for(trader, owner) > 0.0);
    CHECK((trader.reward >= TRADE_JOY && owner.reward >= TRADE_JOY));  // trade joy, to both

    owner.mind[Aggression] = 0.0;  // the axe now worth 0.5 to the owner, less than the armour it would give up
    owner.armour = WoodArmour;
    owner.weapon = NoWeapon;
    trader.weapon = StoneAxe;
    trader.armour = NoArmour;
    simulation.offer(trader, owner, ArmourPossession, WeaponPossession);
    CHECK(trader.last_action == "was refused");
    CHECK((trader.weapon == StoneAxe && owner.armour == WoodArmour));

    owner.hunger = 100.0;  // food: a hungry owner takes a portion for its armour
    trader.carried_meat = 1;
    simulation.offer(trader, owner, ArmourPossession, MeatGood);
    CHECK(trader.last_action == "traded");
    CHECK((owner.carried_meat == 1 && trader.carried_meat == 0 && trader.armour == WoodArmour));

    // A dull owner may be talked into a deal that truly costs it: no joy, and it thinks the worse of the trader.
    CHECK(Simulation::trade_bias(7, 2) == Simulation::trade_bias(7, 2));  // its misjudgement, the same each time
    CHECK(Simulation::trade_bias(7, 2) != Simulation::trade_bias(7, 3));
    CHECK(Simulation::trade_bias(7, 2) == doctest::Approx(0.9222179767494598).epsilon(1e-15));  // as the Python version's
    owner.mind[Intellect] = 0.0;
    owner.hunger = 0.0;
    owner.carried_meat = 0;
    owner.armour = WoodArmour;
    trader.armour = NoArmour;
    trader.carried_fruit = 1;  // a little fruit, worth less than armour to a sated owner
    const double regard = simulation.regard_for(owner, trader), joy = owner.reward;
    const double misjudge = TRADE_MISJUDGE;
    TRADE_MISJUDGE = 2.0;  // badly, so it is soon talked into it
    bool cheated = false;
    for (int tries = 0; tries < 200 && !cheated; ++tries) {  // until its misjudgement lets it through
        simulation.offer(trader, owner, ArmourPossession, FruitGood);
        cheated = trader.last_action == "traded";
    }
    TRADE_MISJUDGE = misjudge;
    REQUIRE(cheated);
    CHECK(owner.reward == joy);
    CHECK(simulation.regard_for(owner, trader) < regard);
}

TEST_CASE("a leader is recognised by those who hold it their standout, and its followers defer, rally and defend it") {
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Omnivore, {{"size", 3}});
    Bitzkey& head = simulation.add_agent(dna, 10, 10);
    std::vector<Bitzkey*> band;
    for (int index = 0; index < LEADER_FOLLOWERS; ++index) band.push_back(&simulation.add_agent(dna, 11 + index % 3, 9 + index / 3));
    simulation.index_cells();
    for (Bitzkey* one : band) one->standout = head.identifier;
    simulation.recognise_leaders();
    CHECK(head.leader);
    CHECK(head.followers == LEADER_FOLLOWERS);
    for (const Bitzkey* one : band) CHECK(Simulation::follows(*one, head));
    CHECK(simulation.leader_in_sight(*band[0]));
    CHECK(simulation.nerve(*band[0], nullptr) == doctest::Approx(1 - LEADER_RALLY));

    Bitzkey& owner = *band[0];
    owner.mind[Aggression] = owner.mind[Dominance] = 7.0;  // fierce, it would fight anyone else
    owner.weapon = StoneAxe;
    simulation.demand(head, owner, WeaponPossession);
    CHECK(head.last_action == "was yielded");
    CHECK(head.weapon == StoneAxe);

    for (int index = 0; index + 2 < LEADER_FOLLOWERS; ++index) band[static_cast<std::size_t>(index)]->standout = -1;
    simulation.recognise_leaders();  // fewer than half as many: no longer
    CHECK(head.followers == 2);
    CHECK_FALSE(head.leader);
    for (Bitzkey* one : band) one->standout = head.identifier;
    simulation.recognise_leaders();
    CHECK(head.leader);

    Bitzkey& foe = simulation.add_agent(encode_dna(Species::Predator, {{"size", 3}}), 10, 9);
    simulation.index_cells();
    simulation.struck(head, foe);  // its followers close by come to its defence
    CHECK(band[0]->herd_assailant == std::optional<int>(foe.identifier));
}

TEST_CASE("a guest is welcome in a friend's land and contests none of it; in a foe's land an animal is drawn to stay") {
    SmallLands lands;
    Simulation simulation = world(24);
    const Dna red = encode_dna(Species::Omnivore, {{"size", 3}});
    const Dna blue = flipped(red, std::uint64_t{0xFFFF0000} << 32);
    std::vector<Bitzkey*> hosts, guests;
    for (const auto& [x, y] : {std::pair{2, 2}, std::pair{3, 2}, std::pair{2, 3}}) hosts.push_back(&simulation.add_agent(red, x, y));
    for (const auto& [x, y] : {std::pair{18, 18}, std::pair{19, 18}, std::pair{18, 19}}) guests.push_back(&simulation.add_agent(blue, x, y));
    simulation.index_cells();
    simulation.count_lands();  // each group claims where it stands
    const int host = hosts[0]->realm, guest = guests[0]->realm;
    REQUIRE((host >= 0 && guest >= 0 && host != guest));
    for (std::size_t index = 0; index < guests.size(); ++index) {  // all of them into the host's land
        guests[index]->x = 4 + static_cast<int>(index);
        guests[index]->y = 4;
    }
    simulation.index_cells();
    CHECK(simulation.trespassing(*guests[0]));
    for (Bitzkey* one : hosts) one->factions.push_back(Faction{body_word(blue), 0.9, 0});  // the hosts think well of the guests' colour
    simulation.count_welcomes();
    CHECK(simulation.welcomed(host, guest));
    CHECK_FALSE(simulation.trespassing(*guests[0]));
    simulation.count_lands();
    const LandClaims* land = simulation.claims_at(2, 2);
    REQUIRE(land);
    CHECK(Simulation::claims(*land, host));
    CHECK_FALSE(Simulation::claims(*land, guest));  // guests contest none of their host's land

    guests[0]->factions.push_back(Faction{body_word(red), -0.8, 0});  // one dislikes its hosts, and uninvited it would stay
    for (Bitzkey* one : hosts) one->factions.back().regard = 0.0;
    simulation.count_welcomes();
    CHECK_FALSE(simulation.welcomed(host, guest));
    const Simulation::Sensed sensed = simulation.sense(*guests[0]);
    CHECK(sensed.senses[SenseLandOwnerRegard] == doctest::Approx(-0.8));
    CHECK(sensed.situation.ambition == doctest::Approx(Simulation::ambition(*guests[0], -0.8, false)));  // by its temperament
    CHECK(sensed.situation.ambition != 0.0);
    simulation.count_lands();
    CHECK(Simulation::claims(*simulation.claims_at(2, 2), guest));  // unwelcome, they contest it
}

TEST_CASE("a call that helps pays its caller: joy for one of its kind that got away or, hungry, ate, and regard from it") {
    const double payoff = CALL_PAYOFF, heeded = HEEDED_REGARD;  // none by default
    CALL_PAYOFF = 0.2;
    HEEDED_REGARD = 0.05;
    Simulation simulation = world();
    const Dna dna = encode_dna(Species::Grazer, {{"size", 1}});
    Bitzkey& caller = simulation.add_agent(dna, 5, 5);
    Bitzkey& listener = simulation.add_agent(dna, 6, 5);
    simulation.index_cells();
    simulation.advance();  // a turn begun
    const int turn = simulation.turn();
    listener.heard_from = caller.identifier;  // it heard the caller's second call last time, a hunter in sight
    listener.heard_call = FirstCall + 1;
    listener.heard_turn = turn - 1;
    listener.heard_danger = true;
    listener.struck_turn = -1;  // and was not struck since
    const double joy = caller.reward;
    std::map<int, int> paid;
    simulation.pay_callers(listener, Simulation::Situation{}, paid);
    CHECK(caller.reward > joy);
    CHECK(simulation.regard_for(listener, caller) > 0.0);
    CHECK(simulation.call_payoffs()[static_cast<std::size_t>(Species::Grazer)][1][0] == 1);
    CHECK(listener.heard_from == -1);  // it heard nothing this time

    listener.heard_from = caller.identifier;  // struck after hearing: no payoff
    listener.heard_turn = turn - 1;
    listener.heard_danger = true;
    listener.struck_turn = turn;
    const double before = caller.reward;
    simulation.pay_callers(listener, Simulation::Situation{}, paid);
    CHECK(caller.reward == before);
    CALL_PAYOFF = payoff;
    HEEDED_REGARD = heeded;
}

TEST_CASE("the hard would impose themselves on a foe's land, the soft are at ease as a friend's guests") {
    Simulation simulation = world();
    const Bitzkey& hard = simulation.add_agent(encode_dna(Species::Grazer, {{"aggression", 7}, {"dominance", 7}, {"fear", 0}, {"empathy", 0}, {"sociability", 0}, {"tolerance", 0}}), 1, 1);
    const Bitzkey& soft = simulation.add_agent(encode_dna(Species::Grazer, {{"aggression", 0}, {"dominance", 0}, {"fear", 7}, {"empathy", 7}, {"sociability", 7}, {"tolerance", 7}}), 3, 3);
    CHECK(Simulation::ambition(hard, -1.0, false) == doctest::Approx(2.0));  // a foe's land: drawn to it
    CHECK(Simulation::ambition(soft, -1.0, false) == doctest::Approx(-1.0));  // uneasy there
    CHECK(Simulation::ambition(soft, 1.0, true) == doctest::Approx(2.0));  // at ease as a friend's guest
    CHECK(Simulation::ambition(hard, 1.0, true) == doctest::Approx(0.0));
    CHECK(Simulation::ambition(soft, 1.0, false) == doctest::Approx(-1.0));  // uninvited, uneasy all the same
}

TEST_CASE("a bow is made of two wood and a worn hide, the stone axe kept; it shoots its uses, and hits teach, please and are respected") {
    Simulation simulation = world();
    Bitzkey& archer = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}, {"patience", 7}, {"intellect", 7}, {"fear", 0}}), 5, 5);
    archer.weapon = StoneAxe;
    archer.carried_wood = 3;
    archer.hide = 2;
    archer.crafts = 1 << (MakeBow - MakeBoneAxe);
    archer.craft_tries[MakeBow - MakeBoneAxe] = CRAFT_TRIES - 1;
    simulation.make_gear(archer, MakeBow);
    CHECK(archer.bow_uses == BOW_USES);
    CHECK(archer.carried_wood == 1);  // two spent
    CHECK(archer.hide == 0);          // and the hide
    CHECK(archer.weapon == StoneAxe); // the axe kept
    CHECK(Simulation::hit_chance(archer, 1) > Simulation::hit_chance(archer, archer.sight));  // harder at the edge of sight

    Bitzkey& plant = simulation.add_agent(encode_dna(Species::Plant, {{"size", 3}}), 7, 5);
    const Bitzkey& onlooker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 6);
    simulation.index_cells();
    const double health = plant.health, skill = simulation.skill_held(onlooker, archer);
    for (int shot = 0; shot < BOW_USES; ++shot) simulation.shoot(archer, plant, true);
    CHECK(archer.bow_uses == 0);  // spent
    CHECK(archer.archery == doctest::Approx(1 - std::pow(1 - ARCHERY_LEARNING, BOW_USES)));  // every shot taught
    CHECK(plant.health == health);  // practice harms nothing
    CHECK(simulation.skill_held(onlooker, archer) > skill);  // its hits were seen

    Bitzkey& prey = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 1}}), 5, 7);
    simulation.index_cells();
    archer.archery = 1.0;
    const double before = prey.health;
    for (int shot = 0; shot < 20 && prey.health == before; ++shot) {
        archer.bow_uses = 1;
        simulation.shoot(archer, prey, false);
    }
    CHECK(prey.health < before);  // struck from two steps off
}

TEST_CASE("a tutor gives one of its kind beside it a lesson: a recipe it lacks, then archery, then a try nearer mastery") {
    Simulation simulation = world();
    Bitzkey& tutor = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& pupil = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    const int club = MakeClub - MakeBoneAxe;
    const auto lesson = [&](const Bitzkey& to) { return Simulation::lesson_for(tutor, to, simulation.turn()); };
    CHECK(lesson(pupil) == -1);  // nothing worth teaching
    tutor.crafts = 1 << club;
    tutor.archery = 0.5;
    CHECK(lesson(pupil) == CRAFT_COUNT);  // a club it hasn't mastered isn't worth teaching; archery is
    tutor.craft_tries[static_cast<std::size_t>(club)] = CRAFT_TRIES;  // mastered
    CHECK(lesson(pupil) == club);
    const double hunger = tutor.hunger, joy = tutor.reward;
    const double practice = TUTOR_PRACTICE;
    TUTOR_PRACTICE = 1.0;  // a lesson as good as a try, to count
    simulation.tutor(tutor, pupil, club);
    CHECK((pupil.crafts >> club & 1) != 0);  // the recipe, now known
    CHECK(pupil.craft_source[static_cast<std::size_t>(club)] == 5);
    CHECK(pupil.craft_tries[static_cast<std::size_t>(club)] == 1);
    CHECK(tutor.hunger == doctest::Approx(hunger + TUTOR_COST));
    CHECK(tutor.reward > joy);
    CHECK(simulation.regard_for(pupil, tutor) > 0.0);
    CHECK(lesson(pupil) == -1);  // a lesson a day at most
    pupil.tutored_turn = simulation.turn() - DAY_LENGTH;
    CHECK(lesson(pupil) == CRAFT_COUNT);  // a day on, archery, as it shoots the better
    TUTOR_PRACTICE = 0.5;
    simulation.tutor(tutor, pupil, CRAFT_COUNT);
    CHECK(pupil.archery == doctest::Approx(0.5 * ARCHERY_LEARNING));  // half a shot's lesson
    TUTOR_PRACTICE = 0.0;
    pupil.archery = 0.5;
    pupil.tutored_turn = -1;
    CHECK(lesson(pupil) == club);  // then a try nearer mastery, which a worthless lesson never gives
    simulation.tutor(tutor, pupil, club);
    CHECK(pupil.craft_tries[static_cast<std::size_t>(club)] == 1);
    TUTOR_PRACTICE = practice;
    Bitzkey& stranger = simulation.add_agent(encode_dna(Species::Grazer, {{"size", 3}}), 5, 6);
    CHECK(lesson(stranger) == -1);  // not of its kind
}


TEST_CASE("a world parted into tiles unfolds the same side by side as one tile at a time, none touching beyond its tile's reach") {
    const auto unfold = [](bool one_by_one) {
        Simulation::tiles_one_by_one = one_by_one;
        Simulation simulation(120, 60, 900, std::optional<std::uint64_t>(11));
        std::vector<std::uint64_t> digests;
        for (int turn = 0; turn < 120; ++turn) {
            simulation.advance();
            digests.push_back(simulation.digest());
        }
        return digests;
    };
    Simulation::guard_claims = true;
    Simulation::claim_breaches = 0;
    const std::vector<std::uint64_t> side_by_side = unfold(false), again = unfold(false), one_by_one = unfold(true);
    Simulation::guard_claims = false;
    Simulation::tiles_one_by_one = false;
    CHECK(side_by_side == one_by_one);
    CHECK(side_by_side == again);
    CHECK(Simulation::claim_breaches.load() == 0);
}

TEST_CASE("outside foresight: a brain learns how near it will next sense a hunter, prey and meat, no reward needed") {
    CHECK(OUTPUTS[OUTSIDE + OutsideThreat] == "foresee_threat");
    CHECK(OUTPUTS[OUTSIDE + OutsideCarrion] == "foresee_carrion");
    CHECK_FALSE(later_sound(OUTSIDE));  // not a call's sound
    CHECK(later_sound(OUTSIDE - 1));
    Simulation simulation = world(30);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    simulation.index_cells();
    REQUIRE(grazer.brain);
    grazer.mind[Intellect] = 7.0;
    grazer.last_senses = simulation.sense(grazer).senses;
    grazer.has_last_senses = true;
    grazer.last_choice = Rest;
    grazer.last_call = -1;
    const int seen = py_mod(simulation.turn(), OUTSIDE_SEEN);
    Senses now = grazer.last_senses;
    now[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(seen)])] = 1.0;  // and now it senses one beside it
    const double before = grazer.brain->values(grazer.last_senses)[OUTSIDE + seen];
    simulation.foresee(grazer, Foresight{}, now);
    CHECK(grazer.brain->values(grazer.last_senses)[OUTSIDE + seen] > before);
}

TEST_CASE("speak as heard: a caller hears its own call as a listener would, not seeing what it saw, and is taught how much nearer it comes") {
    Simulation simulation = world(30);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    simulation.index_cells();
    caller.last_senses = simulation.sense(caller).senses;
    caller.has_last_senses = true;
    caller.last_call = FirstCall + 2;
    caller.last_sounds = {4, -1};
    caller.last_senses[SenseThreatCloseness] = 0.8;
    caller.last_senses[heard_sense(FirstCall, HeardLoudness)] = 0.5;  // a call it heard itself, not its own
    const std::vector<Senses> heard = Simulation::hearing_itself(caller);
    REQUIRE(heard.size() == 1 + CALL_COUNT + 1);  // nothing, each sound alone, its own of two sounds
    const Senses& quiet = heard.front();
    const Senses& called = heard.back();
    CHECK(quiet[SenseThreatCloseness] == 0.0);  // the hunter it saw, put out of mind
    CHECK(quiet[heard_sense(FirstCall, HeardLoudness)] == 0.0);
    CHECK(quiet[utterance_sense(0, 2)] == 0.0);
    CHECK(heard[1 + 3][heard_sense(FirstCall + 3, HeardLoudness)] == 1.0);  // a sound alone
    CHECK(heard[1 + 3][utterance_sense(1, 4)] == 0.0);
    CHECK(called[heard_sense(FirstCall + 2, HeardLoudness)] == 1.0);  // its own, sound by sound, from beside it
    CHECK(called[heard_sense(FirstCall + 4, HeardLoudness)] == 1.0);
    CHECK(called[heard_sense(FirstCall + 2, HeardKin)] == 1.0);
    CHECK(called[utterance_sense(0, 2)] == 1.0);
    CHECK(called[utterance_sense(1, 4)] == 1.0);
    CHECK(called[SenseThreatCloseness] == 0.0);
    std::vector<Values> values(heard.size(), Values{});
    values.back()[OUTSIDE + OutsideThreat] = 0.8;  // hearing its own call, it foresees the hunter it saw; nothing else does
    CHECK(Simulation::understood(caller, values) == doctest::Approx(0.8 / OUTSIDE_SEEN));
    CHECK(Simulation::understood_silence(caller, values) == doctest::Approx(0.0));  // hearing nothing, no worse than the mean of the rest
    values[1][OUTSIDE + OutsideThreat] = 0.8;  // one sound alone foretells it too: silence now below the mean, its own call still above
    CHECK(Simulation::understood_silence(caller, values) == doctest::Approx(-0.8 / OUTSIDE_SEEN / (1 + CALL_COUNT)));
    CHECK(Simulation::understood(caller, values) == doctest::Approx(0.8 / OUTSIDE_SEEN * CALL_COUNT / (1 + CALL_COUNT)));
    // Silence, taught beside the call, takes its own: calling gains nothing by being a call.
    caller.call_whole = caller.habit_pull = 0.0;
    caller.call_understood = Simulation::understood(caller, values);
    caller.silence_understood = Simulation::understood_silence(caller, values);
    REQUIRE(Simulation::silence_target(caller, 0.0).has_value());
    CHECK(*Simulation::silence_target(caller, 0.0) == doctest::Approx(limited_value(SPEAK_AS_HEARD * caller.silence_understood)));
    for (std::size_t option = 0; option + 1 < values.size(); ++option) values[option][OUTSIDE + OutsideThreat] = 0.8;
    CHECK(Simulation::understood(caller, values) == doctest::Approx(0.0));  // no better than any sound: nothing its own
    values.back()[OUTSIDE + OutsideThreat] = 0.0;
    CHECK(Simulation::understood(caller, values) < 0);  // worse than the rest
    caller.last_sounds = {-1, -1};  // a call of one sound is weighed as that sound alone
    REQUIRE(Simulation::hearing_itself(caller).size() == 1 + CALL_COUNT);
    std::vector<Values> single(1 + CALL_COUNT, Values{});
    single[1 + 2][OUTSIDE + OutsideThreat] = 0.8;
    CHECK(Simulation::understood(caller, single) == doctest::Approx(0.8 / OUTSIDE_SEEN * CALL_COUNT / (1 + CALL_COUNT)));
    // In a world, each that called and learns from it is taught so, some more, some less.
    for (int turn = 0; turn < 30; ++turn) simulation.take_turn();
}

TEST_CASE("with no alerts, a grazer seeing a hunter has only silence and the five calls, and is never alarmed by a herd-mate's alert") {
    struct Restore {
        int was = ALERTS;
        ~Restore() { ALERTS = was; }
    } restore;
    ALERTS = 0;
    Simulation simulation = world(30);
    const Dna dna = encode_dna(Species::Grazer, {{"sight", 7}});
    Bitzkey& grazer = simulation.add_agent(dna, 10, 10);
    simulation.add_agent(dna, 11, 10);
    simulation.add_agent(encode_dna(Species::Predator), 10, 8);
    simulation.index_cells();
    const auto alarmed = simulation.sense(grazer);
    REQUIRE(alarmed.situation.hunter != nullptr);
    CHECK(alarmed.calls == std::vector<int>{Silent, FirstCall, FirstCall + 1, FirstCall + 2, FirstCall + 3, FirstCall + 4});
}

TEST_CASE("chatter: a chatterer's calls cost more and are heard less; the same again annoys; hunters hear prey call") {
    Simulation simulation = world(40);
    Bitzkey& caller = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 12, 10);
    simulation.index_cells();
    caller.call = FirstCall + 1;
    caller.sounds = {-1, -1};
    caller.call_turn = simulation.turn() - 1;
    const double fresh = simulation.sense(hearer).senses[heard_sense(FirstCall + 1, HeardLoudness)];
    REQUIRE(fresh > 0);
    caller.chatter = 2.0;
    auto again = simulation.sense(hearer);  // the same call from the same one: annoying, and from a chatterer, quieter
    CHECK(again.senses[heard_sense(FirstCall + 1, HeardLoudness)] == doctest::Approx(fresh * attention(2.0)));
    CHECK(again.situation.annoyed_by == caller.identifier);
    const double regard = simulation.regard_for(hearer, caller);
    simulation.act(hearer, Rest, again.situation);
    CHECK(simulation.regard_for(hearer, caller) < regard);
    // A call costs the more, the more it has called of late.
    Simulation::Situation none;
    const auto spent = [&](bool calls, double chatter) {  // stamina left short of the same turn kept quiet
        caller.call_turn = calls ? simulation.turn() : simulation.turn() - 5;
        caller.stamina = 50.0;
        caller.chatter = chatter;
        simulation.act(caller, Rest, none);
        return caller.stamina;
    };
    const double quiet = spent(false, 0.0);
    const double fresh_cost = quiet - spent(true, 0.0);
    CHECK(caller.chatter == doctest::Approx(1.0));
    REQUIRE(fresh_cost > 0);
    CHECK(quiet - spent(true, 3.0 / CHATTER_FADE) == doctest::Approx(fresh_cost * (1 + 3 * HOARSE)));  // 3 after fading
    // A hunter that sees no prey goes after prey it heard call.
    Simulation wide = world(60);
    Bitzkey& hunter = wide.add_agent(encode_dna(Species::Predator, {{"sight", 0}}), 5, 5);
    Bitzkey& prey = wide.add_agent(encode_dna(Species::Grazer), 5, 5 + std::min(12, call_reach(caller)));
    wide.index_cells();
    REQUIRE(wide.sense(hunter).situation.quarry == nullptr);
    prey.call = FirstCall;
    prey.sounds = {-1, -1};
    prey.call_turn = wide.turn() - 1;
    CHECK(wide.sense(hunter).situation.quarry == &prey);
    HUNTERS_HEAR = 0;
    CHECK(wide.sense(hunter).situation.quarry == nullptr);
    HUNTERS_HEAR = 1;
}

TEST_CASE("initiative: the young babble what their brain likes best but silence, and a caller called back is answered") {
    INSTINCT_INTELLECT = -1;  // their brains alone, not instinct
    Simulation simulation = world(40);
    Bitzkey& young = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& elder = simulation.add_agent(encode_dna(Species::Grazer), 11, 10);
    simulation.index_cells();
    young.mind[Sociability] = elder.mind[Sociability] = TRAIT_MAX;
    elder.age = BABBLE_AGE;  // past babbling
    for (Bitzkey* one : {&young, &elder}) {
        for (int call = 0; call < CALL_OPTIONS; ++call) one->brain->output_biases[call_output(call)] = call == Silent ? 50.0 : call == FirstCall + 2 ? 10.0 : -50.0;
    }
    int babbled = 0;
    for (int turn = 0; turn < 12; ++turn) {
        young.age = 0;
        simulation.advance();
        if (!young.alive() || !elder.alive()) break;
        babbled += young.call_turn == simulation.turn() && (young.call == FirstCall + 2 || young.last_choice == Address);  // or went up to address one
    }
    MESSAGE("babbled " << babbled);
    CHECK(babbled > 0);  // its brain's favourite but silence, babbled or said going up to the elder
    const auto& tally = simulation.initiative_tally()[static_cast<std::size_t>(Species::Grazer)];
    CHECK(tally.babbled + tally.babble_addressed > 0);
    CHECK(tally.babbled <= babbled);  // each kind at most once a turn, though both may fall in one
    CHECK(tally.babble_addressed <= babbled);
    CHECK(babble_urge(elder) == 0.0);  // grown, no urge
    // Called back: the one it called to feels it, at most three a turn.
    Simulation::Situation answering;
    answering.answers = {-1, young.identifier};
    young.replied_to = -1;  // no answer of its own lately: not an exchange (see CONVERSE_JOY), only the answer
    const double before = young.reward;
    const long long back = tally.answered_back;
    simulation.act(elder, Rest, answering);
    CHECK(young.reward == doctest::Approx(before + ANSWERED_JOY * young.feeling(Sociability)));
    CHECK(tally.answered_back == back + 1);
    CHECK(answering.answers[1] == -1);
    INSTINCT_INTELLECT = 2;
}

TEST_CASE("blind breeding: none senses another is ready; one not ready is asked all the same, refuses, and thinks less of the asker") {
    struct Keep { double blind = BLIND_BREEDING; ~Keep() { BLIND_BREEDING = blind; } } keep;
    const double newborn_food = NEWBORN_FOOD;
    NEWBORN_FOOD = 0;
    Simulation simulation = world(30);
    const Dna dna = encode_dna(Species::Grazer, {{"fertility", 7}, {"litter", 7}});
    Bitzkey& asker = simulation.add_agent(dna, 15, 8);
    Bitzkey& asked = simulation.add_agent(dna, 15, 9);
    simulation.add_agent(encode_dna(Species::Plant), 3, 7);
    simulation.index_cells();
    asked.cooldown = 5;  // not ready
    const auto offers_breed = [&] {
        const auto options = simulation.sense(asker).options;
        return std::find(options.begin(), options.end(), Breed) != options.end();
    };
    BLIND_BREEDING = 0.0;
    CHECK_FALSE(offers_breed());  // as before: it knows the other is not ready
    BLIND_BREEDING = 1.0;
    Simulation::Sensed sensed = simulation.sense(asker);
    CHECK(offers_breed());  // blind: it may ask any willing adult of its kind
    CHECK(sensed.senses[SenseMateCloseness] == 0.0);  // and nothing tells it who is ready
    CHECK(sensed.situation.suitor == nullptr);
    simulation.act(asker, Breed, sensed.situation);
    CHECK(asker.last_action == "was spurned");
    CHECK((asker.breed_tries[0] == 1 && asker.breed_bred[0] == 0));
    CHECK(simulation.regard_for(asked, asker) < 0.0);  // thought less of
    asked.cooldown = 0;  // ready now: it comes to pass
    sensed = simulation.sense(asker);
    simulation.act(asker, Breed, sensed.situation);
    CHECK(asker.last_action != "was spurned");
    CHECK((asker.breed_tries[0] == 2 && asker.breed_bred[0] == 1));
    NEWBORN_FOOD = newborn_food;
}

TEST_CASE("instinct: one of little intellect is moved to call when struck, panicked, starving or ready, the most urgent first") {
    Simulation simulation = world(20);
    Bitzkey& dull = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 1}}), 5, 5);
    Bitzkey& bright = simulation.add_agent(encode_dna(Species::Grazer, {{"intellect", 6}}), 8, 8);
    dull.cooldown = 0;
    dull.in_heat = true;
    dull.hunger = 0;
    bright.cooldown = 0;
    bright.in_heat = true;
    CHECK((!dull.can_breed() || simulation.instinct_wish(dull, false) == WishBreed));
    CHECK(simulation.instinct_wish(bright, false) == -1);  // its brain alone
    dull.hunger = 100;
    CHECK(simulation.instinct_wish(dull, false) == WishFeed);
    CHECK(simulation.instinct_wish(dull, true) == WishFlee);
    dull.struck_turn = simulation.turn();
    CHECK(simulation.instinct_wish(dull, true) == WishDefend);
    dull.struck_turn = -1;
    dull.hunger = 0;
    dull.cooldown = 50;  // not ready: nothing moves it
    CHECK(simulation.instinct_wish(dull, false) == -1);
    INSTINCT_INTELLECT = -1;
    dull.hunger = 100;
    CHECK(simulation.instinct_wish(dull, false) == -1);
    INSTINCT_INTELLECT = 2;
}

TEST_CASE("wish-words: a call's number, and a word for a wish made surer by use, weakened by another, and replaced") {
    CHECK(Simulation::word_key(Silent, {-1, -1}) == -1);
    CHECK(Simulation::word_key(FirstCall + 2, {-1, 4}) == 2 * 36);  // a stop ends the word
    CHECK(Simulation::word_key(FirstCall + 2, {0, 4}) == 2 * 36 + 1 * 6 + 5);
    Simulation simulation = world(10);
    Bitzkey& one = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    const int word = Simulation::word_key(FirstCall + 1, {3, -1}), other = Simulation::word_key(FirstCall, {-1, -1});
    Simulation::learn_wish_word(one, WishBreed, word, 0.3);
    CHECK(one.wish_word[WishBreed] == word);
    CHECK(one.wish_sure[WishBreed] == doctest::Approx(0.3));
    Simulation::learn_wish_word(one, WishBreed, word, 0.3);
    CHECK(one.wish_sure[WishBreed] == doctest::Approx(0.51));
    Simulation::learn_wish_word(one, WishBreed, other, 0.3);  // another word weakens it
    CHECK(one.wish_word[WishBreed] == word);
    CHECK(one.wish_sure[WishBreed] == doctest::Approx(0.21));
    Simulation::learn_wish_word(one, WishBreed, other, 0.3);  // and, once it is weak enough, takes its place
    CHECK(one.wish_word[WishBreed] == other);
    CHECK(one.wish_sure[WishBreed] == doctest::Approx(0.3));
    // One call, one wish: taught for another wish, a call held more surely for breeding is weakened there, not taken.
    Simulation::learn_wish_word(one, WishFlee, other, 0.1);
    CHECK(one.wish_word[WishFlee] == -1);
    CHECK(one.wish_sure[WishBreed] == doctest::Approx(0.2));
    Simulation::learn_wish_word(one, WishFlee, other, 0.2);  // gone from breeding, and still not taken this time
    CHECK(one.wish_word[WishBreed] == -1);
    CHECK(one.wish_word[WishFlee] == -1);
    Simulation::learn_wish_word(one, WishFlee, other, 0.2);  // now free, it is fleeing's
    CHECK(one.wish_word[WishFlee] == other);
}

TEST_CASE("the raw gear test: no envy, the bare facts sensed, and one to claim from with anything, however it compares") {
    const int gear_sense = GEAR_SENSE;
    Simulation simulation = world();
    Bitzkey& taker = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 5, 5);
    Bitzkey& owner = simulation.add_agent(encode_dna(Species::Omnivore, {{"size", 3}}), 6, 5);
    simulation.index_cells();
    for (Bitzkey* one : {&taker, &owner}) {
        for (int trait : {Aggression, Dominance, Empathy, Sociability}) one->mind[trait] = 0.0;
    }
    taker.mind[Aggression] = 7.0;  // a taker
    taker.weapon = StoneAxe;       // better armed than the owner
    owner.weapon = BoneAxe;
    owner.armour = BoneArmour;
    CHECK(Simulation::best_possession(owner) == WeaponPossession);
    CHECK(Simulation::weapon_standing(taker, owner) == 0);  // the owner's weapon worse
    CHECK(Simulation::weapon_standing(owner, taker) == 2);
    CHECK(Simulation::weapon_standing(taker, taker) == 1);

    GEAR_SENSE = 0;  // envy, as ever: nothing better beside it to claim, and no bare facts
    Simulation::Sensed envy = simulation.sense(taker);
    CHECK(envy.senses[SenseMyWeapon] == 0.0);
    CHECK(envy.senses[SenseTheirWeapon] == 0.0);

    GEAR_SENSE = 1;  // raw: the owner's armour is better, but any possession will do, and the facts are bare
    Simulation::Sensed raw = simulation.sense(taker);
    CHECK(raw.senses[SenseEnvy] == 0.0);
    CHECK(raw.senses[SenseMyWeapon] == 1.0);
    CHECK(raw.senses[SenseMyArmour] == 0.0);
    if (raw.situation.claim_from) {
        CHECK(raw.situation.claim_from == &owner);
        CHECK(raw.senses[SenseTheirWeapon] == 0.5);
        CHECK(raw.senses[SenseTheirArmour] == 1.0);
    }

    GEAR_SENSE = 2;  // neither
    Simulation::Sensed neither = simulation.sense(taker);
    CHECK(neither.senses[SenseEnvy] == 0.0);
    CHECK(neither.senses[SenseMyWeapon] == 0.0);
    GEAR_SENSE = gear_sense;
}

TEST_CASE("kept word: a wish its own to do is a word given, and one who held it judges the speaker by whether it was kept") {
    CHECK(Simulation::own_to_do(WishRest));
    CHECK(Simulation::own_to_do(WishBuild));
    CHECK(!Simulation::own_to_do(WishNear));  // asking another to come is no word of its own
    CHECK(!Simulation::own_to_do(WishFeed));
    const double intent = INTENT;
    INTENT = 0.0;  // no new words given as the turn is taken
    Simulation simulation = world();
    Bitzkey& speaker = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    Bitzkey& hearer = simulation.add_agent(encode_dna(Species::Grazer), 6, 5);
    simulation.index_cells();
    speaker.promise_wish = WishBuild;  // a grazer builds nothing: its word will be broken
    speaker.promise_turn = simulation.turn() - PROMISE_TURNS;
    hearer.heard_promise_from = speaker.identifier;
    hearer.heard_promise_turn = speaker.promise_turn;
    hearer.sight = MAX_SIGHT;  // it sees the speaker wherever either wanders in a turn
    simulation.take_turn();
    CHECK(speaker.promise_state == 2);
    CHECK(speaker.word_kept < 0.5);
    CHECK(hearer.heard_promise_from == -1);
    CHECK(Simulation::trust_in(hearer, speaker.identifier) < 0.5);
    CHECK(simulation.promise_tally()[static_cast<std::size_t>(Species::Grazer)].broken == 1);
    CHECK(simulation.promise_tally()[static_cast<std::size_t>(Species::Grazer)].judged == 1);
    INTENT = intent;
}

TEST_CASE("its records of itself are sensed: its word kept and its fights won") {
    Simulation simulation = world();
    Bitzkey& one = simulation.add_agent(encode_dna(Species::Grazer), 5, 5);
    simulation.index_cells();
    one.word_kept = 0.8;
    one.fights_won = 0.3;
    const Simulation::Sensed sensed = simulation.sense(one);
    CHECK(sensed.senses[SenseWordKept] == 0.8);
    CHECK(sensed.senses[SenseFightsWon] == 0.3);
    CHECK(SENSES[SenseWordKept] == "word_kept");
}

TEST_CASE("self-model measures by intellect: each mind size's agency, schema and unsure counts add up to the species'") {
    Simulation simulation(Simulation::Settings{30, 30, 150, 5});
    for (int turn = 0; turn < 40; ++turn) simulation.advance();
    long long agency = 0, schema = 0, unsure = 0;
    for (std::size_t species = 0; species < 4; ++species) {
        long long by_agency = 0, by_schema = 0, by_unsure = 0;
        for (const auto& mind : simulation.self_by_mind_tally()[species].by) {
            by_agency += mind.agency.n, by_schema += mind.schema_judged, by_unsure += mind.unsure_rested.n;
            CHECK(mind.unsure_fled.n == mind.unsure_rested.n);
            CHECK(mind.calm_rested.n <= mind.unsure_rested.n);
        }
        CHECK(by_agency == simulation.self_tally()[species].agency_plain.n);
        CHECK(by_schema == simulation.self_tally()[species].schema.judged);
        CHECK(by_unsure == simulation.unsure_tally()[species].acts[0].n);
        agency += by_agency, schema += by_schema, unsure += by_unsure;
    }
    CHECK(agency > 0);
    CHECK(schema > 0);
    CHECK(unsure > 0);
}

TEST_CASE("focus recovery: the kind turned to tires by one, the rest rest, and a kind long tired is not turned to") {
    Simulation simulation = world(40);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.index_cells();
    const double recovery = FOCUS_RECOVERY, boredom = FOCUS_BOREDOM;
    FOCUS_RECOVERY = 0.25, FOCUS_BOREDOM = 1;
    for (int turn = 0; turn < 5; ++turn) {
        grazer.health = 100, grazer.hunger = 0;
        const std::array<double, 4> before = {1000.0, 4.0, 8.0, 0.0};  // danger so tiring it is never chosen
        grazer.focus_tired = before;
        simulation.take_turn();
        REQUIRE(grazer.focus_turn == simulation.turn());  // chose its focus this turn
        CHECK(grazer.focus != FocusDanger);
        for (std::size_t kind = 0; kind < 4; ++kind)  // the kind turned to tires by one, the rest rest a quarter
            CHECK(grazer.focus_tired[kind] == (static_cast<int>(kind) == grazer.focus ? before[kind] + 1 : before[kind] * 0.75));
    }
    FOCUS_RECOVERY = recovery, FOCUS_BOREDOM = boredom;
}

TEST_CASE("focus fatigue: a focus held grows dimmer each turn past the first, never below the unfocused, and a move freshens it") {
    Simulation simulation = world(40);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    simulation.add_agent(encode_dna(Species::Predator), 12, 10);
    simulation.index_cells();
    const double habituation = HABITUATION, fatigue = FOCUS_FATIGUE;
    HABITUATION = 0;
    FOCUS_FATIGUE = 0.05;
    const double seen = simulation.sense(grazer).senses[SenseThreatCloseness];
    REQUIRE(seen > 0);
    grazer.focus = FocusDanger;
    grazer.focus_turn = simulation.turn() - 1;
    grazer.focus_held = 1;  // just turned to it: clear
    CHECK(simulation.sense(grazer).senses[SenseThreatCloseness] == doctest::Approx(seen));
    grazer.focus_held = 3;  // held two turns past the first
    CHECK(simulation.sense(grazer).senses[SenseThreatCloseness] == doctest::Approx(seen * (1 - 2 * FOCUS_FATIGUE)));
    grazer.focus_held = 50;  // long held: no clearer than the rest, never dimmer
    CHECK(simulation.sense(grazer).senses[SenseThreatCloseness] == doctest::Approx(seen * (1 - FOCUS_DIM)));
    FOCUS_FATIGUE = 0;  // attention never tires
    CHECK(simulation.sense(grazer).senses[SenseThreatCloseness] == doctest::Approx(seen));
    FOCUS_FATIGUE = fatigue;
    HABITUATION = habituation;
}

TEST_CASE("focus moves: a world counts its schema on the turns its focus moved, apart from repeating") {
    Simulation simulation(Simulation::Settings{30, 30, 150, 5});
    for (int turn = 0; turn < 60; ++turn) simulation.advance();
    long long shifts = 0, predicted = 0;
    for (std::size_t species = 0; species < 4; ++species) {
        long long moved = 0, judged = 0, repeated = 0;
        for (const auto& s : simulation.focus_shift_tally()[species].by) {
            CHECK(s.shift_foreseen <= s.shifts);
            CHECK(s.predicted_right <= s.predicted);
            CHECK(s.control_foreseen <= s.control_shifts);
            CHECK(s.control_predicted_right <= s.control_predicted);
            CHECK(s.control_shifts <= s.shifts);
            moved += s.shifts, predicted += s.predicted;
        }
        for (const auto& mind : simulation.self_by_mind_tally()[species].by) judged += mind.schema_judged, repeated += mind.schema_repeated;
        CHECK(moved <= judged - repeated);  // a move is a turn its focus was not repeated
        shifts += moved;
    }
    CHECK(shifts > 0);
    CHECK(predicted > 0);
}

TEST_CASE("gaze: an animal sees the kind the nearest one looked at last turn, and whether at it; a seen blow may miss") {
    Simulation simulation = world(40);
    Bitzkey& grazer = simulation.add_agent(encode_dna(Species::Grazer), 10, 10);
    Bitzkey& predator = simulation.add_agent(encode_dna(Species::Predator), 12, 10);
    simulation.index_cells();
    const double sense = GAZE_SENSE, warning = GAZE_WARNING, hiding = SMALL_HIDING;
    GAZE_SENSE = 1.0;
    SMALL_HIDING = 0;  // a small animal slipping away is not this test
    predator.focus_turn = simulation.turn() - 1;
    predator.focus = FocusCompany;  // looking elsewhere
    auto sensed = simulation.sense(grazer);
    CHECK(sensed.senses[SenseGaze + FocusCompany] == 1.0);
    CHECK(sensed.senses[SenseGazedAt] == 0.0);
    CHECK(sensed.situation.gazer == predator.identifier);
    predator.focus = FocusFood;  // on its nearest prey: the grazer
    sensed = simulation.sense(grazer);
    CHECK(sensed.senses[SenseGaze + FocusFood] == 1.0);
    CHECK(sensed.senses[SenseGazedAt] == 1.0);
    CHECK(sensed.situation.gazed_at);
    GAZE_SENSE = 0.0;  // none seen
    sensed = simulation.sense(grazer);
    CHECK(sensed.senses[SenseGazedAt] == 0.0);
    for (int kind = 0; kind < FOCUS_KINDS; ++kind) CHECK(sensed.senses[SenseGaze + kind] == 0.0);
    // Forewarned: with the warning certain, a blow from the one it saw looking at it misses.
    GAZE_WARNING = 1.0;
    grazer.gazer = predator.identifier, grazer.gazed_at = true, grazer.gazer_turn = simulation.turn();
    const double health = grazer.health;
    simulation.attack(predator, grazer, "hunting");
    CHECK(grazer.health == health);
    CHECK(predator.last_action == "missed");
    const auto& g = simulation.gaze_tally()[static_cast<std::size_t>(Species::Predator)];
    long long strikes = 0, seen = 0, missed = 0;
    for (const auto& by : g.by) strikes += by.strikes, seen += by.strikes_seen, missed += by.warned_misses;
    CHECK(strikes == 1);
    CHECK(seen == 1);
    CHECK(missed == 1);
    GAZE_SENSE = sense;
    GAZE_WARNING = warning;
    SMALL_HIDING = hiding;
}

TEST_CASE("gaze counts: a world counts the watched, the struck and its foresight of another's focus, each within bounds") {
    Simulation simulation(Simulation::Settings{30, 30, 150, 5});
    for (int turn = 0; turn < 60; ++turn) simulation.advance();
    long long judged = 0;
    for (std::size_t species = 0; species < 4; ++species) {
        for (const auto& g : simulation.gaze_tally()[species].by) {
            CHECK(g.strikes_seen <= g.strikes);
            CHECK(g.warned_misses <= g.strikes_seen);
            CHECK(g.fled_gazing <= g.hunter_gazing);
            CHECK(g.fled_not_gazing <= g.hunter_not_gazing);
            CHECK(g.other_right <= g.other_judged);
            CHECK(g.other_same_as_seen <= g.other_judged);
            judged += g.other_judged;
        }
    }
    CHECK(judged > 0);  // another's focus foreseen and judged
}

TEST_CASE("caches: food buried is hidden, known to its maker and its watcher, and found by one standing on it") {
    Simulation simulation = world(20);
    Bitzkey& maker = simulation.add_agent(encode_dna(Species::Grazer, {}), 5, 5);
    Bitzkey& watcher = simulation.add_agent(encode_dna(Species::Grazer, {}), 6, 5);
    simulation.index_cells();
    watcher.focus = FocusCompany, watcher.focus_turn = simulation.turn() - 1;  // looking at the maker
    maker.carried_fruit = 2;
    auto plan = simulation.sense(maker);
    simulation.act(maker, Cache, plan.situation);
    CHECK(maker.carried_fruit == 0);
    CHECK(simulation.pile_at(5, 5, FruitPile) == 0);  // hidden
    CHECK(simulation.cache_at(5, 5, FruitPile) == 2);
    CHECK(maker.cache_watched);
    CHECK(maker.told_x == 5);
    CHECK(watcher.told_x == 5);
    CHECK(watcher.told_y == 5);
    const auto& made = simulation.cache_tally()[static_cast<std::size_t>(Species::Grazer)];
    long long count = 0, watched = 0;
    for (const auto& by : made.by) count += by.made, watched += by.made_watched;
    CHECK(count == 1);
    CHECK(watched == 1);
    watcher.x = 5, watcher.y = 5, maker.x = 9, maker.y = 9;  // the watcher comes to the place
    simulation.index_cells();
    simulation.dig_caches();
    CHECK(simulation.hidden_caches() == 0);  // found: a pile now
    CHECK(simulation.pile_at(5, 5, FruitPile) == 2);
    long long raided = 0;
    for (const auto& by : made.by) raided += by.dug_watcher;
    CHECK(raided == 1);
}

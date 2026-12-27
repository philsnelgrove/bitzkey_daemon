#include "core/Simulation.hpp"

#include <algorithm>
#include <map>
#include <chrono>
#include <cmath>
#include <execution>
#include <numeric>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <set>
#include <type_traits>
#include <random>
#include <stdexcept>
#include <thread>
#include <tuple>

#include "core/PyFormat.hpp"

namespace bitzkey {

std::array<std::vector<Shift>, 14> EXPERIENCES = {{
    {{Aggression, 0.04}, {Fear, -0.02}, {Intellect, 0.004}},  // kill
    {{Aggression, 0.0067}},                       // hit
    {{Aggression, -0.0133}, {Fear, 0.0133}},      // stung
    {{Fear, 0.0333}, {Aggression, -0.0067}, {Intellect, -0.002}},  // wounded
    {{Sociability, 0.02}},                        // wounded_alone
    {{Libido, 0.02}, {Sociability, 0.0133}, {Intellect, 0.002}},  // bred
    {{Libido, -0.0533}},                          // bred_into_hunger
    {{Appetite, 0.0033}, {Patience, -0.0033}, {Intellect, -0.0005}},  // starving
    {{Patience, 0.0067}},                         // foraged_meal
    {{Curiosity, 0.01}, {Intellect, 0.002}},      // discovery
    {{Curiosity, -0.02}, {Fear, 0.0133}},         // ambushed
    {{Fear, -0.0133}, {Aggression, 0.0067}, {Intellect, 0.002}},  // defended
    {{Fear, 0.0067}, {Intellect, -0.001}},        // panicked
    {},                                           // lesson: a choice that turned out well, learnt from: it no longer sharpens the mind
}};

namespace {
// A draw of its own for the turn and the animal, so that the world's stream of chance is untouched (see REFLECTION).
double own_draw(int turn, int identifier, std::uint64_t salt) {
    std::uint64_t z = static_cast<std::uint64_t>(turn) * 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(identifier) * 0xBF58476D1CE4E5B9ull + salt);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return static_cast<double>(z >> 11) * 0x1.0p-53;
}
}  // namespace

namespace {

// Milliseconds since `since`, and `since` moved on to now: for Simulation::timings.
double lap(std::chrono::steady_clock::time_point& since) {
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - since).count();
    since = now;
    return ms;
}

}  // namespace

namespace {

// The experiences, in the order of EXPERIENCES.
enum Event { Kill, Hit, Stung, Wounded, WoundedAlone, Bred, BredIntoHunger, Starving, ForagedMeal, Discovery,
             Ambushed, Defended, Panicked, Lesson };

struct Offset {
    int dx, dy;
};

// Every offset within MAX_SIGHT, nearest first (by distance, then dx, then dy); a search mirrors them by its tie_side.
std::vector<Offset> make_sight_offsets() {
    std::vector<Offset> offsets;
    for (int dx = -MAX_SIGHT; dx <= MAX_SIGHT; ++dx) {
        for (int dy = -MAX_SIGHT; dy <= MAX_SIGHT; ++dy) {
            const int distance = std::abs(dx) + std::abs(dy);
            if (0 < distance && distance <= MAX_SIGHT) offsets.push_back({dx, dy});
        }
    }
    std::sort(offsets.begin(), offsets.end(), [](const Offset& a, const Offset& b) {
        return std::make_tuple(std::abs(a.dx) + std::abs(a.dy), a.dx, a.dy) <
               std::make_tuple(std::abs(b.dx) + std::abs(b.dy), b.dx, b.dy);
    });
    return offsets;
}
const std::vector<Offset> SIGHT_OFFSETS = make_sight_offsets();

// The same offsets cut off at each distance; SEEN adds the animal's own cell first.
std::array<std::vector<Offset>, MAX_SIGHT + 1> make_within(bool seen) {
    std::array<std::vector<Offset>, MAX_SIGHT + 1> within;
    for (int reach = 0; reach <= MAX_SIGHT; ++reach) {
        if (seen) within[reach].push_back({0, 0});
        for (const Offset& offset : SIGHT_OFFSETS) {
            if (std::abs(offset.dx) + std::abs(offset.dy) <= reach) within[reach].push_back(offset);
        }
    }
    return within;
}
const auto SIGHT_WITHIN = make_within(false);
const auto SEEN_WITHIN = make_within(true);

// How many of the first sight offsets a seed reaches.
std::int64_t seed_offsets(int reach) { return static_cast<std::int64_t>(SIGHT_WITHIN[static_cast<std::size_t>(reach)].size()); }

// The offsets within `radius` steps, the own cell among them, column by column.
// Where young may be born around their mother, nearest first: the sides, then the corners, then each
// ring further out, up to `reach`, its nearest cells first.
const std::vector<Offset>& birth_offsets(int reach) {
    static const std::array<std::vector<Offset>, 16> all = [] {  // built once, whatever thread asks first
        std::array<std::vector<Offset>, 16> built;
        for (int ring = 0; ring < 16; ++ring) {
            std::vector<Offset>& offsets = built[static_cast<std::size_t>(ring)];
            offsets = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}, {1, -1}, {1, 1}, {-1, 1}, {-1, -1}};
            std::vector<Offset> further;
            for (int dy = -ring; dy <= ring; ++dy) {
                for (int dx = -ring; dx <= ring; ++dx) {
                    if (std::max(std::abs(dx), std::abs(dy)) > 1) further.push_back({dx, dy});
                }
            }
            const auto key = [](const Offset& offset) {
                return std::tuple{std::max(std::abs(offset.dx), std::abs(offset.dy)), offset.dx * offset.dx + offset.dy * offset.dy,
                                  offset.dy, offset.dx};
            };
            std::sort(further.begin(), further.end(), [&](const Offset& a, const Offset& b) { return key(a) < key(b); });
            offsets.insert(offsets.end(), further.begin(), further.end());
        }
        return built;
    }();
    return all.at(static_cast<std::size_t>(reach));
}

const std::vector<Offset>& nearby_offsets(int radius) {
    // As far as anything reaches: the furthest mating call, at the sharpest sight.
    constexpr int REACH = static_cast<int>(MAX_MATING_CALL_RANGE * (2 + SIGHT_PER_TRAIT * TRAIT_MAX)) + 1;
    static const std::array<std::vector<Offset>, REACH> all = [] {  // built once, whatever thread asks first
        std::array<std::vector<Offset>, REACH> built;
        for (int reach = 0; reach < REACH; ++reach) {
            for (int dx = -reach; dx <= reach; ++dx) {
                for (int dy = -(reach - std::abs(dx)); dy <= reach - std::abs(dx); ++dy) built[static_cast<std::size_t>(reach)].push_back({dx, dy});
            }
        }
        return built;
    }();
    return all.at(static_cast<std::size_t>(radius));
}

// Setting off in a direction, from north to west: the step in x and y, and what it then says it did.
// The top and bottom of the map are barriers; east and west wrap round.
// Setting off in a direction, from GoNorth to WalkWest: the step in x and y, whether it is a walk of a
// single cell (else it goes as far as its speed allows), and what it then says it did. The top and
// bottom of the map are barriers; east and west wrap round.
struct Heading {
    int dx, dy;
    bool walk;
    std::string_view went;
};
constexpr std::array<Heading, 8> HEADINGS = {{{0, -1, false, "went north"}, {0, 1, false, "went south"},
                                              {1, 0, false, "went east"}, {-1, 0, false, "went west"},
                                              {0, -1, true, "walked north"}, {0, 1, true, "walked south"},
                                              {1, 0, true, "walked east"}, {-1, 0, true, "walked west"}}};
bool travelled(std::string_view action) {
    return std::any_of(HEADINGS.begin(), HEADINGS.end(), [action](const Heading& heading) { return heading.went == action; });
}

int distance(int x1, int y1, int x2, int y2) { return std::abs(x1 - x2) + std::abs(y1 - y2); }

double closeness(const Bitzkey& agent, std::optional<Cell> cell, int sight) {
    if (!cell) return 0.0;
    return std::min(1.0, 1 - static_cast<double>(distance(cell->x, cell->y, agent.x, agent.y) - 1) / sight);
}

// A pile's closeness, one told of beyond its sight (see TOLD_MEMORY) faint but above none.
double pile_closeness(const Bitzkey& agent, std::optional<Cell> cell, int sight) {
    if (!cell) return 0.0;
    return closeness(agent, cell, std::max(sight, distance(cell->x, cell->y, agent.x, agent.y)));
}

std::optional<Cell> cell_of(const Bitzkey* agent) {
    if (!agent) return std::nullopt;
    return Cell{agent->x, agent->y};
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Climate

int season(int turn) { return turn % YEAR_LENGTH * 4 / YEAR_LENGTH; }

int year(int turn) { return turn / YEAR_LENGTH + 1; }
int month(int turn) { return py_mod(turn, YEAR_LENGTH) * 12 / YEAR_LENGTH + 1; }

int zone_temperature(int y, int height) {
    const double place = (y + 0.5) / height;
    if (place < POLAR_SHARE || place > 1 - POLAR_SHARE) return VeryCold;
    if (place < ARCTIC_SHARE || place > 1 - ARCTIC_SHARE) return Cold;
    return std::abs(place - 0.5) < EQUATOR_SHARE / 2 ? Hot : Medium;
}

bool in_winter(int y, int height, int quarter) {
    const double place = (y + 0.5) / height;
    if (place < POLAR_SHARE || place > 1 - POLAR_SHARE) return false;  // the polar caps are very cold all year
    const bool equator = std::abs(place - 0.5) < EQUATOR_SHARE / 2;
    // The equator's hot strip keeps to the edge away from the winter's side: the southern end of the equator in the
    // north's winter, the northern end in the south's.
    if (equator && quarter == 1 && place > 0.5 + EQUATOR_SHARE / 2 - WINTER_EQUATOR_SHARE) return false;
    if (equator && quarter == 3 && place < 0.5 - EQUATOR_SHARE / 2 + WINTER_EQUATOR_SHARE) return false;
    return (quarter == 1 && (place < 0.5 || equator)) || (quarter == 3 && (place > 0.5 || equator));
}

int season_temperature(int y, int height, int quarter) {
    return zone_temperature(y, height) + (in_winter(y, height, quarter) ? 1 : 0);
}

std::pair<int, int> zone_rows(int y, int height) {
    const int zone = zone_temperature(y, height);
    int first = y, last = y;
    while (first > 0 && zone_temperature(first - 1, height) == zone) --first;
    while (last < height - 1 && zone_temperature(last + 1, height) == zone) ++last;
    return {first, last};
}

std::pair<int, int> wave_band(int y, int height, int quarter) {
    // Every zone's wave sets off at once, crossing its own zone.
    const bool north = quarter == 1 || quarter == 2;
    auto [first, last] = zone_rows(y, height);
    if (zone_temperature(y, height) == Hot) {  // the equator's wave crosses only what turns, narrowing the hot strip
        const int winter = north ? 1 : 3;
        const int zone_first = first, zone_last = last;
        first = zone_last;
        last = zone_first;
        for (int row = zone_first; row <= zone_last; ++row) {
            if (!in_winter(row, height, winter)) continue;
            first = std::min(first, row);
            last = std::max(last, row);
        }
        if (first > last) return {0, 1};
    }
    const bool inward = quarter == 1 || quarter == 3;
    const int offset = north == inward ? y - first : last - y;
    return {offset / WAVE_BAND, (last - first) / WAVE_BAND + 1};
}

namespace {

double season_into(int turn) {  // the share of its season gone
    return static_cast<double>(turn % YEAR_LENGTH * 4 - season(turn) * YEAR_LENGTH) / YEAR_LENGTH;
}

double turning() { return std::min(0.5, SEASON_TURNING); }  // the wave in and the ebb never overlap

}  // namespace

double season_progress(int turn) {
    if (season(turn) % 2 == 0 || turning() <= 0) return 1.0;  // the mild seasons are settled throughout
    return std::min(1.0, season_into(turn) / turning());
}

double temperature_at(int y, int height, int turn) {
    const int quarter = season(turn);
    const int mild = zone_temperature(y, height);
    if (!in_winter(y, height, quarter)) return mild;
    const int winter = mild + 1;
    const double into = season_into(turn);
    if (turning() <= 0 || (into >= turning() && into < 1 - turning())) return winter;
    // Washing in, from the edge toward the equator, or ebbing back the way it came.
    const bool ebbing = into >= 1 - turning();
    const double progress = ebbing ? (into - (1 - turning())) / turning() : into / turning();
    const auto [band, bands] = wave_band(y, height, ebbing ? (quarter + 1) % 4 : quarter);
    const double reach = progress * (bands + WAVE_FRONT);  // how far the front has come, in bands
    const double turned = std::min(1.0, std::max(0.0, (reach - band) / WAVE_FRONT));
    return ebbing ? winter - turned : mild + turned;
}

// The average animal spends its stamina over its waking half day's ACTIVE_SHARE and gets it back over the rest.
double stamina_pace() {  // spent over its active ACTIVE_SHARE of the day
    return FULL_STAMINA / (TYPICAL_FATIGUE * std::max(1.0, DAY_LENGTH * ACTIVE_SHARE));
}

double rest_recovery() { return FULL_STAMINA / std::max(1.0, DAY_LENGTH * (1 - ACTIVE_SHARE)); }  // all back in a sleep

double dieback_threshold(int x, int y) {
    return static_cast<double>((static_cast<long long>(x) * 7919 + static_cast<long long>(y) * 104729) % 1000) / 1000;
}

// ---------------------------------------------------------------------------------------------
// Bitzkey

Bitzkey::Bitzkey(int identifier_, Dna dna_, int x_, int y_)
    : identifier(identifier_), dna(dna_), x(x_), y(y_), inborn(decode_temperament(dna_)), body(decode_body(dna_)) {
    species = static_cast<Species>(body[SpeciesTrait]);
    climate = decode_climate(dna_);
    mind = to_mind(inborn);
    derive();
}

void Bitzkey::derive() {
    terrain = decode_terrain(dna);
    nocturnal = decode_nocturnal(dna);
    {  // plant or animal: it is its genes' body that counts, feeble or not
        const double shortest = LIFESPAN_YEARS[0], middle = LIFESPAN_YEARS[1], longest = LIFESPAN_YEARS[2];
        const double fastest = METABOLISM[0], slowest = METABOLISM[1];
        const double genetic = fastest + (slowest - fastest) * share(body[Size]);
        const double slowing = (fastest - genetic) / (fastest - slowest);  // 0 at the fastest metabolism, 1 the slowest
        const double years = slowing <= 0.5 ? shortest + (middle - shortest) * (2 * slowing)
                                            : middle + (longest - middle) * (2 * slowing - 1);
        lifespan = years * YEAR_LENGTH;
    }
    feeble = feeble_at_age();
    const double size = physique(Size);
    max_health = (60.0 + 90 * size) * (feeble ? FEEBLE_SHARE : 1.0);
    metabolism = METABOLISM[0] + (METABOLISM[1] - METABOLISM[0]) * size;
    stomach = STOMACH[0] + (STOMACH[1] - STOMACH[0]) * size;
    burn = metabolism * (0.45 + 0.18 * physique(Strength) + 0.24 * physique(Speed) +
                         0.12 * (physique(Weapons) + physique(Armour)));
    if (species != Species::Plant) burn *= 1 + SIZE_HUNGER * size * size;  // a large body is hungry work (Size hunger)
    if (species != Species::Plant) {  // and a cleverer animal's brain burns more (Brain cost)
        const double cost = BRAIN_COST * (species == Species::Predator ? PREDATOR_BRAIN_COST : 1.0);
        double thinking = static_cast<double>(inborn[Intellect]) / TRAIT_MAX;
        if (dna.depth_gene != 0 || dna.width_gene != 0) thinking += brain_size_cost(dna);  // a brain its genes made bigger or smaller
        brain_load = cost * thinking;
        burn = burn * std::max(0.0, 1 + brain_load);
        if (terrain == Terrain::Avian) burn *= 1 + FLIGHT_HUNGER;  // flight is hungry work
    }
    might = (1 - SIZE_IN_MIGHT) * physique(Strength) + SIZE_IN_MIGHT * size;
    toughness = (1 - SIZE_IN_MIGHT) * physique(Armour) + SIZE_IN_MIGHT * size;
    const int base_steps = 1 + trait(Speed) * 3 / TRAIT_MAX;
    steps = species == Species::Grazer ? static_cast<int>(base_steps * GRAZER_SPEED + 0.5) : base_steps;
    grazing = GRAZING[static_cast<std::size_t>(species)];
    browsing = BROWSING[static_cast<std::size_t>(species)];
    sight = 2 + SIGHT_PER_TRAIT * trait(Sight);
    breeding_cost = (BREEDING_COST_MOST - 15 * physique(Fertility)) *
                    (species == Species::Omnivore || species == Species::Predator ? HUNTER_BREEDING_COST
                     : species == Species::Grazer                                  ? GRAZER_BREEDING_COST
                                                                                   : 1.0);  // hunters and grazers pay less
    digestion = 0.2 + 0.8 * physique(Carrion);
}

double Bitzkey::exposure_share(double here) const {
    const int home = climate.temperature;
    if (species == Species::Plant || here == home) return 1.0;
    if (here > home ? climate.cold : climate.heat) return HARDINESS;
    if (here > home ? climate.heat : climate.cold) return FRAILTY;
    return 1.0;
}

Profile Bitzkey::profile() const {
    Profile profile{};
    for (int trait = 0; trait < TEMPERAMENT_COUNT; ++trait) profile[trait] = mind[trait];
    for (int trait = 1; trait < BODY_TRAIT_COUNT; ++trait) profile[TEMPERAMENT_COUNT + trait - 1] = body[trait];
    return profile;
}

static std::uintmax_t brain_bytes(const Brain& brain) {
    std::uintmax_t bytes = sizeof(Brain);
    for (const Layer& layer : brain.layers) bytes += sizeof(Layer) + layer.weights.size() * sizeof(double);
    if (brain.traces) {
        for (const Layer& layer : brain.traces->layers) bytes += sizeof(Layer) + layer.weights.size() * sizeof(double);
    }
    return bytes;
}

std::uintmax_t Bitzkey::brain_bytes() const {
    std::uintmax_t bytes = brain ? bitzkey::brain_bytes(*brain) : 0;
    for (const Young& young : womb) bytes += young.brain ? bitzkey::brain_bytes(*young.brain) : 0;
    return bytes;
}

Brain& Bitzkey::own_brain() {
    if (brain.use_count() > 1) brain = std::make_shared<Brain>(*brain);
    return *brain;
}

int thinking_intellect(int intellect, Species species) {
    return std::min(TRAIT_MAX, static_cast<int>(intellect * (species == Species::Predator ? PREDATOR_INTELLIGENCE : 1.0)));
}

int Simulation::inborn_intellect(const Bitzkey& agent) {
    return std::clamp(static_cast<int>(decode_temperament(agent.dna)[Intellect]), 0, TRAIT_MAX);
}

double brain_size_cost(Dna dna) {
    // The neurons a brain of this shape holds (as a real brain's upkeep goes by its neurons, not its connections), each
    // layer past the first counted at BRAIN_LAYER_COST of its neurons, measured in the neurons from intellect 0's brain to
    // intellect 7's.
    const auto weights = [](int depth, int width) { return width * (1 + BRAIN_LAYER_COST * (depth - 1)); };
    const auto [depth, width] = brain_shape(dna);
    Dna plain = dna;
    plain.depth_gene = plain.width_gene = 0;
    const auto [plain_depth, plain_width] = brain_shape(plain);
    return (weights(depth, width) - weights(plain_depth, plain_width)) /
           static_cast<double>(MAX_DEPTH * MAX_WIDTH - depth_for(0) * width_for(0));
}

std::pair<int, int> brain_shape(Dna dna) {
    const int intellect = thinking_intellect(decode_temperament(dna)[Intellect], static_cast<Species>(decode_body(dna)[SpeciesTrait]));
    return {std::clamp(depth_for(intellect) + dna.depth_gene, 1, BRAIN_MAX_DEPTH),
            std::clamp(width_for(intellect) + WIDTH_STEP * dna.width_gene, BRAIN_MIN_WIDTH, BRAIN_MAX_WIDTH)};
}

Dna evolved(Dna parent, Dna child) {
    constexpr int shift = 32;  // the species trait is the ring's first; the species is it mod 4
    const int before = static_cast<int>((parent.bits >> shift) & 0x3), after = static_cast<int>((child.bits >> shift) & 0x3);
    constexpr int plant = 0, predator = 3;
    if (after == before) return child;
    int species;
    if (before == plant) {
        species = plant;
    } else if (after == predator) {
        species = predator;
    } else {
        species = ((before ^ after) & 0x1) ? before + 1 : before - 1;  // the lower bit a step up, the upper a step down
        if (!(plant < species && species <= predator)) species = before;
    }
    child.bits = (child.bits & ~(std::uint64_t{0x3} << shift)) | (static_cast<std::uint64_t>(species) << shift);
    return child;
}

Dna predator_dna(Dna dna) {
    constexpr int shift = 32;  // the species trait is the ring's first
    const std::uint64_t trait = (dna.bits >> shift) & 0x7;
    dna.bits = (dna.bits & ~(std::uint64_t{0x7} << shift)) | (((trait & 0x4) | 0x3) << shift);
    return dna;
}

int litter_size(std::span<const std::pair<int, int>> parents) {
    const int smallest = LITTER_RANGE[0], largest = LITTER_RANGE[1];
    std::vector<double> tendencies;
    for (const auto& [litter, size] : parents) {
        tendencies.push_back((1 - LITTER_SIZE_WEIGHT) * share(litter) + LITTER_SIZE_WEIGHT * (1 - share(size)));
    }
    const double tendency = py_sum(tendencies) / static_cast<double>(parents.size());
    int litter = smallest + static_cast<int>(tendency * (largest - smallest) + 0.5);
    // The smallest bodies have SMALL_LITTERS times as many, falling evenly to the usual for the largest.
    std::vector<double> sizes;
    for (const auto& [trait, size] : parents) sizes.push_back(share(size));
    const double small = 1 - py_sum(sizes) / static_cast<double>(parents.size());
    litter = static_cast<int>(litter * (1 + (SMALL_LITTERS - 1) * small) + 0.5);
    return litter;
}

// ---------------------------------------------------------------------------------------------
// The world

Simulation::Simulation(int width, int height, int population, std::optional<std::uint64_t> seed)
    : Simulation(Settings{width, height, population, seed}) {}

Simulation::Simulation(Settings settings)
    : width_(settings.width), height_(settings.height), mind_mutation_(settings.mind_mutation / 100),
      body_mutation_(settings.body_mutation / 100) {
    if (settings.year_length < 4) throw std::invalid_argument("A year must be at least 4 turns.");
    YEAR_LENGTH = settings.year_length;
    if (width_ < 10 || height_ < 10) throw std::invalid_argument("World dimensions must both be at least 10 cells.");
    if (settings.population < 0) throw std::invalid_argument("Population cannot be negative.");
    if (USE_GPU) {
        std::string why;
        gpu_ = gpu::BrainEngine::create(&why);
        if (gpu_) {
            gpu_status_ = "thinking on";
            for (const gpu::DeviceInfo& device : gpu_->devices()) gpu_status_ += " " + device.name + ";";
            gpu_status_.pop_back();
        } else {
            gpu_status_ = "thinking on the CPU: " + why;
        }
    }
    if (!(0 <= settings.grass_density && settings.grass_density <= 100)) {
        throw std::invalid_argument("Grass density must be between 0 and 100 percent.");
    }
    if (!(0 <= settings.mind_mutation && settings.mind_mutation <= 100 && 0 <= settings.body_mutation &&
          settings.body_mutation <= 100)) {
        throw std::invalid_argument("Mutation chances must be between 0 and 100 percent.");
    }
    std::uint64_t seed;
    if (settings.seed) {
        seed = *settings.seed;
    } else {
        std::random_device device;
        seed = (static_cast<std::uint64_t>(device()) << 32) | device();
    }
    rng().seed(seed);
    if (!(0 <= settings.ocean && settings.ocean <= 100)) throw std::invalid_argument("The sea must cover between 0 and 100 percent.");
    ocean_ = settings.ocean;
    if (ocean_ > 0) make_sea(ocean_, seed);
    population_cap_ = settings.population_cap;
    const std::size_t area = static_cast<std::size_t>(width_) * height_;
    cells_.resize(area);
    carrion_.resize(area);
    kills_.resize(area);
    for (auto& piles : piles_) piles.assign(area, 0);
    for (auto& turns : pile_turns_) turns.assign(area, 0);
    fires_.assign(area, 0);
    sites_.assign(area, 0);
    site_stone_.assign(area, 0);
    site_turns_.assign(area, 0);
    works_.assign(area, Work{});
    shelters_.assign(area, 0);
    roads_.assign(area, 0);
    fertilized_.assign(area, 0);
    road_work_.assign(area, 0);
    arable_.assign(area, 0);
    tended_.assign(area, 0);
    fire_lighters_.assign(area, -1);
    cooked_on_.assign(area, -DAY_LENGTH - 1);
    grass_.assign(area, 0);
    update_climate();
    const int initial_grass = static_cast<int>(py_round(static_cast<double>(width_ * height_) * settings.grass_density / 100));
    initial_grass_ = initial_grass;
    grass_regrowth_ = initial_grass * GRASS_REGROWTH;
    sow(initial_grass);
    scatter_stones();
    if (settings.population > 0) grow_relief();  // a world to live in; a bare one, as in tests, has none unless set
    if (settings.population > 0) {  // the plants first, and their head start; then the animals
        spawn_biomes(true);
        if (settings.pregrowth > 0) pregrow(settings.pregrowth);
    }
    const auto [species, sizes] = starting_groups(settings.population);  // animals: the plants start in the biomes
    for (std::size_t group = 0; group < sizes.size(); ++group) spawn_group(make_dna(rng(), species[group]), sizes[group], nullptr, std::nullopt, true);
    if (settings.population > 0) spawn_biomes(false);
    for (const Imported& bitzkey : settings.imported) {
        spawn_group(bitzkey.dna, static_cast<int>(rng().randint(SPAWN_GROUP[0], SPAWN_GROUP[1])), bitzkey.brain,
                    bitzkey.mind);
    }
    for (const auto& agent : agents_) {  // the first of a world are grown: just past their infancy, at full health
        if (agent->species == Species::Plant) continue;
        agent->age = static_cast<int>(std::ceil(agent->infancy()));
        agent->grow();
        agent->health = agent->max_health;
    }
    take_census();
}

std::vector<Bitzkey*> Simulation::living() const {
    std::vector<Bitzkey*> found;
    found.reserve(agents_.size());
    for (const auto& agent : agents_) {
        if (agent->alive()) found.push_back(agent.get());
    }
    return found;
}

int Simulation::grass_at(int x, int y) const {
    return in_bounds(x, y) ? grass_[static_cast<std::size_t>(y) * width_ + x] : 0;
}

std::size_t Simulation::grass_tufts() const {
    std::size_t total = 0;
    for (const int tufts : grass_) total += static_cast<std::size_t>(tufts);
    return total;
}

std::pair<std::vector<int>, std::vector<int>> Simulation::starting_groups(int population) {
    // Each group's species at random, then its size: Grazer group for grazers, so that the hunters' prey outnumber
    // them from the start, else SPAWN_GROUP; never more than the population left, nor leaving a group too small.
    const int smallest = SPAWN_GROUP[0], largest = SPAWN_GROUP[1];
    std::vector<int> species, sizes;
    int remaining = population;
    while (remaining > 0) {
        const int kind = 1 + static_cast<int>(rng().randrange(3));  // an animal: the plants start in the biomes alone
        int size = remaining;
        if (kind == static_cast<int>(Species::Grazer)) {
            size = std::min(std::max(1, GRAZER_SPAWN_GROUP), remaining);
            if (remaining - size < smallest) size = remaining;  // rather than leave a group too small
        }
        else if (remaining > largest) size = static_cast<int>(rng().randint(smallest, std::min(largest, remaining - smallest)));
        species.push_back(kind);
        sizes.push_back(size);
        remaining -= size;
    }
    return {species, sizes};
}

std::vector<std::vector<int>> Simulation::zones() const {
    std::vector<std::vector<int>> found;
    for (int y = 0; y < height_; ++y) {
        if (!found.empty() && zone_temperature(found.back().front(), height_) == zone_temperature(y, height_)) {
            found.back().push_back(y);
        } else {
            found.push_back({y});
        }
    }
    return found;
}

std::vector<int> Simulation::home_rows(int home) const {
    int nearest = std::numeric_limits<int>::max();
    for (int y = SPAWN_SPREAD; y < height_ - SPAWN_SPREAD; ++y) nearest = std::min(nearest, std::abs(zone_temperature(y, height_) - home));
    std::vector<int> rows;
    for (int y = SPAWN_SPREAD; y < height_ - SPAWN_SPREAD; ++y) {
        if (std::abs(zone_temperature(y, height_) - home) == nearest) rows.push_back(y);
    }
    return rows;
}

void Simulation::make_sea(double ocean, std::uint64_t seed) {
    // Value noise in octaves, each twice as fine and half as strong as the last, wrapping round east and west.
    PyRandom rng;
    rng.seed(seed ^ 0x5EA5EA5EA5EA5EA5ULL);  // its own stream, so the sea leaves the world's draws as they were
    const std::size_t area = static_cast<std::size_t>(width_) * height_;
    std::vector<double> level(area, 0.0);
    const int columns = std::max(2, static_cast<int>(1 / CONTINENT_BREADTH + 0.5));
    const int rows = std::max(1, static_cast<int>(static_cast<double>(columns) * height_ / width_ + 0.5));
    const auto smooth = [](double t) { return t * t * (3 - 2 * t); };
    double strength = 1.0;
    for (int octave = 0; octave < 4; ++octave, strength /= 2) {
        const int across = columns << octave, down = rows << octave;
        std::vector<double> lattice(static_cast<std::size_t>(across) * (down + 1));
        for (double& value : lattice) value = rng.random();
        const auto at = [&](int i, int j) { return lattice[static_cast<std::size_t>(j) * across + static_cast<std::size_t>(i % across)]; };
        for (int y = 0; y < height_; ++y) {
            const double fy = (y + 0.5) / height_ * down;
            const int j = std::min(down - 1, static_cast<int>(fy));
            const double ty = smooth(fy - j);
            for (int x = 0; x < width_; ++x) {
                const double fx = (x + 0.5) / width_ * across;
                const int i = static_cast<int>(fx);
                const double tx = smooth(fx - i);
                const double top = at(i, j) + (at(i + 1, j) - at(i, j)) * tx;
                const double bottom = at(i, j + 1) + (at(i + 1, j + 1) - at(i, j + 1)) * tx;
                level[static_cast<std::size_t>(y) * width_ + x] += strength * (top + (bottom - top) * ty);
            }
        }
    }
    // The lowest squares are sea, as many as the share asks.
    std::vector<std::size_t> order(area);
    for (std::size_t index = 0; index < area; ++index) order[index] = index;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return std::pair{level[a], a} < std::pair{level[b], b}; });
    sea_.assign(area, 0);
    const auto under = static_cast<std::size_t>(py_round(static_cast<double>(area) * ocean / 100));
    for (std::size_t index = 0; index < std::min(under, area); ++index) sea_[order[index]] = 1;
}

std::vector<std::vector<Cell>> Simulation::biomes() const {
    std::vector<int> band(static_cast<std::size_t>(height_));
    {
        int index = 0;
        for (const std::vector<int>& rows : zones()) {
            for (const int y : rows) band[static_cast<std::size_t>(y)] = index;
            ++index;
        }
    }
    const auto key = [&](int x, int y) { return std::pair{band[static_cast<std::size_t>(y)], sea(x, y)}; };
    std::vector<std::uint8_t> seen(static_cast<std::size_t>(width_) * height_, 0);
    std::vector<std::vector<Cell>> found;
    for (int y = 0; y < height_; ++y) {
        for (int x = 0; x < width_; ++x) {
            if (seen[static_cast<std::size_t>(y) * width_ + x]) continue;
            seen[static_cast<std::size_t>(y) * width_ + x] = 1;
            std::vector<Cell> biome{{x, y}};  // gathered breadth first, from its first square
            for (std::size_t next = 0; next < biome.size(); ++next) {
                const Cell here = biome[next];
                for (const auto [dx, dy] : {std::pair{0, -1}, std::pair{1, 0}, std::pair{0, 1}, std::pair{-1, 0}}) {
                    const int nx = py_mod(here.x + dx, width_), ny = here.y + dy;
                    if (ny < 0 || ny >= height_ || seen[static_cast<std::size_t>(ny) * width_ + nx] || key(nx, ny) != key(x, y)) continue;
                    seen[static_cast<std::size_t>(ny) * width_ + nx] = 1;
                    biome.push_back({nx, ny});
                }
            }
            if (static_cast<int>(biome.size()) >= BIOME_SIZE) found.push_back(std::move(biome));
        }
    }
    return found;
}

void Simulation::pregrow(int turns) {
    // Plain turns, with the plants alone (advance would stop at once, with no animals alive); then none of it counts.
    for (int turn = 0; turn < turns; ++turn) take_turn();
    turn_ = 0;
    deaths_ = 0;
    death_causes_ = {};
    death_tally_ = {};
    death_records_.clear();
    death_order_.clear();
    insights_ = {};
    census_ = {};
    update_climate();
}

void Simulation::spawn_biomes(bool plants) {
    // In every biome, BIOME_GROUPS groups of each species, native to it: the surface's own terrain (terrestrial on land,
    // aquatic at sea) and the zone's usual temperature its home; grazers by Grazer group, the rest SPAWN_GROUP.
    for (const std::vector<Cell>& biome : biomes()) {
        const bool wet = sea(biome.front().x, biome.front().y);
        const int home = zone_temperature(biome.front().y, height_);
        for (int set = 0; set < BIOME_GROUPS; ++set) {
            for (const Species species : {Species::Plant, Species::Omnivore, Species::Predator, Species::Grazer}) {  // the large group last
                if ((species == Species::Plant) != plants) continue;
                const int kind = static_cast<int>(species);
                Dna dna = make_dna(rng(), kind);
                dna.bits = (dna.bits & ~(std::uint64_t{0x3} << TEMPERATURE_SHIFT)) | static_cast<std::uint64_t>(home) << TEMPERATURE_SHIFT;
                dna = with_terrain(dna, wet ? Terrain::Aquatic : Terrain::Terrestrial);
                const int size = kind == static_cast<int>(Species::Grazer) ? std::max(1, GRAZER_SPAWN_GROUP)
                                                                           : static_cast<int>(rng().randint(SPAWN_GROUP[0], SPAWN_GROUP[1]));
                spawn_group(dna, size, nullptr, std::nullopt, true, {}, &biome);
            }
        }
    }
    if (plants || !has_sea()) return;
    // The avian and amphibious live on land and sea alike: BIOME_GROUPS groups of each animal in every temperature zone.
    for (const std::vector<int>& rows : zones()) {
        const int home = zone_temperature(rows.front(), height_);
        for (const Terrain terrain : {Terrain::Avian, Terrain::Amphibious}) {
            for (int set = 0; set < BIOME_GROUPS; ++set) {
                for (const Species species : {Species::Omnivore, Species::Predator, Species::Grazer}) {
                    const int kind = static_cast<int>(species);
                    Dna dna = make_dna(rng(), kind);
                    dna.bits = (dna.bits & ~(std::uint64_t{0x3} << TEMPERATURE_SHIFT)) | static_cast<std::uint64_t>(home) << TEMPERATURE_SHIFT;
                    dna = with_terrain(dna, terrain);
                    const int size = species == Species::Grazer ? std::max(1, GRAZER_SPAWN_GROUP) : static_cast<int>(rng().randint(SPAWN_GROUP[0], SPAWN_GROUP[1]));
                    spawn_group(dna, size, nullptr, std::nullopt, true, rows);
                }
            }
        }
    }
}

std::optional<Cell> Simulation::group_centre(Terrain terrain, const std::vector<int>& rows) {
    for (int tries = 0; tries < 1000; ++tries) {
        const int x = static_cast<int>(rng().randrange(SPAWN_SPREAD, width_ - SPAWN_SPREAD));
        const int y = rows.empty() ? static_cast<int>(rng().randrange(SPAWN_SPREAD, height_ - SPAWN_SPREAD))
                                   : rows[static_cast<std::size_t>(rng().randrange(static_cast<std::int64_t>(rows.size())))];
        if (suits(terrain, Cell{x, y})) return Cell{x, y};
    }
    return std::nullopt;
}

void Simulation::spawn_group(Dna dna, int size, const std::shared_ptr<const Brain>& brain,
                             const std::optional<PartialMind>& mind, bool native, const std::vector<int>& given_rows,
                             const std::vector<Cell>* biome) {
    // In one of the rows given, if any; otherwise, with SPAWN_AT_HOME, in its home zone; on land or sea as its terrain
    // allows. A world without sea starts with nothing but terrestrial Bitzkeys.
    if (native && !has_sea()) dna = with_terrain(dna, Terrain::Terrestrial);
    const std::vector<int> rows = !given_rows.empty() || !SPAWN_AT_HOME ? given_rows : home_rows(decode_climate(dna).temperature);
    const Terrain terrain = decode_terrain(dna);
    const auto place = [&]() -> std::optional<Cell> {
        return biome ? (*biome)[static_cast<std::size_t>(rng().randrange(static_cast<std::int64_t>(biome->size())))] : group_centre(terrain, rows);
    };
    // A new world's grazers and hunters start apart: each group centred at least HUNTERS_APART from the other kind's.
    const auto kind = static_cast<Species>(decode_body(dna)[SpeciesTrait]);
    const bool grazers = kind == Species::Grazer, hunters = kind == Species::Omnivore || kind == Species::Predator;
    std::optional<Cell> centre;
    if (native && (grazers || hunters) && HUNTERS_APART > 0) {
        const std::vector<Cell>& others = grazers ? hunter_centres_ : grazer_centres_;
        int best = -1;
        for (int tries = 0; tries < APART_TRIES; ++tries) {
            const std::optional<Cell> found = place();
            if (!found) break;
            int nearest = std::numeric_limits<int>::max();
            for (const Cell& other : others) {
                const int across = std::abs(found->x - other.x);
                nearest = std::min(nearest, std::min(across, width_ - across) + std::abs(found->y - other.y));
            }
            if (!centre || nearest > best) {
                centre = found;
                best = nearest;
            }
            if (nearest >= HUNTERS_APART) break;
        }
    } else {
        centre = place();
    }
    if (!centre) return;  // nowhere it could live
    if (native && grazers) grazer_centres_.push_back(*centre);
    if (native && hunters) hunter_centres_.push_back(*centre);
    const int x = centre->x, y = centre->y;
    if (native) {  // tolerance is rare at the start
        for (const std::uint64_t flag : {HEAT_TOLERANCE, COLD_TOLERANCE}) {
            dna.bits = rng().random() < STARTING_TOLERANCE ? dna.bits | flag : dna.bits & ~flag;
        }
    }
    if (native && decode_body(dna)[SpeciesTrait] == static_cast<int>(Species::Plant)) {
        dna.bits = (dna.bits & ~(std::uint64_t{0x3} << TEMPERATURE_SHIFT)) |
                   static_cast<std::uint64_t>(zone_temperature(y, height_)) << TEMPERATURE_SHIFT;
    }
    const int space = 1 + decode_body(dna)[Size];
    for (int member = 0; member < size; ++member) {
        const int dx = static_cast<int>(rng().randint(-SPAWN_SPREAD, SPAWN_SPREAD));
        const int dy = static_cast<int>(rng().randint(-SPAWN_SPREAD, SPAWN_SPREAD));
        Cell aim{py_mod(x + dx, width_), y + dy};
        if (biome && std::find(biome->begin(), biome->end(), aim) == biome->end()) aim = Cell{x, y};  // kept in its biome
        auto spot = spot_near(aim, space, terrain);
        if (biome && spot && std::find(biome->begin(), biome->end(), *spot) == biome->end()) {
            // Crowded out of its biome: the nearest square of the biome with room instead, if there is one.
            std::optional<Cell> inside;
            int best = 0;
            for (const Cell& cell : *biome) {
                if (!suits(terrain, cell) || room_in(cell) < space) continue;
                const int across = std::abs(cell.x - aim.x);
                const int apart = std::min(across, width_ - across) + std::abs(cell.y - aim.y);
                if (!inside || apart < best) inside = cell, best = apart;
            }
            if (inside) spot = inside;
        }
        if (spot) {  // only where there is room
            add_agent(dna, spot->x, spot->y, brain ? std::make_shared<Brain>(*brain) : nullptr, mind);
        }
    }
}

Bitzkey& Simulation::add_agent(Dna dna, int x, int y, std::shared_ptr<Brain> brain, const std::optional<PartialMind>& mind) {
    auto agent = std::make_unique<Bitzkey>(next_identifier_, dna, x, y);
    agent->health = agent->max_health;
    if (mind) {
        for (int trait = 0; trait < TEMPERAMENT_COUNT; ++trait) {
            if (mind->traits[trait]) agent->mind[trait] = *mind->traits[trait];
        }
    }
    if (agent->species != Species::Plant) {  // plants need no brain
        const auto [depth, width] = brain_shape(agent->dna);
        if (!brain) brain = std::make_shared<Brain>(Brain::random(rng(), depth, width));
        else if (brain->depth() != depth || brain->width() != width) brain = std::make_shared<Brain>(brain->resized(depth, width));
        agent->brain = std::move(brain);
        attach(*agent);
    }
    agent->wet = sea(x, y);
    ++next_identifier_;
    if (agent->identifier >= lineage_first_) {
        const auto place = static_cast<std::size_t>(agent->identifier - lineage_first_);
        if (lineage_.size() <= place) lineage_.resize(place + 1);
        lineage_[place] = agent->dna;
    }
    if (in_bounds(x, y)) cell_at(x, y).push_back(agent.get());
    agents_.push_back(std::move(agent));
    return *agents_.back();
}

// ---------------------------------------------------------------------------------------------
// History


std::string_view kept_text(std::string_view text) {
    static std::set<std::string, std::less<>> kept;
    const auto found = kept.find(text);
    return found != kept.end() ? *found : *kept.emplace(text).first;
}

void remove_stale_histories() {
    std::error_code error;
    const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(STALE_HISTORY_HOURS);
    for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::temp_directory_path(error), error)) {
        // UTF-8, not the code page: another program's file may have a name the code page can't spell, which would throw.
        const std::u8string wide = entry.path().filename().u8string();
        const std::string_view name(reinterpret_cast<const char*>(wide.data()), wide.size());
        if (!name.starts_with(HISTORY_PREFIX) || !entry.is_directory(error)) continue;
        if (entry.last_write_time(error) < cutoff && !error) std::filesystem::remove_all(entry.path(), error);
    }
}

std::vector<Bitzkey*> Simulation::deploy(const std::vector<Imported>& bitzkeys, int x, int y) {
    std::vector<Bitzkey*> deployed;
    for (const Imported& bitzkey : bitzkeys) {
        const int space = 1 + decode_body(bitzkey.dna)[Size];
        for (int member = 0; member < DEPLOY_GROUP; ++member) {
            const int cell_x = x + static_cast<int>(rng().randint(-SPAWN_SPREAD, SPAWN_SPREAD));
            const int cell_y = y + static_cast<int>(rng().randint(-SPAWN_SPREAD, SPAWN_SPREAD));
            if (const auto spot = spot_near(Cell{cell_x, cell_y}, space, decode_terrain(bitzkey.dna))) {  // only where there is room
                deployed.push_back(&add_agent(bitzkey.dna, spot->x, spot->y, bitzkey.brain ? std::make_shared<Brain>(*bitzkey.brain) : nullptr,
                                              bitzkey.mind));
            }
        }
    }
    census_.forget_from(turn_);  // this turn again, as it now is
    take_census();
    return deployed;
}

void Simulation::rules_changed() {
    grass_regrowth_ = initial_grass_ * GRASS_REGROWTH;
    band_of_row_.clear();  // the bands are worked out again as the cells are next indexed
    update_climate();
    for (auto& agent : agents_) agent->derive();
}

void Simulation::advance() {
    if (end_reason() != EndReason::None) return;
    take_turn();
    if (on_turn) on_turn(*this);
}

EndReason Simulation::end_reason() const {
    const auto alive = living();
    if (std::none_of(alive.begin(), alive.end(), [](const Bitzkey* agent) { return agent->species != Species::Plant; })) {
        return EndReason::Extinct;
    }
    std::vector<std::uint8_t> taken(static_cast<std::size_t>(width_) * height_, 0);
    std::size_t occupied = 0;
    for (const Bitzkey* agent : alive) {
        if (!in_bounds(agent->x, agent->y)) {
            ++occupied;
            continue;
        }
        auto& cell = taken[static_cast<std::size_t>(agent->y) * width_ + agent->x];
        if (!cell) {
            cell = 1;
            ++occupied;
        }
    }
    return occupied >= static_cast<std::size_t>(width_) * height_ ? EndReason::Full : EndReason::None;
}

// ---------------------------------------------------------------------------------------------
// A turn

std::string_view Simulation::exposure(const Bitzkey& agent, double here) {
    return here > agent.climate.temperature ? "froze" : "overheated";
}

void Simulation::find_watered() {
    // Hot land within WATERED_REACH steps of the sea or a river, by steps across the squares (the map wraps east to west).
    const std::size_t area = static_cast<std::size_t>(width_) * height_;
    watered_.assign(area, 0);
    near_water_.assign(area, 0);
    watered_rows_.assign(static_cast<std::size_t>(height_), 0);
    watered_reach_ = WATERED_REACH;
    watered_sea_ = sea_.size();
    watered_rivers_ = river_version_;
    const bool rivers = rift_.size() == area && rift_squares_ > 0;
    if ((sea_.size() != area && !rivers) || WATERED_REACH <= 0) return;
    std::vector<int> steps(area, -1);
    std::vector<std::size_t> frontier;
    for (std::size_t cell = 0; cell < area; ++cell) {
        if ((sea_.size() == area && sea_[cell]) || (rivers && river_at(static_cast<int>(cell % width_), static_cast<int>(cell / width_)))) {
            steps[cell] = 0;
            frontier.push_back(cell);
        }
    }
    for (std::size_t next = 0; next < frontier.size(); ++next) {
        const std::size_t cell = frontier[next];
        if (steps[cell] >= WATERED_REACH) continue;
        const int x = static_cast<int>(cell % width_), y = static_cast<int>(cell / width_);
        for (const auto [dx, dy] : {std::pair{1, 0}, std::pair{-1, 0}, std::pair{0, 1}, std::pair{0, -1}}) {
            if (y + dy < 0 || y + dy >= height_) continue;
            const std::size_t near = static_cast<std::size_t>(y + dy) * width_ + py_mod(x + dx, width_);
            if (steps[near] >= 0) continue;
            steps[near] = steps[cell] + 1;
            frontier.push_back(near);
        }
    }
    for (std::size_t cell = 0; cell < area; ++cell) {
        const int y = static_cast<int>(cell / width_);
        if (steps[cell] > 0) near_water_[cell] = 1;  // in any zone: a drought spares it
        if (steps[cell] > 0 && zone_temperature(y, height_) == Hot) {
            watered_[cell] = 1;
            ++watered_rows_[static_cast<std::size_t>(y)];
        }
    }
}

void Simulation::update_climate() {
    // How well grass grows in each row: fully where it is medium, less the further it has turned from
    // medium, and not at all a step away; but always fully on hot land near water.
    if (watered_reach_ != WATERED_REACH || watered_sea_ != sea_.size() || watered_rivers_ != river_version_) find_watered();  // a new reach, or a sea laid or loaded since, or rivers changed
    climate_.resize(static_cast<std::size_t>(height_));
    growth_.resize(static_cast<std::size_t>(height_));
    grass_rows_.clear();
    grass_reach_.clear();
    double reach = 0.0;
    for (int y = 0; y < height_; ++y) {
        const double temperature = temperature_at(y, height_, turn_);
        const double growth = std::max(0.0, 1 - std::abs(temperature - static_cast<int>(Medium)));
        climate_[static_cast<std::size_t>(y)] = temperature;
        growth_[static_cast<std::size_t>(y)] = growth;
        const double watered = static_cast<double>(watered_in_row(y)) / width_;
        const double row = growth + (1 - growth) * watered;  // the row's growth over all its squares
        if (row > 0) {
            grass_rows_.push_back(y);
            reach += row;
            grass_reach_.push_back(reach);
        }
    }
}

void Simulation::take_turn() {
    auto clock = std::chrono::steady_clock::now();
    ++turn_;
    update_climate();
    const auto indexing = std::chrono::steady_clock::now();
    index_cells();
    timings.index += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - indexing).count();
    if (turn_ % std::max(1, LAND_TURNS) == 0) {
        count_lands();
        count_welcomes();
        recognise_leaders();
    }
    for (const auto& agent : agents_) {  // a body some cost starved, its death not yet recorded: recorded now
        agent->trail.clear();             // last turn's way is forgotten
        if (!agent->died_turn && !agent->alive()) die(*agent, agent->hunger >= 100 ? "starved" : "killed");
    }
    std::vector<Bitzkey*> order = living();
    std::vector<Bitzkey*> thinkers;
    batching_deeds_ = true;  // the deeds seen in upkeep, taken in together at its end
    plants_ = static_cast<int>(std::count_if(order.begin(), order.end(),
                                             [](const Bitzkey* agent) { return agent->species == Species::Plant; }));
    population_ = static_cast<int>(order.size()) - plants_;
    rng().shuffle(order);
    // What each needs that no other changes this turn's upkeep, on every core at once: whether its season to breed has
    // come, and the living parents near enough to shelter it (positions stay put until the animals act, so only
    // whether they are still alive when its turn comes is left to see).
    struct Ahead {
        std::array<const Bitzkey*, 2> shelter{};
        bool in_heat = false;
    };
    std::vector<Ahead> ahead(order.size());
    std::vector<std::size_t> places(order.size());
    std::iota(places.begin(), places.end(), std::size_t{0});
    std::for_each(std::execution::par, places.begin(), places.end(), [&](std::size_t place) {
        const Bitzkey& agent = *order[place];
        if (agent.species == Species::Plant) return;
        ahead[place].in_heat = heat(agent);
        std::size_t kept = 0;
        for (const int parent : {agent.mother, agent.father}) {
            const Bitzkey* found = parent >= 0 ? find_agent(parent) : nullptr;
            if (found && found->alive() && distance(found->x, found->y, agent.x, agent.y) <= SHELTER_REACH) ahead[place].shelter[kept++] = found;
        }
    });
    const double before = lap(clock);
    timings.ahead += before;
    timings.upkeep += before;
    // Each in its turn: one by one, or tile by tile on every core (see in_tiles). In tiles, a birth waits until all
    // are through (the world's list of animals grows only then), and the thinkers are gathered in the turn's order.
    std::vector<char> bearing(order.size(), 0), thinks(order.size(), 0);
    const auto keep = [&](std::size_t place) {
        Bitzkey* agent = order[place];
        if (!agent->alive()) return;
        const double full = agent->max_health, share_before = std::max(0.0, agent->health) / full;
        agent->age += 1;
        agent->grow();
        agent->health = std::min(agent->health, agent->max_health);  // growing old, it grows feeble
        if (agent->max_health != full) {  // grown out of infancy, or into old age: the change in its health's share is no lesson
            agent->last_wellbeing += std::max(0.0, agent->health) / agent->max_health - share_before;
        }
        const bool plant = agent->species == Species::Plant;
        const double here = in_bounds(agent->x, agent->y) ? climate_[static_cast<std::size_t>(agent->y)] : Medium;
        const auto& shelter = ahead[place].shelter;
        const bool sheltered = agent->infant() && std::any_of(shelter.begin(), shelter.end(), [](const Bitzkey* parent) {
                                   return parent && parent->alive();
                               });
        const bool covered = sheltered || shelter_at(agent->x, agent->y) || warmed_by_fire(*agent, here);  // a sheltered infant, or one in a shelter, feels no weather
        const double steps = covered ? 0.0 : agent->climate_steps(here);
        const bool hungrier = steps > 0 && (!plant || here < agent->climate.temperature);  // out of its temperature; a plant, too hot
        const double share = agent->exposure_share(here);  // less for the hardy
        // The extra food it needs rises with the weather's turning, to the full amount a step away.
        const double burn = agent->burn_now() * (hungrier ? 1 + (CLIMATE_HUNGER - 1) * share * std::min(1.0, steps) : 1.0);
        agent->hunger = std::min(100.0, agent->hunger + agent->digest(burn));  // meat lasts; hunger stops at full
        if (agent->cooldown) agent->cooldown -= 1;
        // A wagon two had hitched at once, before one alone could: it is the last one's, and the other's no longer.
        if (agent->wagon >= 0 && wagons_[static_cast<std::size_t>(agent->wagon)].hitched_to != agent->identifier) agent->wagon = -1;
        if (agent->carried_meat + agent->carried_fruit > 0 && rng().random() < CARRIED_SPOIL) {  // raw food carried goes off
            --(agent->carried_meat > 0 ? agent->carried_meat : agent->carried_fruit);
        }
        if (agent->health < agent->max_health && agent->hunger < 65) agent->heal(0.005 * (in_own_land(*agent) ? 1 + LAND_HEALING : 1.0));
        // A tenth of its health a step, part steps in part; a plant takes one step in its stride, and is
        // hurt more and more as the weather turns toward a second, to full harm two away.
        const double felt = plant ? std::max(0.0, std::min(steps, 2 * (steps - 1))) : steps;
        // An animal endures the weather awhile, uneasy but unharmed, the more resilient the longer, and twice as
        // long weather it is hardy to.
        const int home = agent->climate.temperature;
        const bool hardy = here != home && (here > home ? agent->climate.cold : agent->climate.heat);
        const double grace = plant ? 0.0 : WEATHER_GRACE * DAY_LENGTH * (0.5 + agent->feeling(Resilience)) * (hardy ? 2 : 1);
        agent->weathered = felt > 0 ? agent->weathered + 1 : std::max(0.0, agent->weathered - 1);
        // Choosing to sit the weather out hurts the more (Resting exposure); resting asleep or spent was no choice.
        const double resting = agent->has_last_senses && agent->last_choice == Rest && !agent->last_forced ? RESTING_EXPOSURE : 1.0;
        if (felt > 0 && agent->weathered > grace) agent->health -= CLIMATE_DAMAGE * felt * share * resting * agent->max_health;
        const bool starving = agent->hunger >= 100;
        if (starving) agent->health -= STARVING_DAMAGE * (1 + SIZE_STARVING * agent->physique(Size)) * agent->max_health;  // it wastes away, the larger the faster
        if (agent->health <= 0) {  // starving, and hungrier out of its temperature, it died of exposure
            die(*agent, starving && !hungrier ? "starved" : exposure(*agent, here));
            return;
        }
        if (dies_of_age(*agent)) {
            die(*agent, "old age");
            return;
        }
        if (plant) {
            agent->hunger = std::max(0.0, agent->hunger - 1.5);
            if (steps >= 0.5) {  // nearer another temperature than its own, a plant neither grows nor seeds
                agent->last_action = "withering";
                return;
            }
            agent->health = std::min(agent->max_health, agent->health + agent->max_health * PLANT_REGROWTH);
            if (agent->fruit >= 0 && dawn(agent->x)) {  // fruit each morning, until full
                const int grown = morning_fruit(*agent);
                agent->fruit += grown;
                if (agent->fruit >= fruit_capacity(*agent)) agent->fruit = -1;
                if (agent->picked_by >= 0 && REGROWTH_JOY > 0) {  // its last picker, seeing it bear again, is glad of it
                    const auto glad = [this, agent, grown, picked_by = agent->picked_by] {  // as far off as the picker sees
                        Bitzkey* picker = find_agent(picked_by);
                        if (picker && picker->alive() && distance(picker->x, picker->y, agent->x, agent->y) <= picker->sight) {
                            picker->reward += REGROWTH_JOY * grown;  // the gladder the more it bears
                            note_first("regrowth_joy", picker->species, picker->identifier);
                        }
                    };
                    if (!later(glad)) glad();
                }
                agent->picked_by = -1;
            }
            agent->last_action = "photosynthesized";
            seed_plant(*agent);
            return;
        }
        agent->in_heat = ahead[place].in_heat;
        if (agent->due_turn && *agent->due_turn <= turn_) {
            if (acting_) {
                bearing[place] = 1;
            } else {
                const auto began = std::chrono::steady_clock::now();
                give_birth(*agent);
                timings.births += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
            }
        }
        agent->seen_success *= SOCIAL_MEMORY;
        agent->seen_failure *= std::pow(SOCIAL_MEMORY, 1 + RESILIENCE * (2 * agent->feeling(Resilience) - 1));  // got over sooner
        settle(*agent);
        nurse(*agent);
        trespass(*agent);
        if (agent->hunger >= 80) experience(*agent, Starving);
        thinks[place] = 1;
    };
    // In tiles, none touches further than it nurses, shelters, is warmed or shaded from, and none moves.
    const int near = std::max({NURSING_REACH, SHELTER_REACH, FIRE_REACH, LIGHT_RADIUS, 2});
    if (!in_tiles(order, near, 0, keep)) {
        for (std::size_t place = 0; place < order.size(); ++place) keep(place);
    }
    for (std::size_t place = 0; place < order.size(); ++place) {
        if (bearing[place] && order[place]->alive()) {
            const auto began = std::chrono::steady_clock::now();
            give_birth(*order[place]);
            timings.births += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        }
        if (thinks[place]) thinkers.push_back(order[place]);
    }
    timings.upkeep += lap(clock);
    witness_deeds();
    const double seen = lap(clock);
    timings.upkeep_seen += seen;
    timings.upkeep += seen;
    think_all(thinkers);
    clock = std::chrono::steady_clock::now();

    disasters_turn();
    germinate();
    wither_grass();
    const double whole = std::floor(grass_regrowth_);
    const double fraction = grass_regrowth_ - whole;
    sow(static_cast<int>(whole) + ((fraction != 0.0 && rng().random() < fraction) ? 1 : 0));
    for (auto& agent : agents_) {
        // no longer fresh by next turn: it rots
        if (agent->died_turn && turn_ - *agent->died_turn >= FRESH_KILL_TURNS) agent->meat = std::max(0.0, agent->meat - agent->rot);
    }
    if (any_piles_) spoil_piles();
    settle_told();
    settle_windfalls();
    drop_windfall();
    if (!caches_.empty()) dig_caches();
    startle_all();
    go_fallow();
    rot_works();
    for (const auto& agent : agents_) {  // bodies rotted away, not eaten to the last portion, may feed a new plant
        if (agent->died_turn && turn_ - *agent->died_turn >= CORPSE_TURNS && agent->species != Species::Plant && agent->portions > 0 &&
            CORPSE_PLANT && rng().random() < CORPSE_PLANT) {
            seed_corpse(*agent);
        }
    }
    for (auto& agent : agents_) {
        if (agent->died_turn && turn_ - *agent->died_turn >= CORPSE_TURNS) {
            mating_departed_[static_cast<std::size_t>(agent->species)].add(*agent);  // its counts kept for the probe
            departed_.push_back(std::move(agent));
        }
    }
    std::erase_if(agents_, [](const std::unique_ptr<Bitzkey>& agent) { return !agent; });
    identifiers_.clear();  // out of step with them now
    insights_.decay();
    take_census();
    free_the_dead();
    timings.after += lap(clock);
}

int Simulation::morning_fruit(Bitzkey& plant) {
    if (!arable_at(plant.x, plant.y)) return 1;
    const std::size_t cell = static_cast<std::size_t>(plant.y) * width_ + plant.x;
    if (!fertilized_[cell]) return ARABLE_FRUIT;
    fertilized_[cell] = 0;  // the bone spent on it
    return ARABLE_FRUIT * FERTILIZED_FRUIT;
}

void Simulation::restart_census() {
    census_ = {};
    std::vector<int> identifiers;
    for (const Bitzkey* agent : living()) identifiers.push_back(agent->identifier);
    census_.record(turn_, std::move(identifiers));
}

void Simulation::take_census() {
    std::vector<int> identifiers;
    for (const Bitzkey* agent : living()) identifiers.push_back(agent->identifier);
    if (census_.record(turn_, std::move(identifiers))) forget_before(census_.snapshots().front().turn);
    forget_old_deaths();
    constexpr int DIARY_LOOK = 100;  // turns between looks
    if (turn_ % DIARY_LOOK == 0) look_for_firsts();
}

void Simulation::note_first(std::string_view event, Species species, int who, std::string_view craft) {
    if (ActingTile* tile = acting_) {  // acting side by side: kept, to be written in the tiles' order
        tile->firsts.push_back({0, std::string(event), species, who, std::string(craft)});
        return;
    }
    if (noting_firsts_) {  // witnessing side by side: kept, to be written in the order seen
        noting_firsts_->push_back({noting_order_, std::string(event), species, who, std::string(craft)});
        return;
    }
    static std::mutex writing;  // animals act side by side
    const std::lock_guard lock(writing);
    const std::string_view kind = species_name(species);
    for (const Milestone& entry : diary_) {
        if (entry.event == event && entry.species == kind && entry.craft == craft) return;
    }
    diary_.push_back({turn_, std::string(event), std::string(kind), std::string(craft), who});
}

void Simulation::look_for_firsts() {
    constexpr std::array<Species, 3> KINDS = {Species::Grazer, Species::Omnivore, Species::Predator};
    std::array<bool, 3> alive{};
    for (const Bitzkey* agent : living()) {
        for (std::size_t kind = 0; kind < KINDS.size(); ++kind) {
            if (agent->species != KINDS[kind]) continue;
            alive[kind] = true;
            if (agent->age > AGEING * agent->lifespan) note_first("first_elder", agent->species, agent->identifier);
        }
    }
    for (std::size_t kind = 0; kind < KINDS.size(); ++kind) {
        if (kinds_seen_[kind] && !alive[kind]) note_first("extinct", KINDS[kind], -1);
        kinds_seen_[kind] = alive[kind];
    }
}

void Simulation::forget_old_deaths() {
    const int start = turn_ - RECENT_DEATH_TURNS;
    while (!death_order_.empty() && death_order_.front().first < start) {  // oldest first, so only those forgotten are looked at
        const auto [turn, identifier] = death_order_.front();
        death_order_.pop_front();
        forget_death(turn, identifier);
    }
    if (turn_ % KILLERS_LET_GO == 0) {
        death_tally_.let_go([this](int identifier) {
            const Bitzkey* killer = find_agent(identifier);
            return killer && killer->alive();
        });
    }
}

void Simulation::forget_before(int start) {
    while (!death_order_.empty() && death_order_.front().first < start) {  // oldest first, so only those forgotten are looked at
        const auto [turn, identifier] = death_order_.front();
        death_order_.pop_front();
        forget_death(turn, identifier);
    }
    int first = next_identifier_;
    for (const int identifier : census_.snapshots().front().identifiers) first = std::min(first, identifier);
    // Any kept death before the graph's start was alive then, and in its first snapshot, unless it died that
    // very turn; any born since has a later identifier.
    for (const auto& [turn, identifier] : death_order_) {
        if (turn > start) break;
        first = std::min(first, identifier);
    }
    for (const auto& agent : agents_) first = std::min(first, agent->identifier);
    if (first <= lineage_first_) return;
    const std::size_t gone = std::min(lineage_.size(), static_cast<std::size_t>(first - lineage_first_));
    lineage_.erase(lineage_.begin(), lineage_.begin() + static_cast<std::ptrdiff_t>(gone));
    lineage_first_ = first;
}

void Simulation::forget_death(int turn, int identifier) {
    const auto found = death_records_.find(identifier);
    if (found != death_records_.end() && found->second.turn == turn) death_records_.erase(found);
}

void Simulation::order_deaths() {
    std::vector<std::pair<int, int>> order;
    order.reserve(death_records_.size());
    for (const auto& [identifier, death] : death_records_) order.emplace_back(death.turn, identifier);
    std::sort(order.begin(), order.end());
    death_order_.assign(order.begin(), order.end());
}

void Simulation::index_bands() {
    // The band each row lies in, and for each home temperature and row, the home band nearest: of the
    // bands whose usual temperature is nearest home, the one nearest the row, the upper on a tie.
    const std::vector<std::vector<int>> bands = zones();
    band_of_row_.clear();
    std::vector<int> temperatures;
    for (std::size_t band = 0; band < bands.size(); ++band) {
        for (std::size_t row = 0; row < bands[band].size(); ++row) band_of_row_.push_back(static_cast<int>(band));
        temperatures.push_back(zone_temperature(bands[band].front(), height_));
    }
    home_band_.assign(TEMPERATURES.size(), std::vector<int>(static_cast<std::size_t>(height_), 0));
    for (int home = 0; home < static_cast<int>(TEMPERATURES.size()); ++home) {
        int nearest = std::numeric_limits<int>::max();
        for (const int temperature : temperatures) nearest = std::min(nearest, std::abs(temperature - home));
        for (int y = 0; y < height_; ++y) {
            int best = -1, best_distance = 0;
            for (std::size_t band = 0; band < bands.size(); ++band) {
                if (std::abs(temperatures[band] - home) != nearest) continue;
                const int distance = std::max({0, bands[band].front() - y, y - bands[band].back()});
                if (best < 0 || distance < best_distance) best = static_cast<int>(band), best_distance = distance;
            }
            home_band_[static_cast<std::size_t>(home)][static_cast<std::size_t>(y)] = best;
        }
    }
}

void Simulation::index_cells() {
    {  // how well each is regarded by the living who know it
        // Where each acquaintance stands in agents_ (kept in identifier order), found on every core at once; then the
        // regards summed in the order they are held, one by one, as a tally by identifier would sum them.
        std::vector<std::size_t> starts(agents_.size() + 1, 0);
        for (std::size_t at = 0; at < agents_.size(); ++at) {
            starts[at + 1] = starts[at] + (agents_[at]->alive() ? agents_[at]->known.size() : 0);
        }
        std::vector<std::ptrdiff_t> places(starts.back());  // of each acquaintance, or -1 for one no longer held
        std::vector<std::size_t> each(agents_.size());
        std::iota(each.begin(), each.end(), std::size_t{0});
        std::for_each(std::execution::par, each.begin(), each.end(), [&](std::size_t at) {
            const Bitzkey& one = *agents_[at];
            if (!one.alive()) return;
            for (std::size_t k = 0; k < one.known.size(); ++k) {
                const int wanted = one.known[k].identifier;
                const auto found = std::lower_bound(agents_.begin(), agents_.end(), wanted,
                                                    [](const std::unique_ptr<Bitzkey>& agent, int id) { return agent->identifier < id; });
                places[starts[at] + k] = found != agents_.end() && (*found)->identifier == wanted ? found - agents_.begin() : -1;
            }
        });
        std::vector<double> sums(agents_.size(), 0.0);
        std::vector<int> counts(agents_.size(), 0);
        for (std::size_t at = 0; at < agents_.size(); ++at) {
            const Bitzkey& one = *agents_[at];
            if (!one.alive()) continue;
            for (std::size_t k = 0; k < one.known.size(); ++k) {
                const std::ptrdiff_t place = places[starts[at] + k];
                if (place < 0) continue;
                sums[static_cast<std::size_t>(place)] += one.known[k].regard;
                ++counts[static_cast<std::size_t>(place)];
            }
        }
        for (std::size_t at = 0; at < agents_.size(); ++at) {
            agents_[at]->regarded = counts[at] ? sums[at] / counts[at] : 0.0;
        }
    }
    {  // each species' cuts for envy, taking and giving, at those levels of its living, ranked
        std::array<std::array<std::vector<double>, 3>, 4> drives;
        for (const auto& one : agents_) {
            if (!one->alive() || one->species == Species::Plant) continue;
            auto& these = drives[static_cast<std::size_t>(one->species)];
            these[0].push_back(envy_drive(*one));
            these[1].push_back(take_drive(*one));
            these[2].push_back(give_drive(*one));
        }
        const auto cut = [](std::vector<double>& values, double level) {
            if (values.empty()) return 2.0;
            const auto at = values.begin() + static_cast<std::ptrdiff_t>(std::clamp(level, 0.0, 1.0) * static_cast<double>(values.size() - 1));
            std::nth_element(values.begin(), at, values.end());
            return *at;
        };
        for (std::size_t kind = 0; kind < drives.size(); ++kind) {
            envy_cut_[kind] = cut(drives[kind][0], ENVY_LEVEL);
            take_cut_[kind] = cut(drives[kind][1], TAKE_LEVEL);
            give_cut_[kind] = cut(drives[kind][2], GIVE_LEVEL);
        }
    }
    identifiers_.clear();
    for (const auto& agent : agents_) identifiers_.push_back(agent->identifier);
    for (auto& cell : cells_) cell.clear();
    for (auto& cell : carrion_) cell.clear();
    carrion_count_ = 0;
    for (auto& cell : kills_) cell.clear();
    kill_count_ = 0;
    any_piles_ = std::any_of(piles_.begin(), piles_.end(), [](const std::vector<int>& piles) {
        return std::any_of(piles.begin(), piles.end(), [](int portions) { return portions > 0; });
    });
    if (band_of_row_.size() != static_cast<std::size_t>(height_)) index_bands();
    const std::size_t band_count = band_of_row_.empty() ? 0 : static_cast<std::size_t>(band_of_row_.back()) + 1;
    band_plants_.assign(band_count, 0);
    band_grass_.assign(band_count, 0.0);
    for (int y = 0; y < height_ && band_count; ++y) {  // each band's standing grass
        double tufts = 0.0;
        for (int x = 0; x < width_; ++x) tufts += grass_at(x, y);
        band_grass_[static_cast<std::size_t>(band_of_row_[static_cast<std::size_t>(y)])] += tufts;
    }
    band_grazers_.assign(band_count, 0);
    band_prey_.assign(band_count, 0);
    band_predators_.assign(band_count, 0);
    band_omnivores_.assign(band_count, 0);
    band_omnivore_prey_.assign(band_count, 0);
    for (const auto& agent : agents_) {
        if (!in_bounds(agent->x, agent->y)) continue;
        agent->wet = sea(agent->x, agent->y);
        if (agent->alive()) {
            cell_at(agent->x, agent->y).push_back(agent.get());
            if (agent->species == Species::Plant) {
                ++band_plants_[static_cast<std::size_t>(band_of_row_[static_cast<std::size_t>(agent->y)])];
            } else {
                const auto home = static_cast<std::size_t>(home_band_[static_cast<std::size_t>(agent->climate.temperature)][static_cast<std::size_t>(agent->y)]);
                if (agent->species == Species::Grazer) ++band_grazers_[home];
                else if (agent->species == Species::Predator) ++band_predators_[home];
                else ++band_omnivores_[home];
                const auto here = static_cast<std::size_t>(band_of_row_[static_cast<std::size_t>(agent->y)]);
                if (agent->species == Species::Grazer || agent->species == Species::Omnivore) ++band_prey_[here];  // what predators live on
                if (agent->species == Species::Grazer || agent->species == Species::Predator) ++band_omnivore_prey_[here];  // what omnivores hunt
            }
        } else if (fresh(*agent)) {
            if (agent->species != Species::Plant) {
                kills_[static_cast<std::size_t>(agent->y) * width_ + agent->x].push_back(agent.get());
                ++kill_count_;
            }
        } else if (agent->meat > 0) {
            carrion_[static_cast<std::size_t>(agent->y) * width_ + agent->x].push_back(agent.get());
            ++carrion_count_;
        }
    }
    living_.fill(0);
    for (const auto& agent : agents_) {
        if (agent->alive()) ++living_[static_cast<std::size_t>(agent->species)];
    }
    for (const auto& agent : agents_)  // in want of food enough to breed (see HOSTILITY_IN_WANT)
        agent->in_want = agent->alive() && agent->species != Species::Plant && !well_fed(*agent);
    const int predators = living_[static_cast<std::size_t>(Species::Predator)];
    double glut = PREDATOR_GLUT > 0 ? std::max(0.0, static_cast<double>(predators - PREDATOR_GLUT) / PREDATOR_GLUT) : 0.0;
    const double famine_line = 2.0 * RARE_PREY / 100 * predators;  // and prey dying out: from twice the rare line, other kinds by it, its own by none
    const int prey = living_[static_cast<std::size_t>(Species::Grazer)] + living_[static_cast<std::size_t>(Species::Omnivore)];
    if (famine_line > 0) glut = std::max(glut, std::min(2.0, 2.0 * (famine_line - prey) / famine_line));
    // Each its own, on every core at once: a scarce species breeds more cheaply, a glut of predators turns them on
    // one another, and a predator's infant is guarded while a grown one of its kind is close by.
    std::for_each(std::execution::par, agents_.begin(), agents_.end(), [&](const std::unique_ptr<Bitzkey>& agent) {
        if (!agent->alive() || agent->species == Species::Plant) return;
        agent->population = living_[static_cast<std::size_t>(agent->species)];
        agent->cost_share = scarcity_share(living_[static_cast<std::size_t>(agent->species)], agent->species);
        if (agent->species != Species::Predator) return;
        agent->glut = glut;
        agent->guarded = false;
        if (!agent->infant()) return;
        for (const Bitzkey* other : around(*agent, NURSING_REACH)) {
            if (other->species == Species::Predator && !other->infant() && same_kind(*agent, *other)) {
                agent->guarded = true;
                break;
            }
        }
    });
    for (auto& body : departed_) dead_bodies_.push_back(std::move(body));
    departed_.clear();
}

void Simulation::free_the_dead() {
    if (freeing_.valid()) freeing_.wait();  // the last turn's, done first
    if (dead_brains_.empty() && dead_bodies_.empty()) return;
    freeing_ = std::async(std::launch::async, [brains = std::move(dead_brains_), bodies = std::move(dead_bodies_)]() mutable {
        bodies.clear();
        brains.clear();
    });
    dead_brains_.clear();
    dead_bodies_.clear();
}

double Simulation::home_prey(const Bitzkey& predator) const {
    if (band_prey_.empty()) return 0.0;  // none before the cells are first indexed
    const auto band = static_cast<std::size_t>(home_band_[static_cast<std::size_t>(predator.climate.temperature)][static_cast<std::size_t>(predator.y)]);
    return static_cast<double>(band_prey_[band]) / std::max(1, band_predators_[band]);
}

bool Simulation::may_breed(const Bitzkey& agent, const Bitzkey& partner) const {
    return agent.can_breed() && partner.can_breed() && room() > 0 &&
           (!CROWDING_LIMIT || agent.generation == 0 || crowding(agent, partner, true) < CROWDING_LIMIT) &&  // its own kind crowds it, but for a world's first
           (!food_needed(agent) || food_supply(agent) >= food_needed(agent)) &&
           well_fed(agent) && !prey_rare(agent);
}

bool Simulation::prey_rare(const Bitzkey& agent) const {
    const auto count = [&](Species species) { return living_[static_cast<std::size_t>(species)]; };
    const double line = static_cast<double>(RARE_PREY) / 100 * agent.population;
    if (agent.species == Species::Predator) return count(Species::Grazer) + count(Species::Omnivore) < line;
    if (agent.species == Species::Omnivore) return count(Species::Grazer) + count(Species::Predator) < line;
    return false;
}

double Simulation::home_food(const Bitzkey& agent) const {
    if (agent.species == Species::Grazer) return home_plants(agent);
    return agent.species == Species::Predator ? home_prey(agent) : 0.0;
}

double Simulation::home_food_needed(const Bitzkey& agent) {
    return agent.species == Species::Grazer ? PLANTS_PER_GRAZER : agent.species == Species::Predator ? PREY_PER_PREDATOR : 0.0;
}

double Simulation::home_food_sense(const Bitzkey& agent) const { return home_fed(agent); }

double Simulation::home_fed(const Bitzkey& agent) const {
    if (agent.species == Species::Omnivore) {
        if (band_omnivores_.empty()) return 0.0;  // none before the cells are first indexed
        const auto band = static_cast<std::size_t>(home_band_[static_cast<std::size_t>(agent.climate.temperature)][static_cast<std::size_t>(agent.y)]);
        const double mouths = std::max(1, band_omnivores_[band]);
        return 0.5 * fed_share(band_plant_food(band, Species::Omnivore) / mouths, PLANTS_PER_GRAZER) +
               0.5 * fed_share(band_omnivore_prey_[band] / mouths, PREY_PER_PREDATOR);
    }
    if (agent.species == Species::Plant) return 0.0;
    return fed_share(home_food(agent), home_food_needed(agent), full_litter(agent));
}

double Simulation::home_plants(const Bitzkey& grazer) const {
    if (band_plants_.empty()) return 0.0;  // none before the cells are first indexed
    const auto band = static_cast<std::size_t>(home_band_[static_cast<std::size_t>(grazer.climate.temperature)][static_cast<std::size_t>(grazer.y)]);
    return band_plant_food(band, Species::Grazer) / std::max(1, band_grazers_[band]);
}

double Simulation::band_plant_food(std::size_t band, Species species) const {
    const double grass = band < band_grass_.size() ? band_grass_[band] : 0.0;
    return band_plants_[band] + GRAZING[static_cast<std::size_t>(species)] * STANDING_GRASS * grass / PLANT_MEALS;
}

bool Simulation::heat(const Bitzkey& agent) const {
    if (agent.species == Species::Plant || !in_bounds(agent.x, agent.y)) return true;
    // Turns until the next winter where it stands: of its hemisphere, or the nearer of the two on the equator.
    const int day = turn_ % YEAR_LENGTH;
    std::optional<int> until;
    for (const int quarter : {1, 3}) {
        if (!in_winter(agent.y, height_, quarter)) continue;
        const int start = quarter * YEAR_LENGTH / 4;
        const int turns = ((start - day) % YEAR_LENGTH + YEAR_LENGTH) % YEAR_LENGTH;
        if (!until || turns < *until) until = turns;
    }
    if (!until) return true;  // no winter ever comes here
    const auto species = static_cast<std::size_t>(agent.species);
    const double end = HEAT_CLOSEST[species] + HEAT_FORESIGHT * agent.feeling(Patience);
    const double begin = std::min(end + HEAT_LENGTH[species], 0.75);  // never through its own winter, a quarter of the year
    return *until > end * YEAR_LENGTH && *until <= begin * YEAR_LENGTH;
}

double babble_urge(const Bitzkey& agent) {  // the young and sociable, the more (see BABBLE)
    if (BABBLE <= 0 || BABBLE_AGE <= 0) return 0.0;
    return BABBLE * agent.feeling(Sociability) * std::max(0.0, 1.0 - static_cast<double>(agent.age) / BABBLE_AGE);
}

int call_reach(const Bitzkey& caller) {
    if (VOLUME > 0 && caller.volume == Whisper) return 0;  // heard by none but itself
    if (VOLUME > 0 && caller.volume == Speak) return std::max(1, SPEAK_REACH);  // by those beside it
    return std::min(MAX_CALL_REACH, std::max(1, static_cast<int>(py_round(CALL_REACH * (0.5 + caller.physique(Size))))));
}

Senses Simulation::deafened(const Senses& senses) {
    Senses deaf = senses;
    const auto clear = [&](int from, int to) {
        for (int sense = from; sense < to; ++sense) deaf[static_cast<std::size_t>(sense)] = 0.0;
    };
    clear(SenseHeardCall, SenseMemory);
    clear(SenseCallerKnown, SenseCallerRegard + 1);
    clear(SenseUtterance, SenseVoice + VOICE_SENSES);
    clear(SensePointed + PointedAny, SensePointed + PointedCloseness + 1);
    clear(SensePointed + Addressed, SensePointed + Addressed + 1);
    clear(SenseMeant, SenseMeant + LEXICON_SENSES);
    clear(SenseNamed, SenseNamed + NAME_SENSES);
    clear(SenseMeantDeed, SenseMeantDeed + ACTION_COUNT);
    clear(SenseHeardWish, SenseHeardWish + WISHES);
    clear(SenseUtterance2, SenseImagined);
    return deaf;
}

Senses Simulation::scrambled(const Senses& senses, int seed) {
    // The same call, the same length, its content drawn anew: its heard calls swapped among the five, each sound place
    // that sounded given a sound at whim, each unit likewise and known as no word; words, names and deed-words unknown.
    Senses out = senses;
    std::array<int, CALL_COUNT> order{};
    std::iota(order.begin(), order.end(), 0);
    for (int at = CALL_COUNT - 1; at > 0; --at) std::swap(order[static_cast<std::size_t>(at)], order[static_cast<std::size_t>(std::min(at, static_cast<int>(whim(seed ^ (0x5C00 + at), 7) * (at + 1))))]);
    for (int call = 0; call < CALL_COUNT; ++call) {
        for (int part = 0; part < HEARD_SENSES; ++part)
            out[static_cast<std::size_t>(heard_sense(FirstCall + order[static_cast<std::size_t>(call)], part))] = senses[static_cast<std::size_t>(heard_sense(FirstCall + call, part))];
    }
    int draw = 0;
    const auto redraw = [&](auto sense_of) {
        for (int place = 0; place < MAX_SOUNDS; ++place) {
            bool sounded = false;
            for (int sound = 0; sound < CALL_COUNT; ++sound) {
                sounded = sounded || senses[static_cast<std::size_t>(sense_of(place, sound))] != 0.0;
                out[static_cast<std::size_t>(sense_of(place, sound))] = 0.0;
            }
            if (sounded) out[static_cast<std::size_t>(sense_of(place, static_cast<int>(whim(seed ^ (0x5C20 + draw++), 7) * CALL_COUNT) % CALL_COUNT))] = 1.0;
        }
    };
    redraw([](int place, int sound) { return utterance_sense(place, sound); });
    redraw([](int place, int sound) { return utterance2_sense(place, sound); });
    for (int place = 0; place < MAX_UNITS; ++place) {
        bool sounded = false;
        for (int kind = 0; kind < UNIT_KINDS; ++kind) {
            sounded = sounded || senses[static_cast<std::size_t>(heard_unit_sense(place, kind))] != 0.0;
            out[static_cast<std::size_t>(heard_unit_sense(place, kind))] = 0.0;
        }
        if (sounded) out[static_cast<std::size_t>(heard_unit_sense(place, static_cast<int>(whim(seed ^ (0x5C40 + place), 7) * CALL_COUNT) % CALL_COUNT))] = 1.0;
    }
    for (int sense = SenseMeant; sense < SenseMeant + LEXICON_SENSES; ++sense) out[static_cast<std::size_t>(sense)] = 0.0;
    for (int sense = SenseNamed; sense < SenseNamed + NAME_SENSES; ++sense) out[static_cast<std::size_t>(sense)] = 0.0;
    for (int deed = 0; deed < ACTION_COUNT; ++deed) out[static_cast<std::size_t>(SenseMeantDeed + deed)] = 0.0;
    for (int wish = 0; wish < WISHES; ++wish) out[static_cast<std::size_t>(SenseHeardWish + wish)] = 0.0;
    return out;
}

Senses Simulation::reversed_units(const Senses& senses, int count) {
    Senses out = senses;
    count = std::clamp(count, 0, MAX_UNITS);
    for (int place = 0; place < count; ++place) {
        for (int kind = 0; kind < UNIT_KINDS; ++kind)
            out[static_cast<std::size_t>(heard_unit_sense(place, kind))] = senses[static_cast<std::size_t>(heard_unit_sense(count - 1 - place, kind))];
    }
    return out;
}

Senses Simulation::with_said(const Senses& senses, const std::array<MessageUnit, MAX_UNITS>& units, int count) {
    Senses out = senses;
    for (int place = 0; place < MAX_UNITS; ++place) {
        for (int kind = 0; kind < UNIT_KINDS; ++kind) out[static_cast<std::size_t>(said_sense(place, kind))] = 0.0;
    }
    for (int place = 0; place < std::min(count, MAX_UNITS); ++place) {
        const int unit = units[static_cast<std::size_t>(place)].unit;
        if (unit > UnitStop && unit < UNIT_CHOICES) out[static_cast<std::size_t>(said_sense(place, unit - 1))] = 1.0;
    }
    return out;
}

void Simulation::hear_units(const Bitzkey& hearer, const Bitzkey& caller, Senses& senses) {
    // The loudest call's units, place by place: the sound each began with, and for one it holds as a word, which kind.
    for (int place = 0; place < caller.unit_count && place < MAX_UNITS; ++place) {
        const MessageUnit& unit = caller.units[static_cast<std::size_t>(place)];
        if (unit.call < FirstCall) continue;
        senses[static_cast<std::size_t>(heard_unit_sense(place, unit.call - FirstCall))] = 1.0;
        const auto holds = [&](const std::vector<LexiconWord>& words) {
            return std::any_of(words.begin(), words.end(), [&](const LexiconWord& word) {
                return word.call == unit.call && word.sounds == unit.sounds && word.voice == heard_voice(hearer, caller);
            });
        };
        if (holds(hearer.lexicon)) senses[static_cast<std::size_t>(heard_unit_sense(place, UnitThing - 1))] = 1.0;
        if (holds(hearer.deeds)) senses[static_cast<std::size_t>(heard_unit_sense(place, UnitDeed - 1))] = 1.0;
        if (holds(hearer.names)) senses[static_cast<std::size_t>(heard_unit_sense(place, UnitName - 1))] = 1.0;
        if (holds(hearer.concepts)) senses[static_cast<std::size_t>(heard_unit_sense(place, UnitConcept - 1))] = 1.0;
    }
}

void Simulation::speak_units(const std::vector<Bitzkey*>& agents, const std::vector<int>& choices, const std::vector<Senses>& senses) {
    // Each that called this turn goes on, unit by unit, all its brains asked at once for each place (see MESSAGE_UNITS).
    std::vector<std::size_t> speaking;
    for (std::size_t index = 0; index < agents.size(); ++index) {
        Bitzkey& agent = *agents[index];
        agent.unit_count = 0;
        agent.units_stopped = false;
        if (MESSAGE_UNITS > 0 && agent.call >= FirstCall && agent.call_turn == turn_ && agent.brain) {
            agent.units_turn = turn_;
            speaking.push_back(index);
            if (agent.pair_turn == turn_) {  // its thing word first, after its wish word (see WISH_THING)
                agent.units[0] = MessageUnit{UnitThing, agent.pair_call, agent.pair_sounds};
                agent.unit_count = 1;
            }
        }
    }
    // The word it would say whole, of each kind, or none.
    const auto word_of = [this](const Bitzkey& agent, int unit, int choice) -> const LexiconWord* {
        const auto find = [](const std::vector<LexiconWord>& words, int thing) -> const LexiconWord* {
            for (const LexiconWord& word : words) {
                if (word.thing == thing) return &word;
            }
            return nullptr;
        };
        if (unit == UnitThing) return agent.point >= 0 && agent.point < OUTSIDE_SEEN ? find(agent.lexicon, agent.point) : nullptr;
        if (unit == UnitDeed) return find(agent.deeds, agent.point == PointSelf ? agent.point_one : choice);
        if (unit == UnitName) return agent.point == PointOne ? find(agent.names, agent.point_one) : nullptr;
        if (unit == UnitConcept) return find(agent.concepts, concept_on_mind(agent));
        return nullptr;
    };
    for (int place = 0; place < std::min(MESSAGE_UNITS, MAX_UNITS) && !speaking.empty(); ++place) {
        std::vector<Senses> asked(speaking.size());
        std::vector<std::size_t> order(speaking.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::for_each(std::execution::par, order.begin(), order.end(), [&](std::size_t at) {
            const Bitzkey& agent = *agents[speaking[at]];
            asked[at] = with_said(senses[speaking[at]], agent.units, agent.unit_count);
        });
        std::vector<Values> valued(asked.size());
        if (gpu_) {
            std::vector<gpu::BrainEngine::Handle> handles(asked.size());
            for (std::size_t at = 0; at < asked.size(); ++at) handles[at] = agents[speaking[at]]->gpu;
            try {
                gpu_->values(handles, asked, valued);
            } catch (const std::runtime_error& error) {
                leave_gpu(error);
            }
        }
        if (!gpu_) std::for_each(std::execution::par, order.begin(), order.end(), [&](std::size_t at) { valued[at] = agents[speaking[at]]->brain->values(asked[at]); });
        std::vector<std::size_t> going_on;
        for (std::size_t at = 0; at < speaking.size(); ++at) {
            Bitzkey& agent = *agents[speaking[at]];
            const int choice = choices[speaking[at]];
            if (agent.unit_count >= std::min(MESSAGE_UNITS, MAX_UNITS)) continue;  // said all it may (a pair begun for it)
            std::vector<int> outputs{unit_output(UnitStop)};
            for (int sound = 0; sound < CALL_COUNT; ++sound) outputs.push_back(unit_output(UnitSound + sound));
            for (const int unit : {UnitThing, UnitDeed, UnitName, UnitConcept}) {
                if (word_of(agent, unit, choice)) outputs.push_back(unit_output(unit));
            }
            double roll = whim(agent.identifier ^ (0x554E4954 + place), turn_);
            int picked = outputs[0];
            for (const auto& [output, chance] : choice_odds(valued[at], outputs, CALL_TEMPERATURE)) {
                roll -= chance;
                picked = output;
                if (roll < 0) break;
            }
            const int unit = picked - MESSAGE_UNIT;
            if (unit == UnitStop) {
                agent.units_stopped = true;
                continue;
            }
            MessageUnit& said = agent.units[static_cast<std::size_t>(agent.unit_count)];
            said = MessageUnit{};
            said.unit = unit;
            if (const LexiconWord* word = unit >= UnitThing ? word_of(agent, unit, choice) : nullptr) {
                said.call = word->call;
                said.sounds = word->sounds;
            } else {
                said.call = FirstCall + unit - UnitSound;
            }
            ++agent.unit_count;
            going_on.push_back(speaking[at]);
        }
        speaking = std::move(going_on);
    }
    for (const Bitzkey* agent : agents) {  // tallied, in their order
        if (agent->units_turn != turn_ || agent->call < FirstCall || agent->call_turn != turn_) continue;
        MessageTally& tally = message_tally_[static_cast<std::size_t>(agent->species)];
        ++tally.calls;
        tally.with_units += agent->unit_count > 0;
        tally.units += agent->unit_count;
        for (int place = 0; place < agent->unit_count; ++place) {
            const int unit = agent->units[static_cast<std::size_t>(place)].unit;
            ++tally.by_unit[static_cast<std::size_t>(unit)];
            if (place + 1 < agent->unit_count) {
                const int next = agent->units[static_cast<std::size_t>(place + 1)].unit;
                ++tally.pairs[static_cast<std::size_t>(unit - 1)][static_cast<std::size_t>(next - 1)];
            }
        }
        int last_word = -1;
        for (int place = 0; place < agent->unit_count; ++place) {
            const int unit = agent->units[static_cast<std::size_t>(place)].unit;
            if (unit < UnitThing) continue;
            if (last_word >= 0) {
                ++tally.word_pairs[static_cast<std::size_t>(last_word)][static_cast<std::size_t>(unit - UnitThing)];
                ++const_cast<Bitzkey*>(agent)->word_orders[static_cast<std::size_t>(last_word)][static_cast<std::size_t>(unit - UnitThing)];
            }
            last_word = unit - UnitThing;
        }
        if (agent->units_stopped || agent->unit_count < MESSAGE_UNITS) ++tally.by_unit[UnitStop];
    }
}

void Simulation::index_callers() {
    // Each square's callers of last turn, in the order its list holds them, each with how far its call carries: so
    // each listener, sensing, looks at those who called alone, rather than at all about it.
    const std::size_t area = cells_.size();
    caller_start_.assign(area + 1, 0);
    const bool counting = callers_turn_ != turn_;  // the calls of last turn, counted once (see volume_tally)
    callers_.clear();
    for (std::size_t cell = 0; cell < area; ++cell) {
        caller_start_[cell] = static_cast<int>(callers_.size());
        for (Bitzkey* other : cells_[cell]) {
            if (counting && other->alive() && other->call >= FirstCall && other->call_turn == turn_ - 1)
                ++volume_tally_[static_cast<std::size_t>(other->species)][static_cast<std::size_t>(std::clamp(other->wish_voice, 0, 3))][static_cast<std::size_t>(std::clamp(other->volume, 0, 3))];
            if (!DEAF && other->alive() && other->call >= FirstCall && other->call_turn == turn_ - 1) callers_.push_back({other, call_reach(*other)});  // see DEAF
        }
    }
    caller_start_[area] = static_cast<int>(callers_.size());
    callers_turn_ = turn_;
}

int gestation(int size) {
    return GESTATION[0] + static_cast<int>(static_cast<double>((GESTATION[1] - GESTATION[0]) * size) / TRAIT_MAX + 0.5);
}

void Simulation::seed_plant(Bitzkey& plant) {
    if (plant.hunger > SEED_HUNGER) return;
    // Plants compete for light: the more plants grow within LIGHT_RADIUS, the less likely a plant
    // is to seed, and with LIGHT_LIMIT it doesn't.
    const double least = SEED_CHANCE[0], most = SEED_CHANCE[1];
    const double roll = rng().random();
    const double chance = least + (most - least) * plant.physique(Fertility);
    if (roll >= chance) return;
    int shade = 0;
    for (const Bitzkey* other : around(plant, LIGHT_RADIUS)) shade += other->species == Species::Plant;
    if (roll >= chance * std::max(0.0, 1 - static_cast<double>(shade) / LIGHT_LIMIT)) return;
    const int reach = plant.terrain == Terrain::Avian ? std::min(MAX_SIGHT, static_cast<int>(SEED_REACH * AVIAN_SEED_REACH)) : SEED_REACH;
    const Offset offset = SIGHT_OFFSETS[static_cast<std::size_t>(rng().randrange(seed_offsets(reach)))];
    if (plant.y + offset.dy < 0 || plant.y + offset.dy >= height_) return;  // off the top or bottom of the map: the seed is lost
    const Cell cell{py_mod(plant.x + offset.dx, width_), plant.y + offset.dy};
    const auto fall = [this, &plant, cell] {  // where it falls may lie beyond the plant's tile
        if (!plant.alive() || !room_for_seedling(cell)) return;
        const Dna dna = evolved(plant.dna, cross(plant.dna, plant.dna, rng(), std::nullopt, mind_mutation_, body_mutation_, has_sea()));
        if (!suits(decode_terrain(dna), cell)) return;  // fallen in the sea, or on the land, where it can't grow
        plant.hunger += SEED_COST;
        plant.children += 1;
        plant.last_action = "seeded";
        if (!plant.alive()) die(plant, "seeded to death");  // it spent the last of its food on the seed
        seeds_.push_back({cell.x, cell.y, dna, plant.generation + 1, turn_});  // it lies PLANT_GESTATION turns before it can sprout
    };
    if (!later(fall)) fall();
}

void Simulation::nurse(Bitzkey& agent) {
    if (agent.species == Species::Plant || agent.infant() || !agent.alive()) return;
    Bitzkey* infant = nullptr;
    for (const Offset& offset : nearby_offsets(NURSING_REACH)) {  // as nearby() would list them, in the same order
        const auto* list = cell_if(agent.x + offset.dx, agent.y + offset.dy);
        if (!list) continue;
        for (Bitzkey* other : *list) {
            if (other != &agent && other->alive() && other->species == agent.species && other->infant() && other->hunger > 0 &&
                (!infant || other->hunger > infant->hunger)) {
                infant = other;
            }
        }
    }
    if (!infant) return;
    const double fed = std::min(infant->hunger, infant->burn);
    const double cost = fed * infant->stomach / agent.stomach;
    if (agent.hunger + cost >= NURSING_LIMIT) return;
    agent.hunger += cost;
    infant->hunger -= fed;
    note_deed(*infant, agent, FEEDING_DEED);
    deed_seen(agent, FEEDING_DEED, infant);
    agent.reward += help_felt(agent, regard_for(agent, *infant));
}

void Simulation::seed_corpse(const Bitzkey& corpse) {
    // A random plant genome, at home in the temperature where the body lay, and in its sea or on its land; it sprouts
    // as any seed does.
    Dna dna = make_dna(rng(), static_cast<int>(Species::Plant));
    dna.bits = (dna.bits & ~(std::uint64_t{0x3} << TEMPERATURE_SHIFT)) |
               static_cast<std::uint64_t>(zone_temperature(corpse.y, height_)) << TEMPERATURE_SHIFT;
    dna = with_terrain(dna, sea(corpse.x, corpse.y) ? Terrain::Aquatic : Terrain::Terrestrial);
    seeds_.push_back({corpse.x, corpse.y, dna, 0, turn_});
}

void Simulation::wither_grass() {
    // Grass dies back where it isn't medium: a tuft a cell every GRASS_DIEBACK turns, the cells
    // taking their turns in step. While a row turns away from medium, only some of its cells die back,
    // more as it turns further: each cell whose fixed threshold its shortfall passes.
    for (int y = 0; y < height_; ++y) {
        const double shortfall = 1 - growth_[static_cast<std::size_t>(y)];
        if (shortfall <= 0) continue;
        for (int x = 0; x < width_; ++x) {
            int& tufts = grass_[static_cast<std::size_t>(y) * width_ + x];
            if (tufts > 0 && !watered(x, y) && shortfall > dieback_threshold(x, y) && (x + y * width_ + turn_) % GRASS_DIEBACK == 0) tufts -= 1;
        }
    }
}

bool Simulation::room_for_seedling(Cell cell) const {
    if (rift_squares_ > 0 && rift_at(cell.x, cell.y)) return false;  // nothing takes root in a crevasse or river
    for (const Bitzkey* other : cells_[static_cast<std::size_t>(cell.y) * width_ + cell.x]) {
        if (other->alive()) return false;
    }
    int crowding = 0;  // the living plants within two squares, counted until there are too many
    for (const Offset& offset : nearby_offsets(2)) {
        const auto* list = cell_if(cell.x + offset.dx, cell.y + offset.dy);
        if (!list) continue;
        for (const Bitzkey* other : *list) {
            if (other->alive() && other->species == Species::Plant && ++crowding > PLANT_CROWDING) return false;
        }
    }
    return true;
}

void Simulation::sprout(Dna dna, Cell cell, int generation) {
    Bitzkey& seedling = add_agent(dna, cell.x, cell.y);
    seedling.hunger = SEEDLING_HUNGER;
    seedling.generation = generation;
    plants_ += 1;
}

namespace {
struct DisasterStream {  // splitmix64, as the windfalls draw
    std::uint64_t state;
    std::uint64_t next() {
        state += 0x9E3779B97F4A7C15ull;
        std::uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double unit() { return static_cast<double>(next() >> 11) / 9007199254740992.0; }
    int below(int n) { return n <= 0 ? 0 : static_cast<int>(next() % static_cast<std::uint64_t>(n)); }
};

double checked_share(std::optional<double> share, DisasterStream& draw, const char* what) {
    const double drawn = 0.1 + 0.8 * draw.unit();
    if (!share) return drawn;
    if (!(*share >= 0.1 && *share <= 0.9)) throw std::invalid_argument(std::string(what) + ": share must be 0.1 to 0.9");
    return *share;
}
}  // namespace

void Simulation::germinate() {
    // Seeds sprout once they have lain PLANT_GESTATION turns, their cell is at their temperature and
    // there is room, unless they have waited SEED_VIABILITY of a year, when they are dead.
    const double viable = SEED_VIABILITY * YEAR_LENGTH;
    // What becomes of each seed, decided on every core at once as the cells now stand; then, in their order, the
    // seedlings sprout. A seedling takes room as it sprouts, so one found room beforehand is looked at again; one
    // found none has none still, as sprouting only ever crowds a cell.
    enum Fate : std::uint8_t { Waits, Dies, Sprouts };
    std::vector<Fate> fates(seeds_.size());
    // In a drought the drought's share of the seeds that would sprout on dry land lie waiting for the rain, each drawn
    // apart from the world's draws (see DROUGHT_YEARS).
    const double parched = drought_share();
    const std::uint64_t rain = disaster_draw(6);
    std::vector<std::size_t> indices(seeds_.size());
    std::iota(indices.begin(), indices.end(), std::size_t{0});
    std::for_each(std::execution::par, indices.begin(), indices.end(), [&](std::size_t index) {
        const Seed& seed = seeds_[index];
        if (turn_ - seed.sown >= viable) fates[index] = Dies;
        else if (turn_ - seed.sown >= (fertilized_[static_cast<std::size_t>(seed.y) * width_ + seed.x] ? PLANT_GESTATION / 2 : PLANT_GESTATION) &&
                 std::abs(climate_[static_cast<std::size_t>(seed.y)] - decode_climate(seed.dna).temperature) < 0.5 &&
                 suits(decode_terrain(seed.dna), {seed.x, seed.y}) && room_for_seedling({seed.x, seed.y}) &&
                 !(parched > 0 && !near_water(seed.x, seed.y) && DisasterStream{rain + index * 0xA24BAED4963EE407ull}.unit() < parched)) {
            fates[index] = Sprouts;
        }
    });
    std::size_t kept = 0;  // those still waiting, kept in their order at the front
    for (std::size_t index = 0; index < seeds_.size(); ++index) {
        const Seed seed = seeds_[index];
        if (fates[index] == Sprouts && room_for_seedling({seed.x, seed.y})) {
            sprout(seed.dna, {seed.x, seed.y}, seed.generation);
            if (seed.sower >= 0 && SOWER_PRIDE > 0) {  // its sower, seeing it come up, is proud of it
                Bitzkey* sower = find_agent(seed.sower);
                if (sower && sower->alive() && distance(sower->x, sower->y, seed.x, seed.y) <= sower->sight) {
                    sower->reward += SOWER_PRIDE;
                    note_first("sower_pride", sower->species, sower->identifier);
                }
            }
            fertilized_[static_cast<std::size_t>(seed.y) * width_ + seed.x] = 0;  // the bone spent on it
        }
        else if (fates[index] != Dies) seeds_[kept++] = seed;
    }
    seeds_.resize(kept);
}

void Simulation::sow(int tufts) {
    // Grass grows only where it is medium, and less in a row turning to or from medium, by how medium
    // it is; on and around a corpse, it grows CORPSE_FERTILITY times as fast.
    if (grass_rows_.empty()) return;
    std::vector<std::uint8_t> fertile;
    for (const auto& corpse : agents_) {
        if (!corpse->died_turn) continue;
        if (fertile.empty()) fertile.assign(static_cast<std::size_t>(width_) * height_, 0);
        for (int dx = -1; dx <= 1; ++dx) {
            for (int dy = -1; dy <= 1; ++dy) {
                if (corpse->y + dy < 0 || corpse->y + dy >= height_) continue;  // no further than the top or bottom
                fertile[static_cast<std::size_t>(corpse->y + dy) * width_ + py_mod(corpse->x + dx, width_)] = 1;
            }
        }
    }
    // In a drought, of the grass that would grow on dry land the drought's share does not (watered land grows as
    // ever), drawn apart from the world's draws (see DROUGHT_YEARS).
    const double parched = drought_share();
    DisasterStream rain{disaster_draw(5)};
    for (int tuft = 0; tuft < tufts; ++tuft) {
        int x = static_cast<int>(rng().randrange(width_));
        const double aim = rng().random() * grass_reach_.back();
        const auto reached = std::upper_bound(grass_reach_.begin(), grass_reach_.end(), aim);
        const std::size_t row = std::min(static_cast<std::size_t>(reached - grass_reach_.begin()), grass_rows_.size() - 1);
        const int y = grass_rows_[row];
        if (growth(y) < 1 && watered_in_row(y)) {
            // A row part watered: each square by how well it grows, found from where the draw fell in the row, so
            // the sea draws nothing more from the world's stream.
            double left = (aim - (row ? grass_reach_[row - 1] : 0.0)) * width_;
            for (int across = 0; across < width_; ++across) {
                if (growth_at(across, y) <= 0) continue;
                x = across;
                if ((left -= growth_at(across, y)) < 0) break;
            }
        }
        const std::size_t at = static_cast<std::size_t>(y) * width_ + x;
        if (rift_squares_ > 0 && rift_[at]) continue;  // none grows in a crevasse or river
        if (parched > 0 && !near_water(x, y) && rain.unit() < parched) continue;
        grass_[at] += (!fertile.empty() && fertile[at]) ? CORPSE_FERTILITY : 1;
    }
}

// ---------------------------------------------------------------------------------------------
// Temperament, decisions and learning

void Simulation::experience(Bitzkey& agent, int event) {
    // Intellect sets how far, more for the moody and less for the steady. The resilient take fright less, and
    // the fragile more.
    const double plasticity = (0.2 + 0.8 * agent.intelligence()) * (1 + MOODINESS * (2 * agent.feeling(Moodiness) - 1));
    for (const Shift& shift : EXPERIENCES[static_cast<std::size_t>(event)]) {
        double change = shift.change;
        if (shift.trait == Fear && change > 0) change *= 1 + RESILIENCE * (1 - 2 * agent.feeling(Resilience));
        agent.mind[shift.trait] = std::max(0.0, std::min(static_cast<double>(TRAIT_MAX),
                                                         agent.mind[shift.trait] + change * TRAIT_MAX * plasticity));
    }
}

void Simulation::settle(Bitzkey& agent) {
    for (int trait = 0; trait < TEMPERAMENT_COUNT; ++trait) {
        agent.mind[trait] += (agent.inborn[trait] - agent.mind[trait]) * TEMPERAMENT_RELAPSE;
    }
}

static double learning_rate(const Bitzkey& agent) {
    // How fast its brain learns: LEARNING_FLOOR at the least, and more with its intellect, boosted further the cleverer
    // it is; a predator's PREDATOR_LEARNING times as fast, an omnivore's with half that bonus.
    const double sharpness = agent.intelligence();
    const double hunter = agent.species == Species::Predator  ? PREDATOR_LEARNING
                          : agent.species == Species::Omnivore ? 1 + (PREDATOR_LEARNING - 1) / 2
                                                               : 1.0;
    // An infant learns faster still, CHILD_PLASTICITY more again at the highest inborn intellect, in proportion below.
    const double plastic = agent.infant() ? 1 + CHILD_PLASTICITY * agent.inborn[Intellect] / TRAIT_MAX : 1.0;
    const double surging = 1 + std::max(0.0, SURGE_LEARN) * agent.surge;  // a surge quickens it (see SURGE_LEARN)
    return LEARNING_RATE * (LEARNING_FLOOR + sharpness * (1 + LEARNING_BOOST * sharpness)) * hunter * plastic * surging;
}

double choice_learning(int choice) {
    switch (choice) {
        case Breed: return BREED_LEARNING;
        case Court: return COURT_LEARNING;
        case Hunt: case Attack: case Feast: return KILL_FOOD_LEARNING;
        case Eat: case Forage: case Browse: case Uproot: case EatPile: case EatCarried: case EatSeed: return PLANT_FOOD_LEARNING;
        default: return 1.0;
    }
}

bool Simulation::sheltered(const Bitzkey& agent) const {
    if (!agent.infant()) return false;
    for (const int parent : {agent.mother, agent.father}) {
        const Bitzkey* found = parent >= 0 ? find_agent(parent) : nullptr;
        if (found && found->alive() && distance(found->x, found->y, agent.x, agent.y) <= SHELTER_REACH) return true;
    }
    return false;
}

int Simulation::night_start() const {
    return py_mod(-(turn_ % DAY_LENGTH) * width_ / DAY_LENGTH, width_);
}

bool Simulation::night(int x) const {
    return py_mod(x - night_start(), width_) < width_ / 2;
}

bool Simulation::dawn(int x) const {
    const int before = py_mod(-((turn_ - 1) % DAY_LENGTH) * width_ / DAY_LENGTH, width_);  // where the night began a turn ago
    return turn_ > 0 && py_mod(x - before, width_) < width_ / 2 && !night(x);
}

int Simulation::fruit_capacity(const Bitzkey& plant) {
    return std::max(1, static_cast<int>(plant.max_health / std::max(1.0, PLANT_BITE)));
}

bool Simulation::resting_time(const Bitzkey& agent) const {
    const int half = width_ / 2, into = py_mod(agent.x - night_start(), width_);
    if (agent.nocturnal == (into < half)) return false;  // its day
    const double phase = agent.nocturnal ? into - half : into;  // how far into its night the column is
    const double asleep = width_ * (1 - ACTIVE_SHARE), awake = std::max(0.0, (half - asleep) / 2);  // at each end
    return phase >= awake && phase < awake + asleep;
}

Brain& Simulation::learning_brain(Bitzkey& agent) {
    if (agent.brain.use_count() > 1) agent.brain = std::make_shared<Brain>(*agent.brain);
    return *agent.brain;
}

namespace {
// Whether its choice to attend or not, made last turn, is to be taught now (see ATTENTION).
bool attend_lesson(const Bitzkey& agent) {
    return ATTEND_LEARNING > 0 && agent.attend_choice >= 0 && agent.attend_choice < ATTEND_OPTIONS;
}
// Whether how loud it called last turn, by its brain's choice, is to be taught now (see VOLUME).
bool volume_lesson(const Bitzkey& agent) {
    return VOLUME > 0 && agent.last_call >= AlertCall && agent.volume_choice >= 0 && agent.volume_choice < VOLUME_CHOICES;
}
}  // namespace

double Simulation::willing_to_learn(const Bitzkey& agent) {
    // How willing it is to learn from another, by its sociability and its intellect: 1 for the middling, 0.25 the least.
    return (0.5 + agent.feeling(Sociability)) * (0.5 + agent.intelligence());
}

bool Simulation::recognises(const Bitzkey& one, const Bitzkey& other) {
    if (other.identifier == one.mother || other.identifier == one.father) return true;
    if (other.mother == one.identifier || other.father == one.identifier) return true;
    return std::any_of(one.known.begin(), one.known.end(), [&](const Acquaintance& known) { return known.identifier == other.identifier; });
}

void Simulation::learn(Bitzkey& agent, double target, double outcome, bool replay, double call_target) {
    // From its own last choice, by TD(lambda), so the choices before it share in what came of it. With
    // `replay`, it then re-learns from its most recent experiences, as many as its intellect allows,
    // and remembers this one. On the GPU, the lessons are queued, to be learnt in one batch.
    const double rate = learning_rate(agent);
    const std::size_t count = replay ? static_cast<std::size_t>(REPLAY_PER_INTELLECT * thinking_intellect(agent.inborn[Intellect], agent.species)) : 0;
    const std::size_t first = agent.memories.size() > count ? agent.memories.size() - count : 0;
    const double weight = lesson_weight(agent.last_choice, outcome);
    if (gpu_) {
        if (rate > 0) {
            const double decay = discount(agent) * trace_decay(agent);
            queue_lesson(agent, agent.last_senses, agent.last_choice, target, rate * weight, true, decay);
            for (std::size_t index = first; count && index < agent.memories.size(); ++index) {
                const Bitzkey::Memory& memory = agent.memories[index];
                queue_lesson(agent, memory.senses, memory.choice, memory.target, rate * memory.weight, false, 0.0);
            }
            if (agent.last_call >= 0) teach_call(agent, agent.last_senses, utterance_outputs(agent), call_target, rate);
            if (const auto quiet = silence_target(agent, call_target)) queue_lesson(agent, agent.last_senses, call_output(Silent), *quiet, rate * SILENCE_LESSON, false, 0.0);
            if (attend_lesson(agent)) queue_lesson(agent, agent.last_senses, ATTEND + agent.attend_choice, target, rate * ATTEND_LEARNING * willing_to_learn(agent), false, 0.0);
            if (volume_lesson(agent)) queue_lesson(agent, agent.last_senses, VOLUME_OUTPUT + agent.volume_choice, call_target, rate, false, 0.0);
            const int steps = std::min(static_cast<int>(agent.past.size()), MEMORY_STEPS);
            if (steps > 0 && MEMORY_LEARNING > 0) {  // back in time, the senses of the choices before following
                queue_lesson(agent, agent.last_senses, agent.last_choice, target, rate * MEMORY_LEARNING, false, 0.0, steps);
                for (int back = 0; back < steps; ++back) queue_lesson(agent, agent.past[static_cast<std::size_t>(back)], 0, 0.0, 0.0, false, 0.0, -1);
            }
        }
    } else {
        learning_brain(agent).learn_traced_by(agent.last_senses, agent.last_choice, target, rate * weight, discount(agent) * trace_decay(agent));
        for (std::size_t index = first; count && index < agent.memories.size(); ++index) {
            const Bitzkey::Memory& memory = agent.memories[index];
            agent.own_brain().learn(memory.senses, memory.choice, memory.target, rate * memory.weight);
        }
        // And from its call, as from an action untraced: what came of the turn, and the best call open now.
        if (agent.last_call >= 0) teach_call(agent, agent.last_senses, utterance_outputs(agent), call_target, rate);
        if (const auto quiet = silence_target(agent, call_target)) agent.own_brain().learn(agent.last_senses, call_output(Silent), *quiet, rate * SILENCE_LESSON);
        // And whether it attended, as it chose by the same senses: by what came of the turn.
        if (attend_lesson(agent)) agent.own_brain().learn(agent.last_senses, ATTEND + agent.attend_choice, target, rate * ATTEND_LEARNING * willing_to_learn(agent));
        // And how loud it called, as its call is taught: by what came of it (see VOLUME).
        if (volume_lesson(agent)) agent.own_brain().learn(agent.last_senses, VOLUME_OUTPUT + agent.volume_choice, call_target, rate);
        // And back in time: what its memory held, which the choice read, is taught to the gates that wrote it.
        const int steps = std::min(static_cast<int>(agent.past.size()), MEMORY_STEPS);
        if (steps > 0 && MEMORY_LEARNING > 0) {
            std::vector<const Senses*> past;
            for (int back = 0; back < steps; ++back) past.push_back(&agent.past[static_cast<std::size_t>(back)]);
            agent.own_brain().learn_memory(agent.last_senses, past, agent.last_choice, target, rate * MEMORY_LEARNING);
        }
    }
    if (rate > 0) learn_from_parent(agent, target, call_target, rate);
    if (rate > 0) hushed_by_parent(agent, rate);
    if (rate > 0) read_body_language(agent, target, call_target, rate);
    copy_cue(agent);
    if (replay && DIARY_ENTRIES > 0 && !agent.diary.empty() && rate > 0) {  // one diary entry, in turn
        const Bitzkey::Memory& memory = agent.diary[static_cast<std::size_t>(turn_) % agent.diary.size()].memory;
        if (gpu_) queue_lesson(agent, memory.senses, memory.choice, memory.target, rate * memory.weight, false, 0.0);
        else agent.own_brain().learn(memory.senses, memory.choice, memory.target, rate * memory.weight);
    }
    if (replay) note_entry(agent, {agent.last_senses, agent.last_choice, target, weight}, std::abs(outcome));
    if (!count) return;
    agent.memories.push_back({agent.last_senses, agent.last_choice, target, weight});
    if (agent.memories.size() > count) agent.memories.erase(agent.memories.begin(), agent.memories.end() - static_cast<std::ptrdiff_t>(count));
}

std::array<int, MAX_SOUNDS> Simulation::utterance2_outputs(const Bitzkey& agent) {
    std::array<int, MAX_SOUNDS> outputs{-1, -1, -1};
    if (CALL_WORDS < 2 || agent.last_call < FirstCall) return outputs;
    if (agent.last_call2 < FirstCall) {  // it stopped after its first word
        outputs[0] = word2_output(0, -1);
        return outputs;
    }
    outputs[0] = word2_output(0, agent.last_call2 - FirstCall);
    for (int place = 1; place < std::min(CALL_LENGTH, MAX_SOUNDS); ++place) {
        const int sound = agent.last_sounds2[static_cast<std::size_t>(place - 1)];
        outputs[static_cast<std::size_t>(place)] = word2_output(place, sound);
        if (sound < 0) break;
    }
    return outputs;
}

bool Simulation::says(const Bitzkey& caller, int call, const std::array<int, MAX_SOUNDS - 1>& sounds) {
    if (call < FirstCall) return false;
    return (caller.call == call && caller.sounds == sounds) || (caller.call2 == call && caller.sounds2 == sounds);
}

std::array<int, MAX_SOUNDS> Simulation::utterance_outputs(const Bitzkey& agent) {
    std::array<int, MAX_SOUNDS> outputs{-1, -1, -1};
    if (agent.last_call < 0) return outputs;
    outputs[0] = call_output(agent.last_call);
    if (agent.last_call < FirstCall) return outputs;
    for (int place = 1; place < std::min(CALL_LENGTH, MAX_SOUNDS); ++place) {  // each later place offered: a sound, or stopping
        const int sound = agent.last_sounds[static_cast<std::size_t>(place - 1)];
        outputs[static_cast<std::size_t>(place)] = sound_output(place, sound);
        if (sound < 0) break;
    }
    return outputs;
}

void Simulation::keep_habit(Bitzkey& agent, const Senses& senses) {
    agent.habit_pull = 0.0;
    if (agent.call < FirstCall) return;
    Bitzkey::CallHabit now;
    for (int sense = 0; sense < INPUT_SIZE; ++sense) {  // as its brain reads it, -1 to 2, in sixtieths
        const double read = read_sense(sense, senses[static_cast<std::size_t>(sense)]);
        now.senses[static_cast<std::size_t>(sense)] = static_cast<std::int8_t>(std::clamp(std::lround(read * 60.0), -127L, 127L));
    }
    now.said = {static_cast<std::int8_t>(agent.call - FirstCall), static_cast<std::int8_t>(agent.sounds[0]), static_cast<std::int8_t>(agent.sounds[1])};
    if (CALL_HABIT > 0 && static_cast<int>(agent.habits.size()) >= HABIT_NEIGHBOURS) {
        // Situations alike by what it senses of itself and the world: not what it heard, its memory, its goals and plans,
        // or what it pictures, which say little of the situation and were most of the senses (and the time).
        static const std::vector<int> SITUATION = [] {
            std::vector<int> senses;
            for (int sense = 0; sense < SenseUtterance; ++sense) {
                if (sense >= SenseHeardCall && sense < SenseMemory + MEMORY_NEURONS) continue;
                senses.push_back(sense);
            }
            return senses;
        }();
        const auto norm = [](const std::array<std::int8_t, INPUT_SIZE>& at) {
            long long sum = 0;
            for (const int sense : SITUATION) sum += static_cast<long long>(at[static_cast<std::size_t>(sense)]) * at[static_cast<std::size_t>(sense)];
            return std::sqrt(static_cast<double>(sum));
        };
        const double mine = norm(now.senses);
        std::vector<std::pair<double, double>> alike;  // how alike each past situation, and how far its call matches, 0..1
        double at_large = 0.0;
        for (const Bitzkey::CallHabit& habit : agent.habits) {
            long long dot = 0;
            for (const int sense : SITUATION) dot += static_cast<long long>(now.senses[static_cast<std::size_t>(sense)]) * habit.senses[static_cast<std::size_t>(sense)];
            const double theirs = norm(habit.senses);
            int same = 0;
            for (std::size_t place = 0; place < now.said.size(); ++place) same += now.said[place] == habit.said[place];
            const double match = same / static_cast<double>(MAX_SOUNDS);
            alike.emplace_back(mine > 0 && theirs > 0 ? static_cast<double>(dot) / (mine * theirs) : 0.0, match);
            at_large += match;
        }
        at_large /= static_cast<double>(alike.size());
        std::stable_sort(alike.begin(), alike.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        double nearest = 0.0;
        for (int at = 0; at < HABIT_NEIGHBOURS; ++at) nearest += alike[static_cast<std::size_t>(at)].second;
        agent.habit_pull = nearest / HABIT_NEIGHBOURS - at_large;
    }
    agent.habits.push_back(now);
    if (static_cast<int>(agent.habits.size()) > CALL_HABITS) agent.habits.erase(agent.habits.begin());
}

std::vector<Senses> Simulation::hearing_itself(const Bitzkey& agent) {
    Senses quiet = agent.last_senses;
    for (const int sense : OUTSIDE_SENSES) quiet[static_cast<std::size_t>(sense)] = 0.0;
    for (int call = FirstCall; call < CALL_OPTIONS; ++call) {
        for (int part = 0; part < HEARD_SENSES; ++part) quiet[static_cast<std::size_t>(heard_sense(call, part))] = 0.0;
    }
    for (int place = 0; place < MAX_SOUNDS; ++place) {
        for (int sound = 0; sound < CALL_COUNT; ++sound) quiet[static_cast<std::size_t>(utterance_sense(place, sound))] = 0.0;
    }
    for (int part = 0; part < VOICE_SENSES; ++part) quiet[static_cast<std::size_t>(voice_sense(part))] = 0.0;
    for (int part = 0; part < POINT_SENSES; ++part) quiet[static_cast<std::size_t>(SensePointed + part)] = 0.0;
    for (int part = 0; part < LEXICON_SENSES; ++part) quiet[static_cast<std::size_t>(SenseMeant + part)] = 0.0;
    for (int part = 0; part < NAME_SENSES; ++part) quiet[static_cast<std::size_t>(SenseNamed + part)] = 0.0;
    for (int deed = 0; deed < ACTION_COUNT; ++deed) quiet[static_cast<std::size_t>(SenseMeantDeed + deed)] = 0.0;
    for (int wish = 0; wish < WISHES; ++wish) quiet[static_cast<std::size_t>(SenseHeardWish + wish)] = 0.0;
    for (int place = 0; place < MAX_SOUNDS; ++place) {
        for (int sound = 0; sound < CALL_COUNT; ++sound) quiet[static_cast<std::size_t>(utterance2_sense(place, sound))] = 0.0;
    }
    const CallTag own = call_tag(agent, agent);  // heard, its call carries its own tag
    const auto hear = [&own](Senses& senses, int place, int sound) {
        for (int part = 0; part < VOICE_SENSES; ++part) senses[static_cast<std::size_t>(voice_sense(part))] = own[static_cast<std::size_t>(part)];
        senses[static_cast<std::size_t>(heard_sense(FirstCall + sound, HeardLoudness))] = 1.0;
        senses[static_cast<std::size_t>(heard_sense(FirstCall + sound, HeardKin))] = 1.0;
        senses[static_cast<std::size_t>(utterance_sense(place, sound))] = 1.0;
    };
    std::vector<Senses> heard{quiet};
    for (int sound = 0; sound < CALL_COUNT; ++sound) {  // each sound alone
        heard.push_back(quiet);
        hear(heard.back(), 0, sound);
    }
    if (agent.last_call >= FirstCall && agent.last_sounds[0] >= 0) {  // its own, when it ran to more than one sound
        heard.push_back(quiet);
        hear(heard.back(), 0, agent.last_call - FirstCall);
        for (int place = 1; place < MAX_SOUNDS && agent.last_sounds[static_cast<std::size_t>(place - 1)] >= 0; ++place) {
            hear(heard.back(), place, agent.last_sounds[static_cast<std::size_t>(place - 1)]);
        }
    }
    return heard;
}

namespace {
// How near what it saw of the outside a brain's foresight comes, hearing as `values` were valued: the nearer, the higher.
// A call told in surprise (Naming) weighs each thing by how much it surprised the caller.
double heard_fit(const Bitzkey& agent, const Values& values) {
    if (agent.named >= 0 && agent.named_turn == agent.call_turn) {
        double off = 0.0, total = 0.0;
        for (int seen = 0; seen < OUTSIDE_SEEN; ++seen) {
            const double saw = agent.last_senses[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(seen)])];
            const double weight = agent.surprised[static_cast<std::size_t>(seen)] + 1e-3;  // none wholly out
            off += weight * std::abs(values[OUTSIDE + seen] - saw);
            total += weight;
        }
        return -off / total;
    }
    double off = 0.0;
    for (int seen = 0; seen < OUTSIDE_SEEN; ++seen) {
        const double saw = agent.last_senses[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(seen)])];
        off += std::abs(values[OUTSIDE + seen] - saw) / OUTSIDE_SEEN;
    }
    return -off;
}
// The mean of that for hearing nothing and each sound alone, the first 1 + CALL_COUNT of `heard`.
double heard_mean(const Bitzkey& agent, const std::vector<Values>& heard) {
    double mean = 0.0;
    for (int option = 0; option <= CALL_COUNT; ++option) mean += heard_fit(agent, heard[static_cast<std::size_t>(option)]) / (1 + CALL_COUNT);
    return mean;
}
}  // namespace

double Simulation::understood(const Bitzkey& agent, const std::vector<Values>& heard) {
    if (agent.last_call < FirstCall || heard.size() < 1 + CALL_COUNT) return 0.0;
    const std::size_t own = heard.size() > 1 + CALL_COUNT ? heard.size() - 1 : static_cast<std::size_t>(1 + agent.last_call - FirstCall);
    return heard_fit(agent, heard[own]) - heard_mean(agent, heard);
}

double Simulation::understood_silence(const Bitzkey& agent, const std::vector<Values>& heard) {
    if (agent.last_call < FirstCall || heard.size() < 1 + CALL_COUNT) return 0.0;
    return heard_fit(agent, heard.front()) - heard_mean(agent, heard);
}

std::optional<double> Simulation::silence_target(const Bitzkey& agent, double call_target) {
    if (SILENCE_LESSON <= 0 || agent.last_call < FirstCall) return std::nullopt;
    // The whole turn without the call's habit and cost; by the Call baseline, silence's own part, nothing.
    (void)call_target;
    const double heard = SPEAK_AS_HEARD * agent.silence_understood;  // what hearing nothing would have told it
    const double whole = limited_value(agent.call_whole) - CALL_HABIT * agent.habit_pull - SPEAK_AS_HEARD * agent.call_understood + heard + call_cost(agent);
    return limited_value((1 - CALL_BASELINE) * whole + CALL_BASELINE * heard);
}

double Simulation::call_cost(const Bitzkey& agent) {
    // The hunger its last call's sounds cost (the alert one), as hunger weighs in its wellbeing; a whisper costs nothing.
    if (VOLUME > 0 && agent.volume == Whisper) return 0.0;
    int sounds = agent.last_call >= AlertCall ? 1 : 0;
    if (agent.last_call >= FirstCall) {
        for (const int sound : agent.last_sounds) sounds += sound >= 0;
    }
    return (0.5 + agent.feeling(Appetite)) * CALL_COST * sounds / 100 + (sounds > 0 ? CALL_EFFORT : 0.0);  // and its effort
}

double Simulation::copied_call_target(const Bitzkey& learner, const Bitzkey& caller, double call_target) {
    // A call copied from another is valued as that one valued it, by the Call baseline: its own part, not the learner's.
    return limited_value(call_target + CALL_BASELINE * (caller.call_part - learner.call_part));
}

int Simulation::sounds_made(const Bitzkey& agent) {
    if (agent.call < FirstCall) return 0;
    int made = 1;
    for (const int sound : agent.sounds) made += sound >= 0;
    if (agent.units_turn == agent.call_turn) {  // and its message's units, each sound of each
        for (int place = 0; place < agent.unit_count; ++place) {
            made += 1;
            for (const int sound : agent.units[static_cast<std::size_t>(place)].sounds) made += sound >= 0;
        }
    }
    return made;
}

void Simulation::teach_call(Bitzkey& agent, const Senses& senses, const std::array<int, MAX_SOUNDS>& outputs, double target, double rate) {
    // From its call, as from an action untraced: what came of the turn, and the best call open now; each of its sounds alike.
    // Feeling for its listeners, or wanting something of them, it holds the lesson a turn, till their turn is judged (see
    // settle_call).
    if (CALL_EMPATHY > 0 || INTENT > 0 || WISH_LEARNING > 0 || POINTING > 0 || UNDERSTOOD > 0) {
        agent.call_senses = senses;
        agent.call_outputs = outputs;
        agent.call2_outputs = utterance2_outputs(agent);
        agent.held_call_target = target;
        agent.held_units = agent.units;  // its message's units, of the call it last made (see MESSAGE_UNITS)
        agent.held_unit_count = agent.units_turn == turn_ - 1 ? agent.unit_count : 0;
        agent.held_units_stopped = agent.units_turn == turn_ - 1 && agent.units_stopped;
        agent.held_intent = agent.intent;
        agent.held_point = agent.pointed_at(turn_ - 1);
        agent.held_learn = agent.learn_correct && agent.learn_turn == turn_ - 1 ? agent.learn_gain : 0.0;
        agent.call_held = rate > 0;
        return;
    }
    std::array<int, 2 * MAX_SOUNDS> both{};  // and its second word's, alike
    const std::array<int, MAX_SOUNDS> second = utterance2_outputs(agent);
    std::copy(outputs.begin(), outputs.end(), both.begin());
    std::copy(second.begin(), second.end(), both.begin() + MAX_SOUNDS);
    for (const int output : both) {
        if (output < 0) continue;
        if (gpu_) queue_lesson(agent, senses, output, target, rate, false, 0.0);
        else agent.own_brain().learn(senses, output, target, rate);
    }
}

void Simulation::teach_call_harm(Bitzkey& agent) {
    // Struck soon after it called: the call it made is taught the harm, against what it sensed as it made it.
    if (CALL_HARM <= 0 || agent.struck_turn < 0 || agent.struck_turn <= agent.harm_taught_turn) return;
    agent.harm_taught_turn = agent.struck_turn;
    if (agent.voiced_turn < 0 || agent.voiced_turn > agent.struck_turn || agent.struck_turn - agent.voiced_turn > CALL_HARM_TURNS) return;
    if (agent.habits.empty() || !agent.brain) return;
    const double rate = learning_rate(agent);
    if (rate <= 0) return;
    const Bitzkey::CallHabit& said = agent.habits.back();  // its last call, as it sensed it then
    Senses senses{};
    for (int sense = 0; sense < INPUT_SIZE; ++sense) {  // back from how its brain read it, in sixtieths
        const double read = said.senses[static_cast<std::size_t>(sense)] / 60.0;
        const std::uint8_t reading = SENSE_READINGS[static_cast<std::size_t>(sense)];
        senses[static_cast<std::size_t>(sense)] = reading == SignedReading ? read : reading == SparseReading ? read / 2.0 : (read + 1.0) / 2.0;
    }
    std::array<int, MAX_SOUNDS> outputs{call_output(FirstCall + said.said[0]), -1, -1};
    for (int place = 1; place < MAX_SOUNDS; ++place) {  // each place after the first: the sound it added, or its stop
        outputs[static_cast<std::size_t>(place)] = sound_output(place, said.said[static_cast<std::size_t>(place)]);
        if (said.said[static_cast<std::size_t>(place)] < 0) break;
    }
    const double value = limited_value(-CALL_HARM);
    for (const int output : outputs) {
        if (output < 0) continue;
        if (gpu_) queue_lesson(agent, senses, output, value, rate, false, 0.0);
        else learning_brain(agent).learn(senses, output, value, rate);
    }
}

void Simulation::record_enemy(Bitzkey& agent, int enemy, double grudge) {
    if (enemy < 0 || enemy == agent.identifier || !agent.brain || grudge <= 0) return;
    for (Enemy& known : agent.enemies) {
        if (known.one == enemy) {
            known.grudge = std::max(known.grudge, grudge);
            return;
        }
    }
    if (static_cast<int>(agent.enemies.size()) < ENEMIES) {
        agent.enemies.push_back(Enemy{enemy, grudge});
        return;
    }
    const auto least = std::min_element(agent.enemies.begin(), agent.enemies.end(), [](const Enemy& a, const Enemy& b) { return a.grudge < b.grudge; });
    if (least->grudge < grudge) *least = Enemy{enemy, grudge};
}

int Simulation::hostile_realm(const Bitzkey& agent) const {
    int found = -1;
    double worst = 0.0;
    for (const auto& [identifier, realm] : realms_) {
        if (identifier == agent.realm) continue;
        for (const Faction& faction : agent.factions) {
            if (faction.ring == realm.ring && faction.regard < worst) {
                worst = faction.regard;
                found = identifier;
            }
        }
    }
    return found;
}

int Simulation::chosen_concept(const Bitzkey& agent, int aim) const {
    if (aim == ConceptCraft) {  // the craft it knows it has tried most
        int best = -1;
        for (int craft = 0; craft < CRAFT_COUNT; ++craft) {
            if ((agent.crafts >> craft & 1) && (best < 0 || agent.craft_tries[static_cast<std::size_t>(craft)] > agent.craft_tries[static_cast<std::size_t>(best)])) best = craft;
        }
        return best;
    }
    if (aim == ConceptWord) {  // the thing of the word it uses most
        const LexiconWord* best = nullptr;
        for (const LexiconWord& word : agent.lexicon) {
            if (!best || word.uses > best->uses) best = &word;
        }
        return best ? best->thing : -1;
    }
    return -1;
}

double Simulation::aim_measure(const Bitzkey& agent, int aim, int x, int y, int group, int idea, int sight) const {
    // A long aim's quantity now (see PROJECT_PULL): about its site (x, y), the group, its kin, itself or the idea.
    if (AIM_TARGET[static_cast<std::size_t>(aim)] == TargetSite) {
        double count = 0.0;
        for (int dy = -PROJECT_REACH; dy <= PROJECT_REACH; ++dy) {
            for (int dx = -PROJECT_REACH; dx <= PROJECT_REACH; ++dx) {
                const int cx = x + dx, cy = y + dy;
                if (!in_bounds(cx, cy)) continue;
                switch (aim) {
                    case SiteBuilt: count += shelter_at(cx, cy) + (works_[cell_index(cx, cy)].craft >= 0); break;
                    case SiteRoads: count += road_at(cx, cy); break;
                    case SiteFires: count += fire_at(cx, cy) > turn_; break;
                    case SiteStores:
                        for (const PileKind kind : {MeatPile, FruitPile, CookedMeatPile, CookedFruitPile}) count += pile_at(cx, cy, kind);
                        break;
                    default: break;
                }
            }
        }
        if (aim == SiteKind) {
            for (const Bitzkey* other : Around(*this, Cell{x, y}, PROJECT_REACH, nullptr))  // its kind about the site, itself too
                count += other->alive() && other->species == agent.species && distance(other->x, other->y, x, y) <= PROJECT_REACH;
        }
        return count;
    }
    switch (aim) {
        case GroupFoes: case GroupOwn: {
            const auto found = realms_.find(aim == GroupOwn ? agent.realm : group);
            return found == realms_.end() ? 0.0 : found->second.members;
        }
        case GroupPeace: {
            const auto found = realms_.find(group);
            if (found == realms_.end()) return 0.0;
            for (const Faction& faction : agent.factions) {
                if (faction.ring == found->second.ring) return faction.regard;
            }
            return 0.0;
        }
        case SelfGear:
            return agent.wielding() + agent.wearing() + agent.bow + static_cast<double>(agent.spare_tools.size());
        case SelfSkills: {
            double count = 0.0;
            for (int craft = 0; craft < CRAFT_COUNT; ++craft) count += (agent.crafts >> craft & 1) + (agent.craft_tries[static_cast<std::size_t>(craft)] >= CRAFT_TRIES);
            return count;
        }
        case SelfStanding:
            return agent.followers + agent.rank;
        default: break;
    }
    // its kin, or its kind in sight who hold the idea
    double count = 0.0;
    const LexiconWord* word = nullptr;
    if (aim == ConceptWord) {
        for (const LexiconWord& each : agent.lexicon) {
            if (each.thing == idea && (!word || each.uses > word->uses)) word = &each;
        }
        if (!word) return 0.0;
    }
    for (const Bitzkey* other : around(agent, sight)) {
        if (other == &agent || !other->alive() || distance(other->x, other->y, agent.x, agent.y) > sight) continue;
        if (aim == KinFamily) {
            count += family(agent, *other);
            continue;
        }
        if (other->species != agent.species) continue;
        if (aim == ConceptCraft) count += idea >= 0 && (other->crafts >> idea & 1);
        else if (aim == ConceptCustom) count += other->cooked_known > 0;
        else if (aim == ConceptWord) {
            for (const LexiconWord& each : other->lexicon) {
                if (each.thing == word->thing && each.call == word->call && each.sounds == word->sounds && each.voice == word->voice) {
                    count += 1;
                    break;
                }
            }
        }
    }
    return count;
}

void Simulation::teach_call_help(Bitzkey& agent) {
    // Helped soon after it called while stuck: the call it made then is taught the joy, against what it sensed as it called.
    if (HELPED_JOY <= 0 || agent.helped_turn < 0 || agent.helped_turn <= agent.help_taught_turn) return;
    agent.help_taught_turn = agent.helped_turn;
    if (agent.voiced_turn < 0 || agent.voiced_turn != agent.help_call_turn) return;  // its last call the one it made stuck
    if (agent.habits.empty() || !agent.brain) return;
    const double rate = learning_rate(agent);
    if (rate <= 0) return;
    const Bitzkey::CallHabit& said = agent.habits.back();
    Senses senses{};
    for (int sense = 0; sense < INPUT_SIZE; ++sense) {  // back from how its brain read it, in sixtieths
        const double read = said.senses[static_cast<std::size_t>(sense)] / 60.0;
        const std::uint8_t reading = SENSE_READINGS[static_cast<std::size_t>(sense)];
        senses[static_cast<std::size_t>(sense)] = reading == SignedReading ? read : reading == SparseReading ? read / 2.0 : (read + 1.0) / 2.0;
    }
    std::array<int, MAX_SOUNDS> outputs{call_output(FirstCall + said.said[0]), -1, -1};
    for (int place = 1; place < MAX_SOUNDS; ++place) {
        outputs[static_cast<std::size_t>(place)] = sound_output(place, said.said[static_cast<std::size_t>(place)]);
        if (said.said[static_cast<std::size_t>(place)] < 0) break;
    }
    const double value = limited_value(HELPED_JOY * agent.feeling(Sociability) * agent.value(HelpValue));
    for (const int output : outputs) {
        if (output < 0) continue;
        if (gpu_) queue_lesson(agent, senses, output, value, rate, false, 0.0);
        else learning_brain(agent).learn(senses, output, value, rate);
    }
}

std::array<double, VALUE_KINDS> Simulation::shown_values(const Bitzkey& teller) {
    std::array<double, VALUE_KINDS> shown{};
    for (int kind = 0; kind < VALUE_KINDS; ++kind) shown[static_cast<std::size_t>(kind)] = teller.value(kind);
    return shown;
}

void Simulation::teach_values(Bitzkey& learner, const std::array<double, VALUE_KINDS>& shown, double trust) {
    // The learner's taught values move toward making its own what the teller's are (see VALUE_TEACH).
    if (VALUE_TEACH <= 0 || trust <= 0) return;
    const double rate = std::min(1.0, VALUE_TEACH * trust * learner.value(TeachableValue));
    if (rate <= 0) return;
    for (std::size_t kind = 0; kind < VALUE_KINDS; ++kind) {
        if (learner.values[kind] <= 0) continue;
        const double target = std::clamp(shown[kind] / learner.values[kind] - 1.0, -1.0, VALUE_MAX);
        learner.taught[kind] += rate * (target - learner.taught[kind]);
    }
    ++learner.value_lessons;
}

void Simulation::inherit_values(Bitzkey& child, const Bitzkey& mother, const Bitzkey* father) const {
    // Its parents' mean, each moved by up to VALUE_MUTATION either way; and VALUE_INHERIT of what its mother was taught.
    for (std::size_t kind = 0; kind < VALUE_KINDS; ++kind) {
        const double base = father ? (mother.values[kind] + father->values[kind]) / 2.0 : mother.values[kind];
        const double step = VALUE_MUTATION * (2.0 * whim(child.identifier ^ static_cast<int>(0x7A10 + kind), turn_) - 1.0);
        child.values[kind] = std::clamp(base + step, 0.0, VALUE_MAX);
        child.taught[kind] = std::clamp(VALUE_INHERIT, 0.0, 1.0) * mother.taught[kind];
    }
}

void Simulation::teach_hawking(Bitzkey& agent) {
    // A hawked deal sold: its call then taught, against what it sensed as it called; bought: the move it made on hearing.
    if (HAWK_JOY <= 0 || !agent.brain) return;
    const double rate = learning_rate(agent);
    const auto lesson = [&](const Senses& senses, int output, double value) {
        if (gpu_) queue_lesson(agent, senses, output, value, rate, false, 0.0);
        else learning_brain(agent).learn(senses, output, value, rate);
    };
    if (agent.sold_turn >= 0 && agent.sold_turn > agent.sold_taught_turn) {
        agent.sold_taught_turn = agent.sold_turn;
        if (agent.sold_said && agent.sold_gain > 0 && rate > 0) {
            Senses senses{};
            for (int sense = 0; sense < INPUT_SIZE; ++sense) {  // back from how its brain read it, in sixtieths
                const double read = agent.sold_senses[static_cast<std::size_t>(sense)] / 60.0;
                const std::uint8_t reading = SENSE_READINGS[static_cast<std::size_t>(sense)];
                senses[static_cast<std::size_t>(sense)] = reading == SignedReading ? read : reading == SparseReading ? read / 2.0 : (read + 1.0) / 2.0;
            }
            const double value = limited_value(HAWK_JOY * agent.sold_gain * agent.feeling(Sociability) * agent.value(TradeValue));
            lesson(senses, call_output(FirstCall + agent.sold_sounds[0]), value);
            for (int place = 1; place < MAX_SOUNDS; ++place) {
                const int output = sound_output(place, agent.sold_sounds[static_cast<std::size_t>(place)]);
                if (output >= 0) lesson(senses, output, value);
                if (agent.sold_sounds[static_cast<std::size_t>(place)] < 0) break;
            }
        }
    }
    if (agent.bought_turn >= 0 && agent.bought_turn > agent.bought_taught_turn) {
        agent.bought_taught_turn = agent.bought_turn;
        if (HAWK_BUYER && agent.bought_gain > 0 && rate > 0 && agent.hawk_deed >= 0)
            lesson(agent.hawk_senses, agent.hawk_deed, limited_value(HAWK_JOY * agent.bought_gain * agent.feeling(Curiosity) * agent.value(TradeValue)));
    }
}

void Simulation::teach_wooing(Bitzkey& agent) {
    // A wooed mating: as caller, its call then taught, against what it sensed as it called; as comer, the move it made on hearing.
    if ((WOO_JOY <= 0 && WISHED_MATING_JOY <= 0) || !agent.brain) return;
    const double rate = learning_rate(agent);
    const double value = limited_value(mating_joy(agent, WOO_JOY));
    const auto lesson = [&](const Senses& senses, int output) {
        if (gpu_) queue_lesson(agent, senses, output, value, rate, false, 0.0);
        else learning_brain(agent).learn(senses, output, value, rate);
    };
    if (WOO_JOY > 0 && agent.wooed_turn >= 0 && agent.wooed_turn > agent.wooed_taught_turn) {
        agent.wooed_taught_turn = agent.wooed_turn;
        if (agent.wooed_said && rate > 0) {
            Senses senses{};
            for (int sense = 0; sense < INPUT_SIZE; ++sense) {  // back from how its brain read it, in sixtieths
                const double read = agent.wooed_senses[static_cast<std::size_t>(sense)] / 60.0;
                const std::uint8_t reading = SENSE_READINGS[static_cast<std::size_t>(sense)];
                senses[static_cast<std::size_t>(sense)] = reading == SignedReading ? read : reading == SparseReading ? read / 2.0 : (read + 1.0) / 2.0;
            }
            lesson(senses, call_output(FirstCall + agent.wooed_sounds[0]));
            for (int place = 1; place < MAX_SOUNDS; ++place) {
                const int output = sound_output(place, agent.wooed_sounds[static_cast<std::size_t>(place)]);
                if (output >= 0) lesson(senses, output);
                if (agent.wooed_sounds[static_cast<std::size_t>(place)] < 0) break;
            }
        }
    }
    if (WISHED_MATING_JOY > 0 && agent.wished_mating_turn >= 0 && agent.wished_mating_turn > agent.wished_mating_taught_turn) {
        agent.wished_mating_taught_turn = agent.wished_mating_turn;  // its wish to breed, which brought a mate (see WISHED_MATING_JOY)
        if (rate > 0) {
            const double wished = limited_value(mating_joy(agent, WISHED_MATING_JOY));
            if (gpu_) queue_lesson(agent, agent.breed_wish_senses, WISH + WishBreed, wished, rate, false, 0.0);
            else learning_brain(agent).learn(agent.breed_wish_senses, WISH + WishBreed, wished, rate);
            for (const int output : agent.breed_wish_outputs) {  // and the sounds it made with it (the user's choice)
                if (output < 0) continue;
                if (gpu_) queue_lesson(agent, agent.breed_wish_senses, output, wished, rate, false, 0.0);
                else learning_brain(agent).learn(agent.breed_wish_senses, output, wished, rate);
            }
        }
    }
    if (WISHED_MATING_JOY > 0 && agent.wished_came_turn >= 0 && agent.wished_came_turn > agent.wished_came_taught_turn) {
        agent.wished_came_taught_turn = agent.wished_came_turn;  // the deed with which it met a wish to breed, which brought a mating
        if (rate > 0 && agent.breed_come_deed >= 0) {
            const double came = limited_value(mating_joy(agent, WISHED_MATING_JOY));
            if (gpu_) queue_lesson(agent, agent.breed_come_senses, agent.breed_come_deed, came, rate, false, 0.0);
            else learning_brain(agent).learn(agent.breed_come_senses, agent.breed_come_deed, came, rate);
        }
    }
    if (WOO_JOY > 0 && agent.came_turn >= 0 && agent.came_turn > agent.came_taught_turn) {
        agent.came_taught_turn = agent.came_turn;
        if (WOO_COMER && rate > 0 && agent.woo_deed >= 0) lesson(agent.woo_senses, agent.woo_deed);
    }
}

void Simulation::settle_call(Bitzkey& agent) {
    const bool relieved = agent.relieved;  // one who heard it was then less surprised: the itch passes
    agent.relieved = false;
    if (relieved) agent.itch = 0.0;
    teach_call_harm(agent);
    teach_call_help(agent);
    teach_hawking(agent);
    teach_wooing(agent);
    if (!agent.call_held) return;
    agent.call_held = false;
    const double rate = learning_rate(agent);
    if (rate <= 0 || !agent.brain) return;
    double target = agent.held_call_target;
    if (CALL_PRICE > 0) target -= CALL_PRICE * SOCIAL_SCALE;  // the price of calling, felt as a lesson (see CALL_PRICE)
    if (relieved) target += NAMING_RELIEF;
    if (agent.call_listeners > 0) target += CALL_EMPATHY * agent.feeling(Empathy) * agent.call_credit / agent.call_listeners;
    if (agent.call_listeners > 0 && agent.held_intent >= 0) target += INTENT * agent.intent_scale_sum * SOCIAL_SCALE / static_cast<double>(agent.call_listeners);
    if (agent.arena_listeners > 0) target += ARENA_PAYOFF * agent.arena_credit / agent.arena_listeners;
    target += INFLUENCE_LESSON * agent.influence_credit;  // how far it moved its hearers (see INFLUENCE_JOY)
    target += ORDER_LESSON * agent.order_credit;  // said as its hearers are used to hearing (see ORDER_JOY)
    const bool pointed = agent.held_point >= 0 && agent.understood_count > 0;
    const double understood = pointed ? agent.understood_sum / agent.understood_count : 0.0;  // how much less surprised, on average
    target += UNDERSTOOD * understood;
    // Its word said back and guessed right: as the one who said it (learn_bonus), and as the one who said it back.
    const double learnt = agent.learn_bonus + agent.held_learn;
    target += learnt + agent.corrected_gain;  // and its wrong guess, corrected: worth a share
    target = limited_value(target);
    const auto lesson = [&](int output, double value, double share) {
        if (gpu_) queue_lesson(agent, agent.call_senses, output, value, share, false, 0.0);
        else learning_brain(agent).learn(agent.call_senses, output, value, share);
    };
    for (const int output : agent.call_outputs) {
        if (output >= 0) lesson(output, target, rate);
    }
    for (const int output : agent.call2_outputs) {  // and its second word, alike
        if (output >= 0) lesson(output, target, rate);
    }
    for (int place = 0; place < agent.held_unit_count + (agent.held_units_stopped ? 1 : 0) && place < MAX_UNITS; ++place) {  // and each unit, as it chose it
        const int unit = place < agent.held_unit_count ? agent.held_units[static_cast<std::size_t>(place)].unit : UnitStop;
        const Senses said = with_said(agent.call_senses, agent.held_units, place);
        if (gpu_) queue_lesson(agent, said, unit_output(unit), target, rate, false, 0.0);
        else learning_brain(agent).learn(said, unit_output(unit), target, rate);
    }
    // Its wishes: each deed its hearers did, taught by how its own turn went against what it expected.
    if (WISH_LEARNING > 0 && agent.wish_judged) {
        const double value = limited_value(agent.wish_advantage);
        for (int wish = 0; wish < WISHES; ++wish) {
            if (agent.wishes_done & (1U << wish)) lesson(WISH + wish, value, rate * WISH_LEARNING);
        }
    }
    // What it pointed at: valued by how well its hearers then understood it.
    if (POINTING > 0 && agent.held_point >= 0 && (pointed || learnt != 0.0))
        lesson(point_output(agent.held_point), limited_value(UNDERSTOOD * understood + learnt), rate * POINTING);
    // Corrected: the thing the speaker meant, taught as its point for that word.
    if (POINTING > 0 && agent.corrected_thing >= 0 && agent.corrected_gain > 0)
        lesson(point_output(agent.corrected_thing), limited_value(agent.corrected_gain), rate * POINTING);
}

namespace {
// What two minds bring to a word learnt between them (the user's idea): each one's intellect, 0..7, at least 1, multiplied.
double minds_met(const Bitzkey& listener, const Bitzkey& speaker) {
    return static_cast<double>(std::max(1, static_cast<int>(listener.mind[Intellect]))) * std::max(1, static_cast<int>(speaker.mind[Intellect]));
}
// How much a call's pay is worth to a pair: each party's sociability (a half plus its trait) and
// intelligence (a half plus its share), multiplied. 1 for middling pair, up to 4 for two extremes,
// down to 1/16 for two zeros. The more sociable and clever each is, the more a call means.
double social_intel_scale(const Bitzkey& a, const Bitzkey& b) {
    return (0.5 + a.feeling(Sociability)) * (0.5 + b.feeling(Sociability)) *
           (0.5 + a.intelligence()) * (0.5 + b.intelligence());
}
}  // namespace

void Simulation::gauge_understanding(const std::vector<Bitzkey*>& agents, const std::vector<Sensed>& now) {
    // Each caller, of each who read its finger last turn: how much less surprised by the thing pointed at that one is now,
    // against its foresight made as it heard, than it was as it heard, against its foresight from before.
    for (Bitzkey* agent : agents) {
        agent->understood_sum = 0.0;
        agent->understood_count = 0;
        agent->learn_bonus = 0.0;
        agent->word_understood = 0.0;
        agent->corrected_gain = 0.0;
        agent->corrected_thing = -1;
        agent->corrected_one = -1;
    }
    if (POINTING <= 0 && UNDERSTOOD <= 0) return;
    for (const Bitzkey* agent : agents) {  // for the probe: whether each chose to attend last turn, when it could
        if (agent->attend_choice < 0) continue;
        PointTally& tally = point_tally_[static_cast<std::size_t>(agent->species)];
        if (agent->attend_choice == AttendForced) {
            ++tally.forced;
            continue;
        }
        ++tally.attend_chances;
        tally.attended += agent->attend_choice == AttendYes;
    }
    for (std::size_t index = 0; index < agents.size(); ++index) {
        Bitzkey& hearer = *agents[index];
        if (hearer.pointed_turn != turn_ - 1 || hearer.pointed_off < 0 || !hearer.has_foresaw || hearer.pointed_thing < 0 || hearer.pointed_thing >= OUTSIDE_SEEN) continue;
        Bitzkey* caller = find_agent(hearer.pointed_by);
        if (!caller || !caller->alive() || caller == &hearer) continue;
        const auto thing = static_cast<std::size_t>(hearer.pointed_thing);
        const double off = std::clamp(std::abs(now[index].senses[static_cast<std::size_t>(OUTSIDE_SENSES[thing])] - hearer.foresaw[thing]), 0.0, 1.0);
        caller->understood_sum += hearer.pointed_off - off;
        ++caller->understood_count;
        hearer.word_understood = hearer.pointed_off - off;
        PointTally& tally = point_tally_[static_cast<std::size_t>(caller->species)];  // for the probe: by whether it knew the caller
        if (recognises(hearer, *caller)) {
            ++tally.known_judged;
            tally.known_understood += hearer.pointed_off - off;
        } else {
            ++tally.stranger_judged;
            tally.stranger_understood += hearer.pointed_off - off;
        }
    }
    for (Bitzkey* learner : agents) {  // a word said back last turn, and guessed right: worth as much to the one who said it
        if (LEARN_GAIN <= 0 || learner->learn_turn != turn_ - 1 || !learner->learn_correct) continue;
        const double understood = learner->pointed_by == learner->learn_from ? learner->word_understood : 0.0;
        Bitzkey* speaker = find_agent(learner->learn_from);
        const bool there = speaker && speaker->alive() && speaker != learner;
        learner->learn_gain = LEARN_GAIN * std::max(LEARN_MATCH, understood) * (there ? minds_met(*learner, *speaker) : std::max(1, static_cast<int>(learner->mind[Intellect])));
        if (there) speaker->learn_bonus += learner->learn_gain;
        if (there) {  // agreed: the word goes into both their lexicons, and those who saw it
            accord(*learner, *speaker, learner->learn_call, learner->learn_sounds, learner->learn_thing, false, learner->learn_one);
            accord(*speaker, *learner, learner->learn_call, learner->learn_sounds, learner->learn_thing, false, learner->learn_one);
            witness_word(*learner, *speaker, learner->learn_call, learner->learn_sounds, learner->learn_thing, learner->learn_one);
        }
    }
    for (Bitzkey* learner : agents) {  // a wrong guess said back two turns ago, and the speaker since said the word again to it
        if (LEARN_CORRECTED <= 0 || LEARN_GAIN <= 0 || learner->learn_turn != turn_ - 2 || learner->learn_correct) continue;
        const Bitzkey* speaker = find_agent(learner->learn_from);
        if (!speaker || !speaker->alive() || speaker->word_turn != turn_ - 1 || speaker->word_tries <= 0 ||
            speaker->address_to != learner->identifier || speaker->word_point < 0 || speaker->word_call != learner->learn_call) continue;
        learner->corrected_gain = LEARN_CORRECTED * LEARN_GAIN * LEARN_MATCH * minds_met(*learner, *speaker);
        learner->corrected_thing = speaker->word_point;
        learner->corrected_one = speaker->word_one;
        accord(*learner, *speaker, speaker->word_call, speaker->word_sounds, speaker->word_point, false, speaker->word_one);  // agreed, once corrected
        accord(*const_cast<Bitzkey*>(speaker), *learner, speaker->word_call, speaker->word_sounds, speaker->word_point, false, speaker->word_one);
        witness_word(*learner, *speaker, speaker->word_call, speaker->word_sounds, speaker->word_point, speaker->word_one);
    }
    for (const Bitzkey* caller : agents) {  // for the probe: each held call that pointed, as its hearers' turn is judged
        if (!caller->call_held || caller->held_point < 0 || caller->held_point >= OUTSIDE_SEEN) continue;
        PointTally& tally = point_tally_[static_cast<std::size_t>(caller->species)];
        const auto thing = static_cast<std::size_t>(caller->held_point);
        ++tally.calls;
        ++tally.points[thing];
        if (const int sound = held_first_sound(*caller); sound >= 0) ++tally.sounds[thing][static_cast<std::size_t>(sound)];
        if (caller->understood_count == 0) continue;
        ++tally.judged[thing];
        tally.understood[thing] += caller->understood_sum / caller->understood_count;
    }
}

int Simulation::held_first_sound(const Bitzkey& caller) {
    const int sound = caller.call_outputs[0] - call_output(FirstCall);
    return sound >= 0 && sound < CALL_COUNT ? sound : -1;
}

namespace {
constexpr int FOE_THING = 11;  // the foe among the outside things (OUTSIDE_SENSES: SenseFoeCloseness)
}  // namespace

int Simulation::word_key(int call, const std::array<int, MAX_SOUNDS - 1>& sounds) {
    if (call < FirstCall) return -1;
    int key = call - FirstCall;
    bool stopped = false;
    for (const int sound : sounds) {
        stopped = stopped || sound < 0;
        key = key * 6 + (stopped ? 0 : sound + 1);
    }
    return key;
}

int Simulation::heard_voice(const Bitzkey& hearer, const Bitzkey& speaker) {
    return speaker.species == hearer.species ? -1 : static_cast<int>(speaker.species);
}

bool Simulation::other_dialect(const Bitzkey& hearer, const Bitzkey& speaker) {
    return speaker.species == hearer.species && ring_difference(hearer.dna, speaker.dna) > DIALECT_DIFFERENCE;
}

double Simulation::trust_in(const Bitzkey& hearer, int speaker) {
    for (std::size_t slot = 0; slot < hearer.trust_who.size(); ++slot) {
        if (hearer.trust_who[slot] == speaker) return hearer.trust[slot];
    }
    return 0.5;
}

void Simulation::judge_speaker(Bitzkey& hearer, int speaker, bool truthful) {
    std::size_t at = hearer.trust_who.size();
    for (std::size_t slot = 0; slot < hearer.trust_who.size() && at == hearer.trust_who.size(); ++slot) {
        if (hearer.trust_who[slot] == speaker) at = slot;
    }
    if (at == hearer.trust_who.size()) {  // a new one: in place of an empty slot, else the least judged, all judged before aging
        at = 0;
        for (std::size_t slot = 0; slot < hearer.trust_who.size(); ++slot) {
            if (hearer.trust_who[slot] < 0) {
                at = slot;
                break;
            }
            if (hearer.trust_seen[slot] < hearer.trust_seen[at]) at = slot;
        }
        for (int& seen : hearer.trust_seen) seen /= 2;  // so the long gone give way in time
        hearer.trust_who[at] = speaker;
        hearer.trust[at] = 0.5;
        hearer.trust_seen[at] = 0;
    }
    hearer.trust[at] += TRUST_RATE * ((truthful ? 1.0 : 0.0) - hearer.trust[at]);
    hearer.trust_seen[at] = std::min(hearer.trust_seen[at] + 1, 1000000);
}

double Simulation::word_weight(const Bitzkey& hearer, const Bitzkey& speaker) {
    const double dialect = other_dialect(hearer, speaker) ? DIALECT_HEED : 1.0;
    return dialect * (1.0 + TRUST_WEIGHT * (2.0 * trust_in(hearer, speaker.identifier) - 1.0));
}

int Simulation::heard_key(const Bitzkey& hearer, const Bitzkey& caller, int key) {
    return key < 0 || caller.species == hearer.species ? key : key + WORD_KEYS * static_cast<int>(caller.species);
}

void Simulation::learn_wish_word(Bitzkey& agent, int wish, int key, double rate) {
    // Its word for the wish made the surer, or another's, if this one is, weakened, and replaced once it is gone.
    if (wish < 0 || wish >= WISHES || key < 0 || rate <= 0) return;
    int& word = agent.wish_word[static_cast<std::size_t>(wish)];
    double& sure = agent.wish_sure[static_cast<std::size_t>(wish)];
    // One call, one wish (the user's choice): the call held as the word for another wish is weakened there; held there
    // more surely than here, it is not taken for this wish this time.
    const double here = word == key ? sure : 0.0;
    bool outheld = false;
    for (int other = 0; other < WISHES; ++other) {
        const auto at = static_cast<std::size_t>(other);
        if (other == wish || agent.wish_word[at] != key) continue;
        outheld = outheld || agent.wish_sure[at] > here;
        agent.wish_sure[at] -= rate;
        if (agent.wish_sure[at] <= 0) {
            agent.wish_sure[at] = 0.0;
            agent.wish_word[at] = -1;
        }
    }
    if (outheld) return;
    if (word == key) {
        sure += rate * (1.0 - sure);
    } else if (word < 0 || sure <= rate) {
        word = key;
        sure = rate;
    } else {
        sure -= rate;
    }
}

int Simulation::choose_wish(const Bitzkey& agent, const Values& values, bool panic) const {
    // Its brain's likeliest wish, but by instinct (see INSTINCT_INTELLECT): never to breed when it cannot, and as moved.
    const bool instinctive = INSTINCT_INTELLECT >= 0 && agent.mind[Intellect] <= INSTINCT_INTELLECT;
    const bool ready = agent.can_breed();
    int intent = -1;
    for (int wish = 0; wish < WISHES; ++wish) {
        if (wish == WishBreed && instinctive && !ready) continue;
        if (intent < 0 || values[static_cast<std::size_t>(WISH + wish)] > values[static_cast<std::size_t>(WISH + intent)]) intent = wish;
    }
    const int moved = instinctive ? instinct_wish(agent, panic) : -1;
    return moved >= 0 ? moved : intent;
}

int Simulation::instinct_wish(const Bitzkey& agent, bool panic) const {
    // What moves one of little intellect to call by instinct (see INSTINCT_INTELLECT), most urgent first; -1 for nothing.
    if (INSTINCT_INTELLECT < 0 || agent.species == Species::Plant || agent.mind[Intellect] > INSTINCT_INTELLECT) return -1;
    if (agent.struck_turn >= 0 && agent.struck_turn >= turn_ - 1) return WishDefend;
    if (agent.panicked || panic) return WishFlee;
    if (agent.hunger >= 100) return WishFeed;
    if (agent.can_breed()) return WishBreed;
    return -1;
}

unsigned Simulation::deeds_of(const Bitzkey& hearer, const Bitzkey& caller) const {
    const int choice = hearer.last_choice;
    unsigned deeds = 0;
    const auto deed = [&deeds](Wish wish) { deeds |= 1U << wish; };
    if (choice >= GoNorth && choice <= WalkWest) {  // nearer the caller, or further off, by which way it set out
        const Heading& heading = HEADINGS[static_cast<std::size_t>(choice - GoNorth)];
        const int east = py_mod(caller.x - hearer.x + width_ / 2, width_) - width_ / 2, south = caller.y - hearer.y;
        const int toward = heading.dx * east + heading.dy * south;
        if (toward > 0) {
            deed(WishNear);
            if (BREED_WISH_READY <= 0 || hearer.can_breed()) deed(WishBreed);  // coming near a caller who would breed, ready itself: understood
        }
        if (toward < 0) deed(WishAway);
    }
    const int on = hearer.acted_on;
    const int near_caller = distance(caller.x, caller.y, hearer.x, hearer.y);
    if (choice == Breed && on == caller.identifier) deed(WishBreed);
    if (choice == Hunt || choice == Attack || choice == Shoot) {  // what the caller pointed at: that one, or one of that kind of thing
        const int pointed = caller.held_point;
        if ((pointed == PointOne && on >= 0 && (on == caller.point_one || on == caller.prior_point_one)) ||
            (on >= 0 && (pointed == OutsideThreat || pointed == OutsidePrey || pointed == FOE_THING))) deed(WishAttackThat);
    }
    if ((choice == Give || choice == Offer) && on == caller.identifier) deed(WishFeed);
    if (choice == FeedYoung && (caller.mother == hearer.identifier || caller.father == hearer.identifier) && near_caller <= 1) deed(WishFeed);
    if (choice == Defend && near_caller <= 3) deed(WishDefend);  // struck at one beside the caller
    if (choice == Construct || choice == BuildRoad) deed(WishBuild);
    switch (choice) {
        case Flee: deed(WishFlee); break;
        case Rest: deed(WishRest); break;
        case Eat: case Forage: case Browse: case Uproot: case Scavenge: case Feast: case EatPile: case EatCarried:
        case EatSeed: case EatMarrow: deed(WishEat); break;
        case Give: case Offer: deed(WishTrade); break;
        case Hunt: case Attack: case Defend: case Shoot: deed(WishFight); break;
        default: break;
    }
    return deeds;
}

void Simulation::credit_callers(const std::vector<Bitzkey*>& agents, const std::vector<double>& targets) {
    // How each one's turn went against what it expected of its choice, shared with the caller of its kind it heard as it
    // chose, by that caller's care for it: kin wholly, a friend by its regard, any other a quarter.
    // And, with Intent, which deeds its hearers did, how many did what it intended, and how its own turn went.
    const bool wishing = INTENT > 0 || WISH_LEARNING > 0;
    for (std::size_t index = 0; index < agents.size(); ++index) {
        Bitzkey* agent = agents[index];
        agent->call_credit = 0.0;
        agent->call_listeners = 0;
        agent->arena_credit = 0.0;
        agent->arena_listeners = 0;
        agent->influence_credit = 0.0;
        agent->influence_hearers = 0;
        agent->order_credit = 0.0;
        agent->order_hearers = 0;
        agent->wishes_done = 0;
        agent->intent_met = 0;
        agent->intent_scale_sum = 0.0;
        agent->wish_judged = wishing && agent->call_held && agent->has_last_senses && agent->chosen_turn == turn_ - 1;
        agent->wish_advantage = agent->wish_judged ? targets[index] - agent->chosen_value : 0.0;
    }
    // Wish-words (see WISH_WORDS): a hearer whose deed met the wish it heard within the window; each takes up the word.
    for (std::size_t index = 0; index < agents.size() && WISH_WORDS > 0; ++index) {
        Bitzkey& listener = *agents[index];
        if (!listener.has_last_senses || listener.chosen_turn != turn_ - 1 || listener.wish_heard_from < 0 || listener.wish_heard_wish < 0 ||
            listener.wish_met_turn == listener.wish_heard_turn || listener.chosen_turn < listener.wish_heard_turn ||
            listener.chosen_turn - listener.wish_heard_turn >= WISH_WINDOW) continue;
        Bitzkey* caller = find_agent(listener.wish_heard_from);
        if (!caller || !caller->alive() || caller == &listener) continue;
        const int wish = listener.wish_heard_wish;
        const bool first = listener.chosen_turn == listener.wish_heard_turn;
        WishWordTally& tally = wish_word_tally_[static_cast<std::size_t>(listener.species)];
        const auto at = static_cast<std::size_t>(wish);
        if (first) {
            ++(listener.wish_recognised ? tally.recognised : tally.unrecognised);
            ++(listener.wish_recognised ? tally.by_recognised[at] : tally.by_unrecognised[at]);
            const auto voice = static_cast<std::size_t>(listener.wish_heard_voice);
            ++(listener.wish_recognised ? tally.voice_recognised[voice][at] : tally.voice_unrecognised[voice][at]);
            const auto kin = static_cast<std::size_t>(std::clamp(listener.wish_heard_group, 0, 2));
            ++(listener.wish_recognised ? tally.kin_recognised[kin][at] : tally.kin_unrecognised[kin][at]);
            ++tally.trust_hearers[listener.wish_recognised ? 1 : 0][static_cast<std::size_t>(std::clamp(listener.wish_heard_trust, 0, 2))];
            if (listener.pair_heard_turn == listener.wish_heard_turn) ++tally.pair_hearers[listener.pair_known ? 1 : 0][listener.wish_recognised ? 1 : 0];
        }
        if (!((deeds_of(listener, *caller) >> wish) & 1U)) continue;
        listener.wish_met_turn = listener.wish_heard_turn;
        ++tally.met;
        ++(listener.wish_recognised ? tally.recognised_met : tally.unrecognised_met);
        ++(listener.wish_recognised ? tally.by_recognised_met[at] : tally.by_unrecognised_met[at]);
        if (first) ++tally.trust_met[listener.wish_recognised ? 1 : 0][static_cast<std::size_t>(std::clamp(listener.wish_heard_trust, 0, 2))];
        {  // by voice, as the hearers above (see wish_voice)
            const auto voice = static_cast<std::size_t>(listener.wish_heard_voice);
            ++(listener.wish_recognised ? tally.voice_recognised_met[voice][at] : tally.voice_unrecognised_met[voice][at]);
            const auto kin = static_cast<std::size_t>(std::clamp(listener.wish_heard_group, 0, 2));
            ++(listener.wish_recognised ? tally.kin_recognised_met[kin][at] : tally.kin_unrecognised_met[kin][at]);
        }
        learn_wish_word(*caller, wish, listener.wish_heard_word % WORD_KEYS, WISH_ADOPT);  // in its own voice
        learn_wish_word(listener, wish, listener.wish_heard_word, WISH_ADOPT * (listener.wish_heard_group == 1 ? DIALECT_LEARN : 1.0));
        if (listener.pair_heard_turn == listener.wish_heard_turn) {  // the thing word that came with it, taken up (see WISH_THING)
            ++tally.pair_met[listener.pair_known ? 1 : 0][listener.wish_recognised ? 1 : 0];
            if (!listener.pair_known && listener.pair_heard_thing >= 0) {
                accord(listener, *caller, listener.pair_heard_call, listener.pair_heard_sounds, listener.pair_heard_thing, false, -1);
                ++tally.pair_words_taught;
            }
        }
        if (!first && HEEDED_JOY > 0 && (wish != WishBreed || caller->can_breed())) {  // met late: heeded all the same
            const double care = family(*caller, listener) ? 1.0 : std::max(0.25, regard_for(*caller, listener));
            caller->reward += HEEDED_JOY * SOCIAL_SCALE * social_intel_scale(listener, *caller) * care * caller->value(TalkValue);
        }
    }
    if (CALL_EMPATHY <= 0 && !wishing && ARENA_PAYOFF <= 0 && INFLUENCE_JOY <= 0 && INFLUENCE_LESSON <= 0 && ORDER_JOY <= 0 && ORDER_LESSON <= 0) return;
    for (std::size_t index = 0; index < agents.size(); ++index) {
        const Bitzkey& listener = *agents[index];
        if (!listener.has_last_senses || listener.call_heeded < 0 || listener.chosen_turn != turn_ - 1) continue;
        Bitzkey* caller = find_agent(listener.call_heeded);
        if (!caller || !caller->alive() || caller == &listener) continue;
        // Its call's influence on this one, now this one's turn is judged (see INFLUENCE_JOY).
        if ((INFLUENCE_JOY > 0 || INFLUENCE_LESSON > 0) && listener.influence_turn == listener.chosen_turn && caller->influence_hearers < INFLUENCE_HEARERS &&
            (!INFLUENCE_USEFUL || targets[index] - listener.chosen_value >= 0)) {
            const double moved = listener.influence_given;
            ++caller->influence_hearers;
            caller->influence_credit += moved;
            caller->influence_life += moved;
            caller->influence_moved += moved > 0.05;
            caller->reward += INFLUENCE_JOY * moved * SOCIAL_SCALE * social_intel_scale(listener, *caller) * caller->value(TalkValue);
            InfluenceTally& tally = influence_tally_[static_cast<std::size_t>(caller->species)];
            ++tally.credited;
            tally.moved += moved > 0.05;
            tally.sum += moved;
            const auto kind = static_cast<std::size_t>(std::clamp(listener.influence_kind, 0, 4));
            ++tally.kind_count[kind];
            tally.kind_sum[kind] += moved;
            if (listener.influence_sound >= 0 && listener.influence_sound < 5) {
                ++tally.sound_count[static_cast<std::size_t>(listener.influence_sound)];
                tally.sound_sum[static_cast<std::size_t>(listener.influence_sound)] += moved;
            }
        }
        // Its word order, against this one's habit of hearing (see ORDER_JOY).
        if ((ORDER_JOY > 0 || ORDER_LESSON > 0) && listener.order_turn == listener.chosen_turn && listener.order_from == caller->identifier &&
            caller->order_hearers < INFLUENCE_HEARERS) {
            ++caller->order_hearers;
            caller->order_credit += listener.order_agreed;
            caller->reward += ORDER_JOY * listener.order_agreed * SOCIAL_SCALE * social_intel_scale(listener, *caller) * caller->value(TalkValue);
            MessageTally& tally = message_tally_[static_cast<std::size_t>(caller->species)];
            ++tally.agree_credited;
            tally.agree_credit += listener.order_agreed;
        }
        if (!caller->call_held) continue;
        if (ARENA_PAYOFF > 0 && listener.blinded_turn == listener.chosen_turn) {  // the call was all it had: shared whole
            caller->arena_credit += targets[index] - listener.chosen_value;
            ++caller->arena_listeners;
        }
        const double care = family(*caller, listener) ? 1.0 : std::max(0.25, regard_for(*caller, listener));
        const double scale = SOCIAL_SCALE * social_intel_scale(listener, *caller);
        if (CALL_EMPATHY > 0) caller->call_credit += care * scale * (targets[index] - listener.chosen_value);
        ++caller->call_listeners;
        if (!wishing) continue;
        const unsigned deeds = deeds_of(listener, *caller);
        caller->wishes_done |= deeds;
        if (caller->held_intent < 0) continue;
        const bool met = (deeds >> caller->held_intent) & 1U;
        caller->intent_met += met;
        if (met) caller->intent_scale_sum += social_intel_scale(listener, *caller);
        if (met && HEEDED_JOY > 0 && caller->intent_met <= INFLUENCE_HEARERS && (caller->held_intent != WishBreed || caller->can_breed()))  // heeded (see HEEDED_JOY); a wish to breed only when ready
            caller->reward += HEEDED_JOY * scale * care * caller->value(TalkValue);
        if (met && caller->held_intent == WishBreed && WISHED_MATING_JOY > 0) {  // it may yet come to a mating (see WISHED_MATING_JOY)
            agents[index]->breed_wish_from = caller->identifier;
            agents[index]->breed_wish_turn = turn_;
            agents[index]->breed_come_deed = listener.last_choice;
            agents[index]->breed_come_senses = listener.last_senses;
            caller->breed_wish_senses = caller->call_senses;
            caller->breed_wish_outputs = caller->call_outputs;
        }
        intent_tally_[static_cast<std::size_t>(caller->species)].count(caller->held_intent, deeds);
        if (met && LISTEN_INTENT > 0) {
            const double listener_regard = std::clamp(regard_for(listener, *caller), 0.0, 1.0);
            const double regard_multiplier = 1.0 + LISTEN_INTENT_REGARD * listener_regard;
            agents[index]->reward += LISTEN_INTENT * scale * care * regard_multiplier;  // felt next turn, as the Python version's
        } else if (!met && CALL_PRICE > 0) {
            // Ignoring a caller's intent costs the listener, scaled by regard and social scale.
            const double listener_regard = std::clamp(regard_for(listener, *caller), 0.0, 1.0);
            if (listener_regard > 0.0) {
                agents[index]->reward -= CALL_PRICE * scale * care * listener_regard;
            }
        }
        if (gathering_intent_) {
            IntentWindow& window = intent_window_[static_cast<std::size_t>(caller->species)];
            window.heard.count(caller->held_intent, deeds);
            if (const int sound = held_first_sound(*caller); sound >= 0) window.heard_by_sound[static_cast<std::size_t>(sound)].count(caller->held_intent, deeds);
            const int band = distance_band(distance(listener.was_x, listener.was_y, caller->was_x, caller->was_y));  // as they stood when they chose
            window.heard_by_band[static_cast<std::size_t>(band)].count(caller->held_intent, deeds);
            window.heard_by_hunter[listener.last_senses[SenseThreatCloseness] > 0 ? 1 : 0][static_cast<std::size_t>(band)].count(caller->held_intent, deeds);
        }
    }
    if (!gathering_intent_ || !wishing) return;
    // Bystanders, for the probe: those of each caller's kind near it, choosing when its hearers did, who didn't heed it.
    for (const Bitzkey* caller : agents) {
        if (!caller->wish_judged || caller->held_intent < 0 || !caller->alive()) continue;
        IntentWindow& window = intent_window_[static_cast<std::size_t>(caller->species)];
        for (const Bitzkey* other : nearby(*caller, BYSTANDER_REACH)) {
            if (other == caller || other->species != caller->species || !other->alive() || !other->has_last_senses ||
                other->chosen_turn != turn_ - 1 || other->call_heeded == caller->identifier) {
                continue;
            }
            const unsigned deeds = deeds_of(*other, *caller);
            (other->call_heeded < 0 ? window.unheard : window.other).count(caller->held_intent, deeds);
            if (other->call_heeded < 0) continue;
            if (const int sound = held_first_sound(*caller); sound >= 0) window.other_by_sound[static_cast<std::size_t>(sound)].count(caller->held_intent, deeds);
            const int band = distance_band(distance(other->was_x, other->was_y, caller->was_x, caller->was_y));
            window.other_by_band[static_cast<std::size_t>(band)].count(caller->held_intent, deeds);
            window.other_by_hunter[other->last_senses[SenseThreatCloseness] > 0 ? 1 : 0][static_cast<std::size_t>(band)].count(caller->held_intent, deeds);
        }
    }
}

void Simulation::note_entry(Bitzkey& agent, const Bitzkey::Memory& memory, double vividness) {
    // An experience, kept in its diary if more vivid than the faintest there, now, or there is room.
    const auto faded = [&](const Bitzkey::Entry& entry) { return entry.vividness * std::pow(DIARY_FADING, turn_ - entry.turn); };
    const auto faintest = [&] {
        return std::min_element(agent.diary.begin(), agent.diary.end(),
                                [&](const Bitzkey::Entry& a, const Bitzkey::Entry& b) { return faded(a) < faded(b); });
    };
    while (static_cast<int>(agent.diary.size()) > std::max(0, DIARY_ENTRIES)) agent.diary.erase(faintest());
    if (DIARY_ENTRIES <= 0 || vividness <= 0) return;
    if (static_cast<int>(agent.diary.size()) < DIARY_ENTRIES) {
        agent.diary.push_back({memory, vividness, turn_});
        return;
    }
    const auto weakest = faintest();
    if (faded(*weakest) < vividness) *weakest = {memory, vividness, turn_};
}

void Simulation::rein_in(Bitzkey& agent, const Senses& senses, const Values& valued) {
    // Any choice or call its brain now values beyond the Value limit, taught back to the limit: the lessons it learns
    // toward are held within it, but what they teach one output spreads to the rest through the neurons they share.
    if (VALUE_LIMIT <= 0 || !agent.brain) return;
    const double rate = learning_rate(agent);
    if (rate <= 0) return;
    for (int output = 0; output < MEMORY_GATES; ++output) {
        if (std::abs(valued[output]) <= VALUE_LIMIT) continue;
        const double limit = std::clamp(valued[output], -VALUE_LIMIT, VALUE_LIMIT);
        if (gpu_) queue_lesson(agent, senses, output, limit, rate, false, 0.0);
        else learning_brain(agent).learn(senses, output, limit, rate);
    }
}

void Simulation::foresee(Bitzkey& agent, const Foresight& change, const Senses& now) {
    // One lesson a turn, whichever thing's turn it is, so foresight costs little beside what it already learns.
    const int thing = py_mod(turn_, FORESEEN);
    const double rate = learning_rate(agent) * FORESIGHT_LEARNING;
    if (rate <= 0) return;
    if (OUTSIDE_FORESIGHT > 0) {  // and of the outside, one thing in turn, and the thing that came or went the most:
        const int seen = py_mod(turn_, OUTSIDE_SEEN);  // how near it senses it now, from what it sensed
        int most = -1;
        double moved = 0.0;
        for (int other = 0; other < OUTSIDE_SEEN; ++other) {
            const std::size_t sense = static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(other)]);
            const double by = std::abs(now[sense] - agent.last_senses[sense]);
            if (other != seen && by > moved) { moved = by; most = other; }
        }
        for (const int thing_seen : {seen, most}) {
            if (thing_seen < 0) continue;
            const double near = now[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(thing_seen)])];
            if (gpu_) queue_lesson(agent, agent.last_senses, OUTSIDE + thing_seen, near, rate * OUTSIDE_FORESIGHT, false, 0.0);
            else learning_brain(agent).learn(agent.last_senses, OUTSIDE + thing_seen, near, rate * OUTSIDE_FORESIGHT);
        }
        // Shown: attending, it read a finger last turn; what it was shown is learnt the more the more sociable and clever.
        if (SHOWN_LEARNING > 0 && agent.pointed_turn == turn_ - 1 && agent.pointed_thing >= 0 && agent.pointed_thing < OUTSIDE_SEEN) {
            const int shown = agent.pointed_thing;
            const double near = now[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(shown)])];
            const double share = rate * OUTSIDE_FORESIGHT * SHOWN_LEARNING * willing_to_learn(agent);
            if (gpu_) queue_lesson(agent, agent.last_senses, OUTSIDE + shown, near, share, false, 0.0);
            else learning_brain(agent).learn(agent.last_senses, OUTSIDE + shown, near, share);
        }
    }
    const Senses pictured = imagining(agent.last_senses, agent.last_choice);  // what it did, as if it had pictured it
    if (gpu_) queue_lesson(agent, pictured, FORESIGHT + thing, change[thing], rate, false, 0.0);
    else learning_brain(agent).learn(pictured, FORESIGHT + thing, change[thing], rate);
    if (agent.last_call < 0) return;  // and what it called, or its silence, as if it had pictured that: what follows a call
    const Senses called = imagining(agent.last_senses, imagined_call(agent.last_call));
    if (gpu_) queue_lesson(agent, called, FORESIGHT + thing, change[thing], rate, false, 0.0);
    else learning_brain(agent).learn(called, FORESIGHT + thing, change[thing], rate);
}

void Simulation::know_itself(Bitzkey& agent, double target, const Foresight& change) {
    // Each taught by what then came, no reward for knowing itself, one lesson of each kind a turn, by turns as foresight's.
    const double base = learning_rate(agent);
    const double rate = base * FORESIGHT_LEARNING;
    const auto lesson = [&](int output, double aim, double at) {
        if (at <= 0) return;
        if (gpu_) queue_lesson(agent, agent.last_senses, output, aim, at, false, 0.0);
        else learning_brain(agent).learn(agent.last_senses, output, aim, at);
    };
    const auto bit_of = [](int choice, int bit) { return (choice >> bit & 1) ? 1.0 : -1.0; };
    const int bit = py_mod(turn_, IMAGINED_BITS);
    // Agency: what the world does anyway, its next turn foreseen with nothing of its own pictured.
    const int thing = py_mod(turn_, FORESEEN);
    lesson(FORESIGHT + thing, change[thing], rate * AGENCY);
    // Itself: the choice it in the end made, instincts, whims and all; and, judged, how surprised it was.
    if (agent.last_choice >= 0 && agent.last_choice < ACTION_COUNT) lesson(OWN_CHOICE + bit, bit_of(agent.last_choice, bit), rate * SELF_FORESIGHT);
    if (agent.surprised_turn == turn_) lesson(UNSURE_OUTPUT, agent.surprised_u, rate * SELF_FORESIGHT);
    // The one it knows nearest: the choice that one made.
    if (agent.other_target >= 0) {
        const Bitzkey* other = find_agent(agent.other_target);
        if (other && other->alive() && other->chosen_turn == turn_ - 1 && other->last_choice >= 0 && other->last_choice < ACTION_COUNT)
            lesson(OTHER_CHOICE + bit, bit_of(other->last_choice, bit), rate * OTHER_FORESIGHT);
    }
    // Its focus: chosen as its actions are, taught by how its turn went; and its schema of it, one kind in turn, 1 for the
    // kind it turned to.
    if (FOCUS_DIM > 0 && agent.focus_turn == turn_ - 1 && agent.focus >= 0) {
        lesson(FOCUS + agent.focus, target, base);
        if (agent.hold_turn == turn_ - 1 && agent.hold_choice >= 0) lesson(HOLD + agent.hold_choice, target, base);  // see CAPTURE_RATE
        const int kind = py_mod(turn_, FOCUS_KINDS);
        if (SCHEMA_FORECAST <= 0) lesson(SCHEMA + kind, kind == agent.focus ? 1.0 : 0.0, rate * SELF_FORESIGHT);
        else if (agent.forecast_senses_turn == turn_ - 2 && rate * SELF_FORESIGHT > 0) {  // foreseen from the turn before (see SCHEMA_FORECAST)
            const double at = rate * SELF_FORESIGHT, aim = kind == agent.focus ? 1.0 : 0.0;
            if (gpu_) queue_lesson(agent, agent.forecast_senses, SCHEMA + kind, aim, at, false, 0.0);
            else learning_brain(agent).learn(agent.forecast_senses, SCHEMA + kind, aim, at);
        }
    }
    // The one whose gaze it saw: the focus that one turned to as it chose, all four kinds each turn (see OTHER_FOCUS_FORESIGHT).
    if (OTHER_FOCUS_FORESIGHT > 0 && agent.other_focus_turn == turn_ - 1 && agent.gazer >= 0) {
        const Bitzkey* other = find_agent(agent.gazer);
        if (other && other->alive()) {
            if (const int focus = focus_last_turn(*other); focus >= 0) {  // every kind each turn, so it learns in time
                for (int kind = 0; kind < FOCUS_KINDS; ++kind) lesson(OTHER_FOCUS + kind, kind == focus ? 1.0 : 0.0, rate * OTHER_FOCUS_FORESIGHT);
            }
        }
    }
}

void Simulation::queue_lesson(const Bitzkey& agent, const Senses& senses, int action, double target, double rate, bool traced,
                              double decay, int steps) {
    if (queue_senses_) {  // on its own core, into the animal's own queue
        queue_senses_->push_back(senses);
        queue_lessons_->push_back({agent.gpu, &queue_senses_->back(), action, target, rate, traced, decay, steps});
        return;
    }
    lesson_senses_.push_back(senses);
    lessons_.push_back({agent.gpu, &lesson_senses_.back(), action, target, rate, traced, decay, steps});
}

void Simulation::learn_queued() {
    if (gpu_ && !lessons_.empty()) {
        try {
            gpu_->learn(lessons_);
        } catch (const std::runtime_error& error) {
            leave_gpu(error);  // the lessons are lost with it
        }
    }
    lessons_.clear();
    lesson_senses_.clear();
    agent_lesson_senses_.clear();
    tile_lesson_senses_.clear();
}

void Simulation::attach(Bitzkey& agent) {
    if (!gpu_ || !agent.brain) return;
    try {
        agent.gpu = gpu_->attach(*agent.brain);
    } catch (const std::runtime_error& error) {
        agent.gpu = -1;
        leave_gpu(error);
    }
}

void Simulation::leave_gpu(const std::exception& error) {
    if (!gpu_) return;
    const auto engine = std::move(gpu_);  // gone at once, so nothing that follows calls back into it
    std::vector<gpu::BrainEngine::Handle> handles;
    std::vector<Brain*> into;
    for (const auto& agent : agents_) {
        if (agent->brain && agent->gpu >= 0) {
            handles.push_back(agent->gpu);
            into.push_back(&agent->own_brain());
        }
    }
    try {
        if (!handles.empty()) engine->download(handles, into);
    } catch (const std::runtime_error&) {  // their CPU copies stand as they were last brought back
    }
    for (const auto& agent : agents_) {
        agent->gpu = -1;
        agent->synced = -1;
    }
    lessons_.clear();
    lesson_senses_.clear();
    gpu_status_ = std::string("thinking on the CPU: the GPU failed (") + error.what() + ")";
}

void Simulation::use_engine(std::unique_ptr<gpu::BrainEngine> engine, std::string status) {
    learn_queued();  // what is waiting to be learnt, learnt where the brains are now
    sync_brains();
    const auto old = std::move(gpu_);
    for (const auto& agent : agents_) {
        agent->gpu = -1;
        agent->synced = -1;
    }
    gpu_ = std::move(engine);
    gpu_status_ = std::move(status);
    for (const auto& agent : agents_) {
        if (agent->alive()) attach(*agent);
    }
}

const Brain* Simulation::engine_brain(int handle) const {
    for (const auto& agent : agents_) {
        if (agent->gpu == handle && agent->brain) return agent->brain.get();
    }
    return nullptr;
}

void Simulation::sync(std::span<Bitzkey* const> agents) {
    if (!gpu_) return;
    std::vector<gpu::BrainEngine::Handle> handles;
    std::vector<Brain*> into;
    for (Bitzkey* agent : agents) {
        if (agent->brain && agent->gpu >= 0 && agent->synced != turn_) {  // each once a turn: it learns no more till its end
            agent->synced = turn_;
            handles.push_back(agent->gpu);
            into.push_back(&agent->own_brain());
        }
    }
    if (handles.empty()) return;
    try {
        gpu_->download(handles, into);
    } catch (const std::runtime_error& error) {
        leave_gpu(error);
    }
}

void Simulation::sync_brains() { sync_brains(0, 1, 1); }

void Simulation::sync_brains(int from, int count, int parts) {
    if (!gpu_) return;
    std::vector<gpu::BrainEngine::Handle> handles;
    std::vector<Brain*> into;
    for (const auto& agent : agents_) {
        if (agent->brain && agent->gpu >= 0 && ((agent->gpu - from) % parts + parts) % parts < count) {
            handles.push_back(agent->gpu);
            into.push_back(&agent->own_brain());
        }
    }
    if (handles.empty()) return;
    try {
        gpu_->download(handles, into);
    } catch (const std::runtime_error& error) {
        leave_gpu(error);
    }
}

bool Simulation::dies_of_age(Bitzkey& agent) {
    const double onset = AGEING * agent.lifespan;
    if (agent.age <= onset) return false;
    const double steepness = 2 * std::log(2.0) / std::pow(agent.lifespan - onset, 2.0);
    return rng().random() < steepness * (agent.age - onset);
}

namespace {
// The food it senses, by what it eats: 0 none near, to 1 beside it.
double food_near(const Bitzkey& agent, const Senses& senses) {
    const bool grazes = agent.species != Species::Predator, hunts = agent.species != Species::Grazer;
    double food = 0.0;
    if (grazes) food = std::max({senses[SenseGrassHere], senses[SenseGrassCloseness], senses[SensePlantCloseness]});
    if (hunts) food = std::max({food, senses[SensePreyCloseness], senses[SenseKillCloseness], senses[SenseCarrionCloseness]});
    return food;
}

// How much better off a brain foresees itself, all counting alike.
double worth(const Foresight& sight) {
    return sight[ForeseenHealth] + sight[ForeseenStamina] + sight[ForeseenFood] - sight[ForeseenHunger];
}

// What a turn did to what a brain foresees, as it foresees it.
Foresight what_changed(const Bitzkey& agent, const Senses& before, const Senses& now) {
    const auto scaled = [&](int sense) { return std::clamp(FORESIGHT_SCALE * (now[sense] - before[sense]), -1.0, 1.0); };
    return {scaled(SenseHunger), scaled(SenseHealth), scaled(SenseStamina), food_near(agent, now) - food_near(agent, before)};
}
}  // namespace

void Simulation::think(Bitzkey& agent) { think_all({&agent}); }

void Simulation::think_all(const std::vector<Bitzkey*>& agents) {
    auto clock = std::chrono::steady_clock::now();
    // Every hunter first surveys its territory, so that all then sense the same world whatever their
    // order; then all sense it, on every core at once, each writing only to itself.
    std::for_each(std::execution::par, agents.begin(), agents.end(), [this](Bitzkey* agent) { survey(*agent); });
    index_callers();  // who called last turn, where, and how far, for all to hear
    std::vector<Sensed> plans(agents.size());
    std::vector<std::size_t> indices(agents.size());
    std::iota(indices.begin(), indices.end(), std::size_t{0});
    std::for_each(std::execution::par, indices.begin(), indices.end(),
                  [&](std::size_t index) { plans[index] = sense(*agents[index], true); });
    std::map<int, int> paid;  // each caller's payoffs this turn
    for (std::size_t index = 0; index < agents.size(); ++index) {  // all sense the world as it stands
        Bitzkey* agent = agents[index];
        const Sensed& sensed = plans[index];
        pay_callers(*agent, sensed.situation, paid);
        if (agent->left_leader >= 0 && agent->species != Species::Plant) {
            ++followers_lost_[static_cast<std::size_t>(agent->species)][static_cast<std::size_t>(agent->left_leader)];
            agent->left_leader = -1;
        }
        note_place(*agent, sensed.senses);
        if (travelled(agent->last_action)) {
            if (sensed.situation.threat) {
                experience(*agent, Ambushed);
            } else if ((sensed.situation.grass || sensed.situation.grass_here) && !(agent->last_senses[SenseGrassSeen] != 0.0)) {
                experience(*agent, Discovery);
            }
        }
    }
    timings.sense += lap(clock);
    // A brain idle this turn isn't asked: one that can only rest (asleep with nothing to startle it, or spent), with no
    // lesson waiting on what it values now, its last turn having been as forced. Nothing it would say is used.
    std::vector<char> idle(agents.size());
    for (std::size_t index = 0; index < agents.size(); ++index) {
        const Bitzkey& agent = *agents[index];
        const std::vector<int>& options = plans[index].options;
        const bool startled = std::find(options.begin(), options.end(), Flee) != options.end() ||
                              std::find(options.begin(), options.end(), Defend) != options.end();
        const bool forced = agent.exhausted() || (SLEEP && resting_time(agent) && !agent.aloft_at_sea() && !startled);
        const bool lesson = agent.has_last_senses && (FORCED_LESSONS || !agent.last_forced || agent.last_panicked);
        idle[index] = forced && !lesson;
    }
    std::vector<std::size_t> asked;  // the rest
    for (const std::size_t index : indices) {
        if (!idle[index]) asked.push_back(index);
    }
    std::vector<Values> values(agents.size(), Values{});  // one batch of brains; the idle's left at nothing
    std::vector<double> comforts;
    comforts.reserve(agents.size());
    // Speak as heard: each about to learn from a call it made hears that call as one who heard it would: from its senses
    // as it called, with the hunter, prey and meat it saw put out of them and no call heard but its own, from beside it,
    // of its kind; and, to weigh it against, hearing nothing, and each sound alone. Six or seven more in the same batch.
    std::vector<std::size_t> speakers;  // which animal, for each of `hearing`
    std::vector<std::size_t> starts;    // where each speaker's senses begin in `hearing`, and the end
    std::vector<Senses> hearing;
    for (Bitzkey* agent : agents) agent->call_understood = agent->silence_understood = 0.0;
    if (SPEAK_AS_HEARD > 0 && OUTSIDE_FORESIGHT > 0 && FORESIGHT_LEARNING > 0) {
        std::vector<std::size_t> callers;  // each caller's place, its hearings counted as hearing_itself makes them
        std::size_t total = 0;
        for (const std::size_t index : asked) {
            const Bitzkey& agent = *agents[index];
            if (!agent.has_last_senses || agent.last_call < FirstCall) continue;
            const std::size_t count = 1 + CALL_COUNT + (agent.last_call >= FirstCall && agent.last_sounds[0] >= 0 ? 1 : 0);
            starts.push_back(total);
            callers.push_back(index);
            speakers.insert(speakers.end(), count, index);
            total += count;
        }
        starts.push_back(total);
        hearing.resize(total);
        std::vector<std::size_t> order(callers.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::for_each(std::execution::par, order.begin(), order.end(), [&](std::size_t at) {
            std::vector<Senses> heard = hearing_itself(*agents[callers[at]]);
            std::move(heard.begin(), heard.end(), hearing.begin() + static_cast<std::ptrdiff_t>(starts[at]));
        });
    }
    std::vector<Values> heard_as(hearing.size());
    // Heeding the respected (see HEED_RESPECT): each hearer of a caller of its kind it respects, its goal felt less, and
    // thought again with the call taken out.
    std::vector<std::size_t> respect_of;
    std::vector<double> respect_by;
    std::vector<Senses> respect_senses;
    if ((HEED_RESPECT > 0 || HEED_REGARD > 0 || GOAL_YIELD > 0) && !DEAF) {
        for (const std::size_t index : asked) {
            const Bitzkey& agent = *agents[index];
            const int from = plans[index].situation.heard_from;
            if (from < 0 || from == agent.identifier || agent.species == Species::Plant) continue;
            const Bitzkey* caller = find_agent(from);
            if (!caller || !caller->alive() || caller->species != agent.species) continue;
            const bool kin = family(agent, *caller);
            const double regard = kin ? 1.0 : std::clamp(regard_for(agent, *caller), 0.0, 1.0);
            const bool known = kin || herd_mate(agent, *caller) ||
                               std::any_of(agent.known.begin(), agent.known.end(), [&](const Acquaintance& a) { return a.identifier == from; });
            const double respect = known ? 1.0 : regard;  // its herd and those it knows wholly, as family
            if (respect <= 0) continue;
            Senses& senses = plans[index].senses;
            if (GOAL_YIELD > 0) {
                senses[static_cast<std::size_t>(SenseGoal + GoalUrgency)] *= 1.0 - GOAL_YIELD * respect;
                senses[static_cast<std::size_t>(SenseGoal + GoalDesire)] *= 1.0 - GOAL_YIELD * respect;
            }
            if (HEED_RESPECT > 0 || HEED_REGARD > 0) {
                respect_of.push_back(index);
                respect_by.push_back(1.0 + HEED_RESPECT * respect + HEED_REGARD * regard);  // the gain
                respect_senses.push_back(deafened(senses));
            }
        }
    }
    std::vector<Values> respect_values(respect_senses.size());
    // Influence (see INFLUENCE_JOY): each hearer of a call, of a share of them, thought again with what it heard taken out.
    std::vector<std::size_t> deaf_of;
    std::vector<Senses> deaf_senses;
    std::size_t deaf_scrambles = 0;  // those scrambled; after them, those with the units reversed
    if ((INFLUENCE_JOY > 0 || INFLUENCE_LESSON > 0) && !DEAF) {
        for (const std::size_t index : asked) {
            const Bitzkey& agent = *agents[index];
            const int from = plans[index].situation.heard_from;
            if (from < 0 || from == agent.identifier || agent.species == Species::Plant) continue;
            if (INFLUENCE_SAMPLE < 1.0 && whim(agent.identifier ^ 0x494E464C, turn_) >= INFLUENCE_SAMPLE) continue;
            deaf_of.push_back(index);
        }
        const std::size_t scrambles = deaf_of.size();
        for (std::size_t at = 0; at < scrambles && ORDER_SAMPLE > 0; ++at) {  // and some, the units it heard reversed
            const Bitzkey& agent = *agents[deaf_of[at]];
            if (agent.heard_unit_count >= 2 && whim(agent.identifier ^ 0x4F524445, turn_) < ORDER_SAMPLE) deaf_of.push_back(deaf_of[at]);
        }
        deaf_senses.resize(deaf_of.size());
        std::vector<std::size_t> order(deaf_of.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::for_each(std::execution::par, order.begin(), order.end(), [&](std::size_t at) {
            const Bitzkey& agent = *agents[deaf_of[at]];
            deaf_senses[at] = at < scrambles ? scrambled(plans[deaf_of[at]].senses, agent.identifier ^ turn_)
                                             : reversed_units(plans[deaf_of[at]].senses, agent.heard_unit_count);
        });
        deaf_scrambles = scrambles;
    }
    std::vector<Values> deaf_values(deaf_senses.size());
    if (gpu_) {  // every brain at once, on the GPUs
        const std::size_t deaf_end = asked.size() + hearing.size() + deaf_senses.size();
        const std::size_t all = deaf_end + respect_senses.size();
        std::vector<gpu::BrainEngine::Handle> handles(all);
        std::vector<Senses> senses(all);
        std::vector<std::size_t> places(all);  // the batch put together, and taken apart, on every core
        std::iota(places.begin(), places.end(), std::size_t{0});
        std::for_each(std::execution::par, places.begin(), places.end(), [&](std::size_t place) {
            if (place < asked.size()) {
                handles[place] = agents[asked[place]]->gpu;
                senses[place] = plans[asked[place]].senses;
            } else if (place < asked.size() + hearing.size()) {
                handles[place] = agents[speakers[place - asked.size()]]->gpu;
                senses[place] = hearing[place - asked.size()];
            } else if (place < deaf_end) {
                const std::size_t at = place - asked.size() - hearing.size();
                handles[place] = agents[deaf_of[at]]->gpu;
                senses[place] = deaf_senses[at];
            } else {
                handles[place] = agents[respect_of[place - deaf_end]]->gpu;
                senses[place] = respect_senses[place - deaf_end];
            }
        });
        std::vector<Values> batch(senses.size());
        try {
            if (!senses.empty()) gpu_->values(handles, senses, batch);
            std::for_each(std::execution::par, places.begin(), places.end(), [&](std::size_t place) {
                if (place < asked.size()) values[asked[place]] = batch[place];
                else if (place < asked.size() + hearing.size()) heard_as[place - asked.size()] = batch[place];
                else if (place < deaf_end) deaf_values[place - asked.size() - hearing.size()] = batch[place];
                else respect_values[place - deaf_end] = batch[place];
            });
        } catch (const std::runtime_error& error) {
            leave_gpu(error);  // and this turn's thinking is done on the CPU, below
        }
    }
    if (!gpu_) {  // on every core at once, each brain reading only itself
        std::for_each(std::execution::par, asked.begin(), asked.end(),
                      [&](std::size_t index) { values[index] = agents[index]->brain->values(plans[index].senses); });
        std::vector<std::size_t> places(hearing.size());
        std::iota(places.begin(), places.end(), std::size_t{0});
        std::for_each(std::execution::par, places.begin(), places.end(),
                      [&](std::size_t place) { heard_as[place] = agents[speakers[place]]->brain->values(hearing[place]); });
        std::vector<std::size_t> deaf_places(deaf_senses.size());
        std::iota(deaf_places.begin(), deaf_places.end(), std::size_t{0});
        std::for_each(std::execution::par, deaf_places.begin(), deaf_places.end(),
                      [&](std::size_t at) { deaf_values[at] = agents[deaf_of[at]]->brain->values(deaf_senses[at]); });
        std::vector<std::size_t> respect_places(respect_senses.size());
        std::iota(respect_places.begin(), respect_places.end(), std::size_t{0});
        std::for_each(std::execution::par, respect_places.begin(), respect_places.end(),
                      [&](std::size_t at) { respect_values[at] = agents[respect_of[at]]->brain->values(respect_senses[at]); });
    }
    if (INNER_VOICE > 0 && !DEAF) {  // its own voice (measuring only, see SelfTally)
        // Of a share of those that heard their own whisper, and of those that heard a call of their kind, each thought
        // again with all it heard taken out: how far what it heard moved its choice, by the call's first sound.
        std::vector<std::size_t> of;
        std::vector<Senses> deaf;
        for (const std::size_t index : asked) {
            const Bitzkey& agent = *agents[index];
            const Situation& situation = plans[index].situation;
            const bool outer = !situation.inner_voice && situation.heard_from >= 0 && situation.heard_from != agent.identifier &&
                               situation.heard_call >= FirstCall;
            if (!situation.inner_voice && !outer) continue;
            if (whim(agent.identifier ^ 0x494E4E52, turn_) >= SELF_SAMPLE) continue;
            of.push_back(index);
            deaf.push_back(deafened(plans[index].senses));
        }
        std::vector<Values> unheard_values(deaf.size());
        if (gpu_ && !deaf.empty()) {
            std::vector<gpu::BrainEngine::Handle> handles;
            for (const std::size_t index : of) handles.push_back(agents[index]->gpu);
            try {
                gpu_->values(handles, deaf, unheard_values);
            } catch (const std::runtime_error& error) {
                leave_gpu(error);  // and is done on the CPU, below
            }
        }
        if (!gpu_) {
            std::vector<std::size_t> places(deaf.size());
            std::iota(places.begin(), places.end(), std::size_t{0});
            std::for_each(std::execution::par, places.begin(), places.end(),
                          [&](std::size_t at) { unheard_values[at] = agents[of[at]]->brain->values(deaf[at]); });
        }
        for (std::size_t at = 0; at < of.size(); ++at) {
            const std::size_t index = of[at];
            const Bitzkey& agent = *agents[index];
            const Situation& situation = plans[index].situation;
            const std::vector<int>& options = plans[index].options;
            const auto heard = choice_odds(values[index], options), without = choice_odds(unheard_values[at], options);
            double moved = 0.0;
            for (std::size_t option = 0; option < heard.size() && option < without.size(); ++option) moved += std::abs(heard[option].second - without[option].second);
            const int sound = (situation.inner_voice ? agent.call : situation.heard_call) - FirstCall;
            if (sound < 0 || sound >= CALL_COUNT) continue;
            SelfTally& tally = self_tally_[static_cast<std::size_t>(agent.species)];
            (situation.inner_voice ? tally.inner_moved : tally.outer_moved)[static_cast<std::size_t>(sound)].add(0.5 * moved);
        }
    }
    {  // how far what it heard moved its choice, kept by each hearer till its turn is judged (see INFLUENCE_JOY)
        std::vector<std::size_t> order(deaf_scrambles);
        std::iota(order.begin(), order.end(), std::size_t{0});
        for (std::size_t at = deaf_scrambles; at < deaf_of.size(); ++at) {  // whether order mattered, in their order
            const std::size_t index = deaf_of[at];
            const std::vector<int>& options = plans[index].options;
            const auto heard = choice_odds(values[index], options), turned = choice_odds(deaf_values[at], options);
            double moved = 0.0;
            for (std::size_t option = 0; option < heard.size() && option < turned.size(); ++option) moved += std::abs(heard[option].second - turned[option].second);
            MessageTally& tally = message_tally_[static_cast<std::size_t>(agents[index]->species)];
            ++tally.order_judged;
            tally.order_moved += 0.5 * moved;
        }
        std::for_each(std::execution::par, order.begin(), order.end(), [&](std::size_t at) {
            const std::size_t index = deaf_of[at];
            Bitzkey& hearer = *agents[index];
            const std::vector<int>& options = plans[index].options;
            const auto heard = choice_odds(values[index], options), deaf = choice_odds(deaf_values[at], options);
            double moved = 0.0;
            for (std::size_t option = 0; option < heard.size() && option < deaf.size(); ++option) moved += std::abs(heard[option].second - deaf[option].second);
            hearer.influence_given = std::min(1.0, 0.5 * moved / std::max(0.05, INFLUENCE_SAMPLE));
            hearer.influence_turn = turn_;
            hearer.influence_kind = 0;
            hearer.influence_sound = -1;
            if (const Bitzkey* caller = find_agent(plans[index].situation.heard_from)) {  // what that call held, as it was made
                const int made = turn_ - 1;
                hearer.influence_kind = caller->concept_spoke_turn == made ? 4 : caller->name_spoke_turn == made ? 3
                                      : caller->deed_spoke_turn == made ? 2 : caller->lexicon_spoke_turn == made ? 1 : 0;
                hearer.influence_sound = caller->call >= FirstCall ? caller->call - FirstCall : -1;
            }
        });
    }
    for (std::size_t at = 0; at < deaf_scrambles; ++at) {  // comprehension, measuring only: what the content made it expect
        const std::size_t index = deaf_of[at];
        const Bitzkey& hearer = *agents[index];
        const Bitzkey* caller = find_agent(plans[index].situation.heard_from);
        if (!caller) continue;
        const int thing = caller->pointed_at(turn_ - 1);
        if (thing < 0 || thing >= OUTSIDE_SEEN) continue;
        const Values& real = values[index];
        const Values& scrambled_values = deaf_values[at];
        if (real.size() < static_cast<std::size_t>(OUTSIDE + OUTSIDE_SEEN) || scrambled_values.size() < real.size()) continue;
        double pointed = 0.0, others = 0.0, shift = 0.0;
        for (int other = 0; other < OUTSIDE_SEEN; ++other) {
            const double change = real[static_cast<std::size_t>(OUTSIDE + other)] - scrambled_values[static_cast<std::size_t>(OUTSIDE + other)];
            shift += std::abs(change);
            if (other == thing) pointed = change;
            else others += change;
        }
        others /= OUTSIDE_SEEN - 1;
        const auto heard = choice_odds(real, plans[index].options), turned = choice_odds(scrambled_values, plans[index].options);
        double moved = 0.0;
        for (std::size_t option = 0; option < heard.size() && option < turned.size(); ++option) moved += std::abs(heard[option].second - turned[option].second);
        const bool finger = plans[index].senses[static_cast<std::size_t>(SensePointed + PointedAny)] > 0;
        ComprehensionTally& tally = comprehension_tally_[static_cast<std::size_t>(hearer.species)][finger ? 1 : 0];
        ++tally.judged;
        tally.pointed += pointed;
        tally.others += others;
        tally.lift_sq += (pointed - others) * (pointed - others);
        tally.shift += shift / OUTSIDE_SEEN;
        tally.moved += 0.5 * moved;
    }
    for (std::size_t speaker = 0; speaker + 1 < starts.size(); ++speaker) {  // how much nearer what it saw its call brings it
        const auto from = static_cast<std::ptrdiff_t>(starts[speaker]), to = static_cast<std::ptrdiff_t>(starts[speaker + 1]);
        Bitzkey& agent = *agents[speakers[starts[speaker]]];
        const std::vector<Values> heard(heard_as.begin() + from, heard_as.begin() + to);
        agent.call_understood = understood(agent, heard);
        agent.silence_understood = understood_silence(agent, heard);
    }
    for (std::size_t index = 0; index < agents.size(); ++index) comforts.push_back(comfort(*agents[index], plans[index].situation));
    share_hearths(agents, plans);
    timings.think += lap(clock);
    // What came of each one's last choice: whatever raised its health (fullness counting with it) or its mood was a
    // success, whatever lowered them a failure, by how much; both may happen. Each learns from it on its own brain
    // alone, so on the CPU they all learn at once, on every core, each its lessons in their order, as one by one.
    std::vector<double> rewards(agents.size()), targets(agents.size()), call_targets(agents.size());
    std::vector<Foresight> changes(agents.size());
    std::array<double, 4> last_surprised;  // of each species, the last judged's surprise, for the control (see SelfTally)
    last_surprised.fill(-1.0);
    std::array<int, 4> last_schema_top;  // of each species, the last judged's schema's likeliest focus, for the control (see FocusShiftTally)
    last_schema_top.fill(-1);
    std::array<bool, 4> last_schema_called{};  // and whether that schema called a move for its own animal (the fair score's control)
    for (std::size_t index = 0; index < agents.size(); ++index) {
        Bitzkey& agent = *agents[index];
        if (!agent.has_last_senses) continue;
        rewards[index] = agent.reward + wellbeing(agent) - agent.last_wellbeing + comforts[index] - agent.last_comfort;
        // Having chosen to sit the weather out, it feels it the more (Resting unease); asleep or spent, it had no choice.
        if (agent.last_choice == Rest && !agent.last_forced) rewards[index] -= RESTING_UNEASE * plans[index].situation.exposure;
        if (CUE_DESIRE > 0 && agent.cue_sound >= 0 && agent.last_choice >= 0 && agent.last_choice < ACTION_COUNT) {
            CueTally& tally = cue_tally_[static_cast<std::size_t>(agent.species)];
            ++tally.heard;
            tally.wanted += agent.cue_wanted >= 0;
            const bool did = agent.cue_wanted == agent.last_choice;
            tally.done += did;
            if (rewards[index] > 0) {  // that sound came before something good
                if (did) { ++tally.paid; rewards[index] += agent.cue_want; }  // what it wanted, found
                if (agent.cue_tally.empty()) agent.cue_tally.assign(CALL_COUNT, {});
                auto& row = agent.cue_tally[static_cast<std::size_t>(agent.cue_sound)];
                for (float& t : row) t *= static_cast<float>(CUE_KEEP);
                const int about = CUE_BLIND > 0 ? static_cast<int>(whim(agent.identifier ^ 0x43554542, turn_) * ACTION_COUNT) % ACTION_COUNT : agent.last_choice;
                row[static_cast<std::size_t>(about)] += 1.0F;
            }
        }
        changes[index] = what_changed(agent, agent.last_senses, plans[index].senses);
        agent.agency = agent.surprised_u = 0.0;  // unknown, unless judged below
        if (agent.expects && FORESIGHT_LEARNING > 0) {  // what came, against what it imagined
            agent.surprise = agent.change_size = 0.0;
            for (int thing = 0; thing < FORESEEN; ++thing) {
                agent.surprise += std::abs(changes[index][thing] - std::clamp(agent.expected[thing], -1.0, 1.0)) / FORESEEN;
                agent.change_size += std::abs(changes[index][thing]) / FORESEEN;
            }
            agent.surprised_turn = turn_;
            rewards[index] += SURPRISE_JOY * (0.5 + agent.feeling(Curiosity)) * agent.surprise;
            if (PROGRESS_JOY > 0) {  // its errors falling: joy in getting better (see PROGRESS_JOY)
                agent.progress = 0.0;
                const double fast = std::clamp(PROGRESS_FAST, 0.0, 1.0), slow = std::clamp(PROGRESS_SLOW, 0.0, 1.0);
                for (int thing = 0; thing < FORESEEN; ++thing) {
                    const double error = std::abs(changes[index][thing] - std::clamp(agent.expected[thing], -1.0, 1.0));
                    if (agent.error_fast[thing] == 0.0 && agent.error_slow[thing] == 0.0)  // its first: both start there, so a newborn's slow mean doesn't lag
                        agent.error_fast[thing] = agent.error_slow[thing] = error;
                    agent.error_fast[thing] += fast * (error - agent.error_fast[thing]);
                    agent.error_slow[thing] += slow * (error - agent.error_slow[thing]);
                    agent.progress += std::max(0.0, agent.error_slow[thing] - agent.error_fast[thing]);
                }
                rewards[index] += PROGRESS_JOY * (0.5 + agent.feeling(Curiosity)) * agent.progress;
            }
            // Agency (measuring only): what came, against what it foresaw of another option it pictured, and of none.
            const auto off = [&](const Foresight& sight) {
                double sum = 0.0;
                for (int thing = 0; thing < FORESEEN; ++thing) sum += std::abs(changes[index][thing] - std::clamp(sight[thing], -1.0, 1.0)) / FORESEEN;
                return sum;
            };
            SelfTally& tally = self_tally_[static_cast<std::size_t>(agent.species)];
            const double plain = off(agent.expected_plain);
            if (agent.expects_other) tally.agency_other.add(off(agent.expected_other) - agent.surprise);
            tally.agency_plain.add(plain - agent.surprise);
            self_by_mind_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))].agency.add(plain - agent.surprise);
            // Its agency, felt (see AGENCY): how much better its own deed pictured foresaw what came than nothing pictured;
            // and its surprise as a share, 0 foreseen exactly, a half as good as foreseeing no change.
            if (AGENCY > 0 && plain + agent.surprise > 1e-9) agent.agency = (plain - agent.surprise) / (plain + agent.surprise);
            if (agent.surprise + agent.change_size > 1e-9) agent.surprised_u = agent.surprise / (agent.surprise + agent.change_size);
            // Felt certainty: how surprised it foresaw it would be, against how surprised it was; and against how surprised
            // the last of its kind judged before it was, a pairing by chance, the control.
            tally.certainty.add(agent.unsure, agent.surprised_u);
            minds_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))].certainty.add(agent.unsure, agent.surprised_u);
            double& before = last_surprised[static_cast<std::size_t>(agent.species)];
            if (before >= 0) tally.certainty_control.add(agent.unsure, before);
            before = agent.surprised_u;
        }
        {  // how well it foresaw itself, and the one it knows nearest, and its own focus (see SELF_FORESIGHT)
            SelfTally& tally = self_tally_[static_cast<std::size_t>(agent.species)];
            const auto count = [](SelfTally::Guesses& guesses, int guess, int done, bool repeated) {
                ++guesses.judged;
                for (int bit = 0; bit < IMAGINED_BITS; ++bit) guesses.bits += (guess >> bit & 1) == (done >> bit & 1);
                guesses.exact += guess == done;
                guesses.repeated += repeated;
            };
            if (agent.own_guess >= 0) {
                count(tally.own, agent.own_guess, agent.last_choice, agent.prior_choice == agent.last_choice);
                auto& mind = minds_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
                ++mind.judged;
                mind.exact += agent.own_guess == agent.last_choice;
                mind.repeated += agent.prior_choice == agent.last_choice;
                auto& young = childhood_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
                const bool exact = agent.own_guess == agent.last_choice, same = agent.prior_choice == agent.last_choice;
                if (agent.infant()) ++young.infant_judged, young.infant_exact += exact, young.infant_repeated += same;
                else ++young.grown_judged, young.grown_exact += exact, young.grown_repeated += same;
                if (agent.brain && agent.brain->skips) {
                    auto& skipping = skips_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
                    ++skipping.judged, skipping.exact += exact, skipping.repeated += same;
                }
            }
            if (agent.other_target >= 0) {
                const Bitzkey* other = find_agent(agent.other_target);
                if (other && other->alive() && other->chosen_turn == turn_ - 1)
                    count(tally.other, agent.other_guess, other->last_choice, other->prior_choice == other->last_choice);
            }
            if (agent.gazer_turn == turn_ - 1 && agent.gazer >= 0) {  // gaze (see GAZE_SENSE, GazeTally)
                auto& gaze = gaze_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
                const Bitzkey* other = find_agent(agent.gazer);
                if (other && other->alive()) {
                    auto& g = gaze;
                    if (agent.reflected) ++g.reflections, g.reflection_gazing += agent.gazed_at, g.reflection_fled += agent.gazed_at && agent.last_choice == Flee;
                    if (preys_on(*other, agent)) {
                        const bool fled = agent.last_choice == Flee;
                        if (agent.gazed_at) ++gaze.hunter_gazing, gaze.fled_gazing += fled;
                        else ++gaze.hunter_not_gazing, gaze.fled_not_gazing += fled;
                    }
                    if (agent.other_focus_turn == turn_ - 1) {
                        if (const int focus = focus_last_turn(*other); focus >= 0) {
                            const auto top = std::max_element(agent.other_focus.begin(), agent.other_focus.end()) - agent.other_focus.begin();
                            if (agent.reflected) ++gaze.reflection_judged, gaze.reflection_right += top == focus, gaze.reflection_same += agent.gazer_focus == focus;
                            else ++gaze.other_judged, gaze.other_right += top == focus, gaze.other_same_as_seen += agent.gazer_focus == focus;
                        }
                    }
                }
            }
            if (agent.focus_turn == turn_ - 1 && agent.focus >= 0) {
                ++tally.focus[static_cast<std::size_t>(agent.focus)];
                auto& valued = focus_value_tally_[static_cast<std::size_t>(agent.species)];  // see FocusValueTally
                ++valued.turns;
                for (std::size_t kind = 0; kind < 4; ++kind) valued.value[kind] += agent.focus_valued[kind], valued.tired[kind] += agent.focus_tired[kind];
                ++valued.top[static_cast<std::size_t>(std::max_element(agent.focus_valued.begin(), agent.focus_valued.end()) - agent.focus_valued.begin())];
                if (agent.hold_turn == turn_ - 1) {  // see CaptureTally
                    auto& capture = capture_tally_[static_cast<std::size_t>(agent.species)];
                    ++capture.turns, capture.held += agent.hold_choice == HoldOn;
                    capture.taken += agent.captured_turn == turn_ - 1, capture.resisted += agent.resisted_turn == turn_ - 1;
                }
                const bool forecast = SCHEMA_FORECAST > 0;  // judged as foreseen the turn before (see SCHEMA_FORECAST)
                const auto& schema = forecast ? agent.forecast : agent.schema;
                if (forecast ? agent.forecast_turn == turn_ - 2 : agent.schema_turn == turn_ - 1) {
                    const auto top = std::max_element(schema.begin(), schema.end()) - schema.begin();
                    ++tally.schema.judged;
                    tally.schema.exact += top == agent.focus;
                    tally.schema.repeated += agent.prior_focus == agent.focus;
                    auto& mind = self_by_mind_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
                    ++mind.schema_judged, mind.schema_right += top == agent.focus, mind.schema_repeated += agent.prior_focus == agent.focus;
                    if (agent.prior_focus >= 0) {  // its schema where its focus moved, or where it foresaw a move (see FocusShiftTally)
                        auto& shift = focus_shift_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
                        const bool moved = agent.prior_focus != agent.focus, foresaw = top != agent.prior_focus;
                        shift.shifts += moved, shift.shift_foreseen += moved && top == agent.focus;
                        shift.predicted += foresaw, shift.predicted_right += foresaw && top == agent.focus;
                        const int other_top = last_schema_top[static_cast<std::size_t>(agent.species)];
                        if (moved && other_top >= 0) ++shift.control_shifts, shift.control_foreseen += other_top == agent.focus;
                        if (other_top >= 0 && last_schema_called[static_cast<std::size_t>(agent.species)] && other_top != agent.prior_focus)  // the paired schema called a move, as often as it does for its own
                            ++shift.control_predicted, shift.control_predicted_right += other_top == agent.focus;
                        // The gauge's guess from what the schema sensed: its focus going into the choice before, and how
                        // long held; then the table learns where focus went (see GaugeTally).
                        if (forecast && agent.gauge_prev_turn == turn_ - 2 && agent.gauge_prev_kind >= 0) {
                            auto& gauge = gauge_tally_[static_cast<std::size_t>(agent.species)];
                            int band = 0;
                            for (int held = std::max(1, agent.gauge_prev_held) - 1; held > 0 && band < GAUGE_BANDS - 1; held >>= 1) ++band;
                            auto& row = gauge.table[static_cast<std::size_t>(agent.gauge_prev_kind)][static_cast<std::size_t>(band)];
                            int guess = agent.gauge_prev_kind;  // with nothing learnt, that it stays
                            for (int kind = 0; kind < FOCUS_KINDS; ++kind)
                                if (row[static_cast<std::size_t>(kind)] > row[static_cast<std::size_t>(guess)]) guess = kind;
                            const bool called = guess != agent.prior_focus;
                            gauge.shifts += moved, gauge.shift_foreseen += moved && guess == agent.focus;
                            gauge.predicted += called, gauge.predicted_right += called && guess == agent.focus;
                            if (moved && CAPTURE_RATE > 0) {  // takings, which the gauge cannot see coming, against its own moves
                                auto& capture = capture_tally_[static_cast<std::size_t>(agent.species)];
                                if (agent.captured_turn == turn_ - 1) ++capture.judged_takings, capture.schema_right += top == agent.focus, capture.gauge_right += guess == agent.focus;
                                else ++capture.judged_own, capture.own_schema_right += top == agent.focus, capture.own_gauge_right += guess == agent.focus;
                            }
                            ++row[static_cast<std::size_t>(agent.focus)];
                        }
                    }
                    last_schema_top[static_cast<std::size_t>(agent.species)] = static_cast<int>(top);
                    last_schema_called[static_cast<std::size_t>(agent.species)] = agent.prior_focus >= 0 && top != agent.prior_focus;
                }
            }
        }
        auto& initiative = drive_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
        if (agent.last_choice >= 0 && agent.last_choice < ACTION_COUNT && !agent.last_forced) {  // getting used to it (see REWARD_ADAPTATION)
            double& habit = agent.habit[static_cast<std::size_t>(agent.last_choice)];
            const double felt = rewards[index];
            if (REWARD_ADAPTATION > 0) {
                const double used = REWARD_ADAPTATION * (1.5 - agent.feeling(Patience)) * std::max(0.0, habit);
                rewards[index] -= used;
                initiative.adapted += used;
            }
            habit += std::clamp(ADAPT_RATE, 0.0, 1.0) * (felt - habit);
        }
        ++initiative.turns;
        initiative.progress += agent.progress;
        initiative.reward += rewards[index];
        initiative.habit_top += *std::max_element(agent.habit.begin(), agent.habit.end());
        initiative.repeated += agent.choice_kind == 1, initiative.new_actions += agent.choice_kind == 2, initiative.kept += agent.choice_kind == 3;
        if (agent.surge_turn >= turn_ - 10) ++initiative.after_turns, initiative.after_reward += rewards[index];
        const std::vector<int>& options = plans[index].options;
        double best = values[index][options[0]];
        for (const int option : options) best = std::max(best, values[index][option]);
        targets[index] = limited_value(rewards[index] + discount(agent) * best);  // held within the Value limit
        agent.surge *= std::clamp(SURGE_DECAY, 0.0, 1.0);  // the surge fades, and a turn far better than foreseen lifts it (see SURGE_THRESHOLD)
        if (SURGE_THRESHOLD > 0 && agent.chosen_turn == turn_ - 1) {
            const double gap = targets[index] - agent.chosen_value;
            if (agent.gap_spread <= 0) {  // its first: the usual starts there, generously spread
                agent.gap_mean = gap, agent.gap_spread = 0.25;
            } else {
                const double excess = (gap - agent.gap_mean) / std::max(agent.gap_spread, SURGE_SPREAD_FLOOR) * (0.5 + agent.feeling(Moodiness));
                const double lift = std::min(1.0, excess / (2.0 * SURGE_THRESHOLD));
                if (excess > SURGE_THRESHOLD && lift > agent.surge) {
                    agent.surge = lift;
                    agent.surge_turn = turn_;
                    ++initiative.surges;
                }
                agent.gap_spread += SURGE_BASELINE * (std::abs(gap - agent.gap_mean) - agent.gap_spread);
                agent.gap_mean += SURGE_BASELINE * (gap - agent.gap_mean);
            }
        }
        initiative.surge_sum += agent.surge;
        double best_call = values[index][call_output(Silent)];
        for (const int call : plans[index].calls) best_call = std::max(best_call, values[index][call_output(call)]);
        // What its call (or silence) is taught: the whole turn, as any choice, or by the Call baseline only the call's own
        // part, beyond keeping quiet: its own pleasures and habit, less the hunger its sounds cost (silence's own part 0).
        agent.call_whole = rewards[index] + discount(agent) * best_call + CALL_HABIT * agent.habit_pull + SPEAK_AS_HEARD * agent.call_understood;
        agent.call_part = agent.call_pleasure + CALL_HABIT * agent.habit_pull + SPEAK_AS_HEARD * agent.call_understood - call_cost(agent);
        call_targets[index] = CALL_BASELINE <= 0 ? limited_value(agent.call_whole)
                                                 : limited_value((1 - CALL_BASELINE) * agent.call_whole + CALL_BASELINE * agent.call_part);
    }
    gauge_understanding(agents, plans);  // how well each one's pointing was understood
    credit_callers(agents, targets);  // what each one's call did to those who heard it, before any learns
    const auto taught = [&](std::size_t index) {  // whether it learns from its last turn: not one it had no choice in, by the rule
        return agents[index]->has_last_senses && (FORCED_LESSONS || !agents[index]->last_forced || agents[index]->last_panicked);  // a panicked flight teaches
    };
    const auto teach = [&](std::size_t index) {
        settle_call(*agents[index]);  // its call of two turns ago, now its listeners' turn is judged
        if (taught(index)) learn(*agents[index], targets[index], rewards[index], true, call_targets[index]);
        if (taught(index) && FORESIGHT_LEARNING > 0) foresee(*agents[index], changes[index], plans[index].senses);
        if (taught(index)) know_itself(*agents[index], targets[index], changes[index]);  // the self-model's lessons
        rein_in(*agents[index], plans[index].senses, values[index]);
    };
    if (gpu_) {  // queued for the GPUs: each animal's lessons on its own core, then joined in the animals' order
        agent_lesson_senses_.assign(agents.size(), {});
        std::vector<std::vector<gpu::BrainEngine::Lesson>> batches(agents.size());
        std::for_each(std::execution::par, indices.begin(), indices.end(), [&](std::size_t index) {
            queue_senses_ = &agent_lesson_senses_[index];
            queue_lessons_ = &batches[index];
            teach(index);
            queue_senses_ = nullptr;
            queue_lessons_ = nullptr;
        });
        for (const auto& batch : batches) lessons_.insert(lessons_.end(), batch.begin(), batch.end());
    }
    else std::for_each(std::execution::par, indices.begin(), indices.end(), teach);
    for (std::size_t index = 0; index < agents.size(); ++index) {
        if (taught(index) && rewards[index] > 0) experience(*agents[index], Lesson);  // a choice that turned out well
    }
    learn_queued();  // on the GPUs, every brain's lessons at once
    timings.learn += lap(clock);
    // Choosing, in three passes with the same outcome as one by one: first, in their order, what the world's one
    // stream of chance decides (primal fear, and the roll each choice is made by); then on every core at once, each
    // its own choice from its own values; then, in their order, what all share (the insights).
    std::vector<int> choices(agents.size());
    std::vector<double> rolls(agents.size()), explores(agents.size()), restless(agents.size()), call_rolls(agents.size());
    for (std::size_t index = 0; index < agents.size(); ++index) {
        Bitzkey& agent = *agents[index];
        Situation& situation = plans[index].situation;
        std::vector<int>& options = plans[index].options;
        if (primal_fear(agent, situation.hunter)) {
            // Overcome: it panics, fleeing the hunter, or freezes where it stands, whatever its brain wants.
            if (rng().random() < PRIMAL_FREEZE * (1 - agent.intelligence())) {
                situation.frozen = true;
                options = {Rest};
            } else {
                situation.panic = true;
                options = {Flee};
            }
        } else if (agent.panicked && situation.assailant) {
            // Fight or flight, decided by fear: it breaks off and flees its assailant.
            situation.hunter = situation.assailant;
            situation.panic = true;
            options = {Flee};
        } else if (situation.fire && !fire_friendly(agent, *situation.fire) && rng().random() < FIRE_PANIC) {
            situation.hunter = nullptr;  // it runs from the fire
            situation.panic = true;
            options = {Flee};
        } else if (situation.retry_to && std::find(options.begin(), options.end(), Address) != options.end() &&
                   whim(agent.identifier ^ 0x52455452, turn_) < agent.feeling(Sociability)) {
            options = {Address};  // unanswered, it must say its word again, the more surely the more sociable it is
        }
        rolls[index] = rng().random();
        explores[index] = rng().random();
        restless[index] = rng().random();
        call_rolls[index] = rng().random();
    }
    // Imagining: each animal free to think pictures taking its best-valued options, and its brain foresees what would
    // come of each. One more batch of brains, the same brain several times in it.
    std::vector<std::vector<std::pair<int, Foresight>>> imagined(agents.size());
    if (IMAGINATION > 0 && FORESIGHT_LEARNING > 0) {
        clock = std::chrono::steady_clock::now();
        std::vector<gpu::BrainEngine::Handle> handles;
        std::vector<Senses> pictured;
        std::vector<std::pair<std::size_t, int>> whose;  // which animal, and the option pictured
        for (std::size_t index = 0; index < agents.size(); ++index) {
            const Bitzkey& agent = *agents[index];
            const Situation& situation = plans[index].situation;
            std::vector<int> best = plans[index].options;
            if (idle[index] || best.size() < 2 || agent.exhausted() || (SLEEP && resting_time(agent)) || situation.hunter ||
                situation.threats > 0 || situation.assailant || agent.hunger >= 100) continue;
            const std::size_t count = std::min<std::size_t>(IMAGINED_OPTIONS, best.size());
            std::partial_sort(best.begin(), best.begin() + static_cast<std::ptrdiff_t>(count), best.end(),
                              [&](int a, int b) { return values[index][a] > values[index][b]; });
            for (std::size_t at = 0; at < count; ++at) {
                handles.push_back(agent.gpu);
                whose.emplace_back(index, best[at]);
            }
        }
        pictured.resize(whose.size());  // each pictured on every core
        {
            std::vector<std::size_t> places(whose.size());
            std::iota(places.begin(), places.end(), std::size_t{0});
            std::for_each(std::execution::par, places.begin(), places.end(),
                          [&](std::size_t place) { pictured[place] = imagining(plans[whose[place].first].senses, whose[place].second); });
        }
        std::vector<Values> foreseen(pictured.size());
        if (gpu_ && !pictured.empty()) {
            try {
                gpu_->values(handles, pictured, foreseen);
            } catch (const std::runtime_error& error) {
                leave_gpu(error);  // and is done on the CPU, below
            }
        }
        if (!gpu_) {
            std::vector<std::size_t> places(pictured.size());
            std::iota(places.begin(), places.end(), std::size_t{0});
            std::for_each(std::execution::par, places.begin(), places.end(),
                          [&](std::size_t place) { foreseen[place] = agents[whose[place].first]->brain->values(pictured[place]); });
        }
        for (std::size_t place = 0; place < pictured.size(); ++place) {
            Foresight sight{};
            for (int thing = 0; thing < FORESEEN; ++thing) sight[thing] = foreseen[place][FORESIGHT + thing];
            imagined[whose[place].first].emplace_back(whose[place].second, sight);
        }
        timings.think += lap(clock);
    }
    // Naming: the teller each heard last turn, if any (a caller who told in surprise).
    std::vector<Bitzkey*> told(agents.size(), nullptr);
    const auto may_itch = [this](const Bitzkey& agent, const Situation& situation) {  // herd near, its call its own choice
        return situation.herd_near > 0 && !situation.panic && !situation.frozen && !(CUES && agent.struck_turn >= turn_ - 1) &&
               !(CUES && whim(agent.identifier ^ 0x5A17, turn_) >= agent.intelligence());
    };
    for (std::size_t index = 0; NAMING > 0 && index < agents.size(); ++index) {
        const Situation& situation = plans[index].situation;
        if (idle[index] || situation.heard_from < 0) continue;
        Bitzkey* caller = find_agent(situation.heard_from);
        if (caller && caller->alive() && caller->named >= 0 && caller->named_turn == turn_ - 1 && caller != agents[index]) told[index] = caller;
    }
    // Gossip: a name heard this turn, of another than itself or the caller; all weighed first, then taken in, so that
    // what one hears does not change what another is told this turn (see GOSSIP).
    struct Hearsay {
        Bitzkey* hearer;
        const Bitzkey* named;
        double view, weight;
    };
    std::vector<Hearsay> hearsay;
    for (std::size_t index = 0; GOSSIP > 0 && index < agents.size(); ++index) {
        Bitzkey& agent = *agents[index];
        if (idle[index] || agent.called_turn != turn_ || agent.called_one < 0 || agent.word_from < 0) continue;
        const Bitzkey* caller = find_agent(agent.word_from);
        const Bitzkey* named = find_agent(agent.called_one);
        if (!caller || !named || !caller->alive() || !named->alive() || named == caller || named == &agent || caller == &agent) continue;
        const double view = raw_regard_for(*caller, *named);
        const double trust = family(agent, *caller) ? 1.0 : std::clamp(regard_for(agent, *caller), 0.0, 1.0);
        const double weight = GOSSIP * trust * std::clamp(caller->call_urgency, 0.0, 1.0) * agent.feeling(Sociability);
        if (view != 0.0 && weight > 0.0) hearsay.push_back({&agent, named, view, weight});
    }
    for (const Hearsay& one : hearsay) {
        Bitzkey& agent = *one.hearer;
        const bool knew = std::any_of(agent.known.begin(), agent.known.end(), [&](const Acquaintance& a) { return a.identifier == one.named->identifier; });
        const double before = raw_regard_for(agent, *one.named);
        note_deed(agent, *one.named, one.view, one.weight, PlainDeed, true, false);
        GossipTally& tally = gossip_tally_[static_cast<std::size_t>(agent.species)];
        ++tally.heard;
        tally.ill += one.view < 0;
        tally.hearsay += !knew;
        tally.shift += std::abs(raw_regard_for(agent, *one.named) - before);
    }
    // How fresh an option is to an animal: 1 if untried or BOREDOM_HORIZON turns past, 0 if just done.
    std::vector<Values> unamplified(respect_of.size());  // what its brain itself made of it, for its lesson
    std::vector<int> respect_at(agents.size(), -1);
    for (std::size_t at = 0; at < respect_of.size(); ++at) {  // the respected call's pull, made the stronger (see HEED_RESPECT)
        Values& heard = values[respect_of[at]];
        unamplified[at] = heard;
        respect_at[respect_of[at]] = static_cast<int>(at);
        const Values& deaf = respect_values[at];
        const double gain = respect_by[at];
        for (int action = 0; action < ACTION_COUNT; ++action) {
            const auto o = static_cast<std::size_t>(action);
            heard[o] = deaf[o] + gain * (heard[o] - deaf[o]);
        }
    }
    const auto novelty = [this](const Bitzkey& agent, int option) {
        const int tried = agent.last_tried[static_cast<std::size_t>(option)];
        return tried ? std::min(1.0, (turn_ + 1 - tried) / static_cast<double>(BOREDOM_HORIZON)) : 1.0;
    };
    const auto hungry_meal = [](const Bitzkey& agent, int option) {
        return agent.hunger >= 50 && (option <= Feast || option == EatPile || option == EatCarried || option == EatSeed);
    };
    std::for_each(std::execution::par, indices.begin(), indices.end(), [&](std::size_t index) {
        Bitzkey& agent = *agents[index];
        Situation& situation = plans[index].situation;
        std::vector<int>& options = plans[index].options;
        if (agent.exhausted()) {  // spent: it can do nothing but rest, whatever it fears
            situation.panic = situation.frozen = false;
            options = {Rest};
        } else if (SLEEP && resting_time(agent) && !agent.aloft_at_sea() && !situation.panic && !situation.frozen) {
            std::vector<int> asleep{Rest};  // its night: it rests, unless startled awake by a hunter or a blow
            for (const int option : options) {
                if (option == Flee || option == Defend) asleep.push_back(option);
            }
            options = std::move(asleep);
        }
        Values valued = values[index];
        double hungriest = 0.0;  // of its infants about it
        for (const Bitzkey* child : situation.young) hungriest = std::max(hungriest, std::min(100.0, child->hunger));
        add_instincts(agent, valued, options, agent.hunger, hungriest);
        add_scruples(agent, valued, situation);
        hope_for_untried(agent, valued, options);
        if (agent.meant_turn == turn_ && agent.meant_liked && !agent.meant_for_other && agent.meant_deed >= 0 && DUTY_SWAY != 0 &&
            std::find(options.begin(), options.end(), agent.meant_deed) != options.end()) {  // told: its duty sways it
            valued[agent.meant_deed] += TEMPERATURE * DUTY_SWAY * std::log(std::max(0.01, duty(agent)));
        }
        agent.cue_sound = agent.cue_wanted = -1;
        agent.cue_want = 0.0;
        if (CUE_DESIRE > 0 && !idle[index]) {  // a sound it heard stirs wanting what that sound has come before
            double loudest = 0.0;
            for (int call = FirstCall; call < CALL_OPTIONS; ++call) {
                const double heard = plans[index].senses[static_cast<std::size_t>(heard_sense(call, 0))];
                if (heard > loudest) { loudest = heard; agent.cue_sound = call - FirstCall; }
            }
            if (agent.cue_sound >= 0 && !agent.cue_tally.empty()) {
                const auto& row = agent.cue_tally[static_cast<std::size_t>(agent.cue_sound)];
                double total = 0.0, top = 0.0;
                int wanted = -1;
                for (const int option : options) {
                    if (option < 0 || option >= ACTION_COUNT) continue;
                    total += row[static_cast<std::size_t>(option)];
                    if (row[static_cast<std::size_t>(option)] > top) { top = row[static_cast<std::size_t>(option)]; wanted = option; }
                }
                if (wanted >= 0 && total > 0) {
                    agent.cue_wanted = wanted;
                    agent.cue_want = CUE_DESIRE * top / total * std::min(1.0, total / 5.0);
                    valued[static_cast<std::size_t>(wanted)] += agent.cue_want;
                }
            }
        }
        if (!imagined[index].empty()) {  // each against the others, so imagining favours none of them over the rest of its options
            double mean = 0.0;
            for (const auto& [option, sight] : imagined[index]) mean += worth(sight) / static_cast<double>(imagined[index].size());
            // trusted the less the more surprised it foresees it will be (see CERTAINTY_TRUST)
            const double trust = 1.0 - CERTAINTY_TRUST * std::clamp(values[index][UNSURE_OUTPUT], 0.0, 1.0);
            for (const auto& [option, sight] : imagined[index]) valued[option] += IMAGINATION * trust * (worth(sight) - mean);
        }
        const auto odds = choice_odds(valued, options);
        double roll = rolls[index];
        int choice = options.back();
        // In peril, with a hunter or threat near, struck, or starving, it heeds its brain alone: curiosity pales.
        const bool peril = situation.hunter || situation.threats > 0 || situation.assailant || agent.hunger >= 100;
        const double curiosity = agent.feeling(Curiosity);
        if (!peril && options.size() > 1 && explores[index] < CURIOUS_EXPLORATION * curiosity) {
            // Curious, it tries any of its options, whatever its brain makes of them.
            choice = options[std::min(options.size() - 1, static_cast<std::size_t>(roll * static_cast<double>(options.size())))];
        } else {
            for (const auto& [option, chance] : odds) {
                roll -= chance;
                if (roll < 0) {
                    choice = option;
                    break;
                }
            }
            // Restless, or bored of whatever it chose, it does another of its options, the likelier the longer since it
            // last did it; a hungry animal is never bored off its meal.
            const double restlessness = (choice == Rest ? RESTLESS_CURIOSITY * (0.5 + curiosity) : 0.0) + BOREDOM_DRIVE * agent.boredom;
            if (!peril && !hungry_meal(agent, choice) && options.size() > 1 && restless[index] < restlessness) {
                std::vector<int> others;
                double weight = 0.0;
                for (const int option : options) {
                    if (option == choice) continue;
                    others.push_back(option);
                    weight += 0.01 + novelty(agent, option);
                }
                double pick = restless[index] / restlessness * weight;
                for (const int option : others) {
                    choice = option;
                    pick -= 0.01 + novelty(agent, option);
                    if (pick < 0) break;
                }
            }
        }
        // Surging, it keeps to what it did (see SURGE_PERSIST); and how this choice stands to its last, counted later.
        agent.choice_kind = 0;
        if (!peril && agent.surge > 0 && agent.last_choice >= 0 && choice != agent.last_choice &&
            std::find(options.begin(), options.end(), agent.last_choice) != options.end() &&
            whim(agent.identifier ^ 0x53555247, turn_) < SURGE_PERSIST * agent.surge) {
            choice = agent.last_choice;
            agent.choice_kind = 3;
        }
        else if (choice == agent.last_choice) agent.choice_kind = 1;
        else if (choice >= 0 && choice < ACTION_COUNT && agent.last_tried[static_cast<std::size_t>(choice)] + BOREDOM_HORIZON < turn_ + 1) agent.choice_kind = 2;
        if (!peril && options.size() > 1) {  // the same few things weary it; something long undone, or a needed meal, refreshes it
            const double fresh = hungry_meal(agent, choice) ? 1.0 : novelty(agent, choice);
            agent.boredom = std::clamp(agent.boredom + BOREDOM_RISE * (1.0 - fresh) - BOREDOM_RELIEF * fresh, 0.0, 1.0);
            agent.last_tried[static_cast<std::size_t>(choice)] = turn_ + 1;
        }
        // The urge to speak: the young and sociable go up to one they may address, now and then, whatever they chose.
        if (!peril && !idle[index] && choice != Address && std::find(options.begin(), options.end(), Address) != options.end() &&
            whim(agent.identifier ^ 0x42414241, turn_) < babble_urge(agent) * agent.feeling(Sociability)) {
            choice = Address;
            situation.babble_addressed = true;
        }
        agent.odds.fill(0.0);
        agent.odds_offered = 0;
        for (const auto& [option, chance] : odds) {
            agent.odds[option] = chance;
            agent.odds_offered |= 1U << option;
        }
        // And what it calls as it does it: by its brain alone, one asleep, spent or frozen with fear keeping silent.
        const int previous_call = agent.last_call;  // what it said last, should it be watched and say it again
        const std::array<int, MAX_SOUNDS - 1> previous_sounds = agent.last_sounds;
        agent.call = Silent;
        agent.last_call = -1;
        agent.intent = -1;
        agent.sounds = agent.last_sounds = {-1, -1};
        agent.call2 = agent.last_call2 = -1;
        agent.sounds2 = agent.last_sounds2 = {-1, -1};
        if (!idle[index]) {  // what its brain made of what it chose, to judge the turn against
            agent.chosen_value = respect_at[index] >= 0 ? unamplified[static_cast<std::size_t>(respect_at[index])][choice] : values[index][choice];  // its brain's own, unswayed
            agent.chosen_turn = turn_;
            agent.call_heeded = plans[index].situation.heard_from;
        }
        agent.call_kind = 0;
        // Naming: how far what it senses of the outside is from what it foresaw last turn; its itch builds by its greatest surprise.
        std::array<double, OUTSIDE_SEEN> surprise{};
        double most = 0.0;
        int startled = -1;  // the thing that most surprised it, kept for the probe alone
        if (NAMING > 0 && !idle[index] && agent.has_foresaw) {
            double sum = 0.0;
            for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) {
                const double sensed = plans[index].senses[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(thing)])];
                const double off = std::clamp(std::abs(sensed - agent.foresaw[static_cast<std::size_t>(thing)]), 0.0, 1.0);
                surprise[static_cast<std::size_t>(thing)] = off;
                sum += off;
                if (off > most) { most = off; startled = thing; }
            }
            agent.outside_surprise = sum / OUTSIDE_SEEN;
        }
        if (POINTING > 0 && !idle[index] && situation.pointed >= 0 && situation.pointed < OUTSIDE_SEEN) {  // a finger read: how surprised by that thing as it heard
            const auto thing = static_cast<std::size_t>(situation.pointed);
            agent.pointed_by = situation.pointed_from;
            agent.pointed_thing = situation.pointed;
            agent.pointed_turn = turn_;
            agent.pointed_off = agent.has_foresaw
                ? std::clamp(std::abs(plans[index].senses[static_cast<std::size_t>(OUTSIDE_SENSES[thing])] - agent.foresaw[thing]), 0.0, 1.0)
                : -1.0;
        }
        // Attention: hearing a call, or seeing one point, whether to attend to that one, by its brain's odds.
        agent.attend_choice = -1;
        // Priority: hearing one it regards, it turns to that caller, the more surely the more sociable.
        if (POINTING > 0 && !idle[index] && situation.attend_to >= 0 && ATTEND_REGARD > 0 &&
            agent.attend_choice < 0) {
            const Bitzkey* regard_caller = find_agent(situation.attend_to);
            if (regard_caller && regard_caller->alive() && regard_caller != &agent) {
                const double regard = std::clamp(regard_for(agent, *regard_caller), 0.0, 1.0);
                if (regard > 0 &&
                    whim(agent.identifier ^ 0x52454741, turn_) < ATTEND_REGARD * regard * agent.feeling(Sociability)) {
                    agent.attend_choice = AttendForced;
                    agent.attending = situation.attend_to;
                    agent.attend_turn = turn_;
                }
            }
        }
        // One it knows calls or points: it turns to that one, unbidden, the more surely the more sociable it is.
        if (POINTING > 0 && !idle[index] && situation.attend_to >= 0 && situation.attend_known && KNOWN_ATTEND > 0 &&
            whim(agent.identifier ^ 0x4B4E4F57, turn_) < KNOWN_ATTEND * agent.feeling(Sociability)) {
            agent.attend_choice = AttendForced;
            agent.attending = situation.attend_to;
            agent.attend_turn = turn_;
        } else if (POINTING > 0 && !idle[index] && situation.attend_to >= 0) {
            const std::array<int, ATTEND_OPTIONS> outputs{ATTEND + AttendYes, ATTEND + AttendNo};
            double roll = whim(agent.identifier ^ 0x41545445, turn_);
            int picked = outputs[0];
            Values leaning = values[index];  // the curious lean to attend, the incurious to ignore
            const double curious = ATTEND_CURIOSITY * 2 * (agent.feeling(Curiosity) - 0.5);
            leaning[ATTEND + AttendYes] += curious;
            leaning[ATTEND + AttendNo] -= curious;
            for (const auto& [output, chance] : choice_odds(leaning, outputs, CALL_TEMPERATURE)) {
                roll -= chance;
                picked = output;
                if (roll < 0) break;
            }
            agent.attend_choice = picked - ATTEND;
            if (agent.attend_choice == AttendYes) {
                agent.attending = situation.attend_to;
                agent.attend_turn = turn_;
            }
        }
        if (!idle[index]) {  // what it foresees now, to be surprised by next turn
            for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) agent.foresaw[static_cast<std::size_t>(thing)] = values[index][OUTSIDE + thing];
            agent.has_foresaw = true;
        } else {
            agent.has_foresaw = false;
        }
        const bool itchy = NAMING > 0 && !idle[index] && may_itch(agent, situation) && most > 0;
        if (!idle[index]) agent.itch = std::min(1.0, NAMING_KEEP * agent.itch + (itchy ? most : 0.0));
        agent.named = -1;
        agent.startled = startled;
        if (!idle[index] && !situation.frozen) {
            // With cues, pain and panic cry out, and by its intellect it voices its cue by instinct or chooses its call.
            int forced = -1;
            agent.wish_voice = 0;  // for the probe
            // Watched, it says it again, sounds and point alike, till none watches, one is less surprised by the thing,
            // or it flees; pain and panic still cry out first.
            const bool repeating = WATCHED_REPEAT > 0 && situation.watched && agent.call_turn == turn_ - 1 &&
                                   previous_call >= FirstCall && choice != Flee &&
                                   !(agent.understood_count > 0 && agent.understood_sum > 0);
            bool repeated = false;
            bool cried_out = false;  // crying out in fear or pain: a scream (see VOLUME)
            if (CUES && (situation.panic || agent.struck_turn >= turn_ - 1)) {
                forced = agent.own_cry();
                agent.call_kind = 1;
                cried_out = true;
            } else if (choice == Address && situation.retry_to && agent.word_call >= FirstCall) {  // its word again, as it said it
                forced = agent.word_call;
                agent.sounds = agent.word_sounds;
            } else if (choice == Learn && situation.learn_by) {  // the word it heard, said back as it was said
                forced = situation.learn_call;
                agent.sounds = situation.learn_sounds;
            } else if (repeating) {
                forced = previous_call;
                agent.sounds = previous_sounds;
                repeated = true;
            } else if (CUES && whim(agent.identifier ^ 0x5A17, turn_) >= agent.intelligence()) {
                forced = whim(~agent.identifier ^ 0x5A17, turn_) < CUE_URGE ? agent.cue(choice) : static_cast<int>(Silent);
                agent.call_kind = 2;
            } else if (CUES) {
                agent.call_kind = 3;
            }
            if (forced >= 0) {
                agent.call = forced;
                agent.wish_voice = 3;
            } else {
                std::vector<int> outputs;
                for (const int call : plans[index].calls) {  // addressing one, it says something: one of the five sounds
                    if (choice != Address || call >= FirstCall) outputs.push_back(call_output(call));
                }
                if (outputs.empty()) outputs.push_back(call_output(Silent));
                Values tilted;
                const Values* weighed = &values[index];
                if (CUES) {  // the cue of what it does favoured, the more for the sociable
                    tilted = values[index];
                    tilted[static_cast<std::size_t>(call_output(agent.cue(choice)))] += CUE_FAVOUR + CUE_SOCIABILITY * (agent.feeling(Sociability) - 0.5);
                    weighed = &tilted;
                }
                if (itchy) {  // the itch to tell lifts every sound alike over silence
                    if (weighed != &tilted) tilted = values[index];
                    const double lift = NAMING * agent.itch * agent.intelligence() * (0.5 + agent.feeling(Sociability));
                    for (int call = FirstCall; call < CALL_OPTIONS; ++call) tilted[static_cast<std::size_t>(call_output(call))] += lift;
                    weighed = &tilted;
                }
                double call_roll = call_rolls[index];
                auto odds = choice_odds(*weighed, outputs, CALL_TEMPERATURE);
                if (ECHO > 0 && startled >= 0 && agent.echo_of[static_cast<std::size_t>(startled)][0] > 0)
                    echo_odds(odds, call_output(FirstCall + agent.echo_of[static_cast<std::size_t>(startled)][0] - 1),
                              call_output(FirstCall), call_output(CALL_OPTIONS - 1));
                for (const auto& [output, chance] : odds) {
                    call_roll -= chance;
                    agent.call = output - ACTION_COUNT;
                    if (call_roll < 0) break;
                }
                // Silent by its brain's choice, the young may babble anyway: the call its brain liked best but silence.
                if (agent.call == Silent && whim(agent.identifier ^ 0x42414242, turn_) < babble_urge(agent)) {
                    int best = -1;
                    for (const int output : outputs) {
                        if (output == call_output(Silent)) continue;
                        if (best < 0 || (*weighed)[static_cast<std::size_t>(output)] > (*weighed)[static_cast<std::size_t>(best)]) best = output;
                    }
                    if (best >= 0) {
                        agent.call = best - ACTION_COUNT;
                        situation.babbled = true;
                    }
                }
                // By instinct (see INSTINCT_INTELLECT): moved, it calls, the sound its brain likes best.
                if (agent.call == Silent && instinct_wish(agent, situation.panic) >= 0) {
                    int best = -1;
                    for (const int output : outputs) {
                        if (output == call_output(Silent)) continue;
                        if (best < 0 || (*weighed)[static_cast<std::size_t>(output)] > (*weighed)[static_cast<std::size_t>(best)]) best = output;
                    }
                    if (best >= 0) {
                        agent.call = best - ACTION_COUNT;
                        agent.wish_voice = 2;
                    }
                }
            }
            // Its word for what it wishes (see WISH_WORDS): calling, it may say that, as sure as it is of it.
            bool word_said = false;
            if (WISH_WORDS > 0 && WISH_SPEAK > 0 && INTENT > 0 && forced < 0 && agent.call >= FirstCall) {
                const int wish = choose_wish(agent, values[index], situation.panic);
                const int key = wish >= 0 ? agent.wish_word[static_cast<std::size_t>(wish)] : -1;
                // Its word only when the moment fits (see WISH_FIT): what it does, or is, answers the wish.
                const auto fits = [&]() {
                    const bool moving = choice >= GoNorth && choice <= WalkWest;
                    const bool giving = choice == Give || choice == Offer;
                    switch (wish) {
                        case WishFlee: return choice == Flee;
                        case WishRest: return choice == Rest;
                        case WishEat: return choice == Eat || choice == Forage || choice == Browse || choice == Uproot || choice == Scavenge ||
                                             choice == Feast || choice == EatPile || choice == EatCarried || choice == EatSeed || choice == EatMarrow;
                        case WishFight: return choice == Hunt || choice == Attack || choice == Defend || choice == Shoot;
                        case WishAttackThat: return choice == Hunt || choice == Attack || choice == Shoot;
                        case WishDefend: return choice == Defend || (agent.struck_turn >= 0 && agent.struck_turn >= turn_ - 1);
                        case WishBuild: return choice == Construct || choice == BuildRoad;
                        case WishBreed: return choice == Breed || agent.can_breed();
                        case WishFeed: return agent.hunger >= 50 || giving || choice == FeedYoung;
                        case WishTrade: return giving;
                        case WishNear: case WishAway: return moving;
                        default: return true;
                    }
                };
                const bool withheld = key >= 0 && WISH_FIT > 0 && !fits() && whim(agent.identifier ^ 0x46495457, turn_) < WISH_FIT;
                // Withheld, the word is thought though not said: kept as surely as if it had been (the user's choice).
                if (withheld) learn_wish_word(agent, wish, key, WISH_HABIT);
                if (key >= 0 && !withheld && whim(agent.identifier ^ 0x57574F52, turn_) <
                                    WISH_SPEAK * agent.wish_sure[static_cast<std::size_t>(wish)] * (0.5 + agent.feeling(Sociability))) {
                    const int sounds = key % WORD_KEYS;  // said in its own voice, whoever's word it was
                    agent.call = FirstCall + sounds / 36;
                    const int first = sounds / 6 % 6 - 1, second = sounds % 6 - 1;
                    agent.sounds = {first, first >= 0 ? second : -1};
                    word_said = true;
                    agent.wish_voice = 1;
                    agent.wish_said_turn = turn_;
                }
            }
            // A sound may run on: at each place after the first, it stops or adds one of the five, by its brain alone.
            for (int place = 1; forced < 0 && !word_said && agent.call >= FirstCall && place < std::min(CALL_LENGTH, MAX_SOUNDS); ++place) {
                std::array<int, SOUND_CHOICES> outputs{};
                for (int sound = -1; sound < CALL_COUNT; ++sound) outputs[static_cast<std::size_t>(sound + 1)] = sound_output(place, sound);
                double roll = whim(agent.identifier * MAX_SOUNDS + place, turn_);
                int picked = outputs[0];
                auto odds = choice_odds(values[index], outputs, CALL_TEMPERATURE);
                if (ECHO > 0 && startled >= 0 && agent.echo_of[static_cast<std::size_t>(startled)][static_cast<std::size_t>(place)] > 0)
                    echo_odds(odds, sound_output(place, agent.echo_of[static_cast<std::size_t>(startled)][static_cast<std::size_t>(place)] - 1),
                              sound_output(place, 0), sound_output(place, CALL_COUNT - 1));
                for (const auto& [output, chance] : odds) {
                    roll -= chance;
                    picked = output;
                    if (roll < 0) break;
                }
                const int sound = picked - sound_output(place, 0);
                if (sound < 0) break;  // it stopped
                agent.sounds[static_cast<std::size_t>(place - 1)] = sound;
            }
            // And it may go on to a second word (see CALL_WORDS), sound by sound, by its brain alone.
            for (int place = 0; CALL_WORDS > 1 && forced < 0 && !word_said && agent.call >= FirstCall && place < std::min(CALL_LENGTH, MAX_SOUNDS); ++place) {
                std::array<int, SOUND_CHOICES> outputs{};
                for (int sound = -1; sound < CALL_COUNT; ++sound) outputs[static_cast<std::size_t>(sound + 1)] = word2_output(place, sound);
                double roll = whim((agent.identifier ^ 0x57320000) + place, turn_);
                int picked = outputs[0];
                for (const auto& [output, chance] : choice_odds(values[index], outputs, CALL_TEMPERATURE)) {
                    roll -= chance;
                    picked = output;
                    if (roll < 0) break;
                }
                const int sound = picked - word2_output(place, 0);
                if (sound < 0) break;  // it stopped
                if (place == 0) agent.call2 = FirstCall + sound;
                else agent.sounds2[static_cast<std::size_t>(place - 1)] = sound;
            }
            // A deed-word said to it (see DEEDS_SIZE): choosing to speak, it says the word back as it does what it guesses.
            const bool echoed = forced < 0 && agent.call >= FirstCall && DEEDS_SIZE > 0 && situation.learn_by &&
                                situation.learn_thing == PointSelf && choice != Learn;
            if (echoed) {
                agent.call = situation.learn_call;
                agent.sounds = situation.learn_sounds;
                agent.call2 = -1;  // the word alone
                agent.sounds2 = {-1, -1};
                agent.echo_turn = turn_;
            }
            // Answering: saying back or guessing the word of one that spoke to it, else calling back to its kind's loudest caller.
            if ((echoed || (choice == Learn && situation.learn_by)) && situation.learn_by) situation.answers[1] = situation.learn_by->identifier;
            else if (agent.call >= FirstCall && situation.heard_from >= 0 && situation.heard_from != agent.identifier) situation.answers[1] = situation.heard_from;
            // How loud (see VOLUME): crying out, or moved by instinct afraid or struck, it screams; else its brain chooses.
            agent.volume = Shout;
            agent.volume_choice = -1;
            if (VOLUME > 0 && agent.call >= AlertCall) {
                const bool afraid_or_hurt = situation.panic || agent.struck_turn >= turn_ - 1;
                if (cried_out || (agent.wish_voice == 2 && afraid_or_hurt)) {
                    agent.volume = Scream;
                } else {
                    const std::array<int, VOLUME_CHOICES> outputs{VOLUME_OUTPUT + Whisper, VOLUME_OUTPUT + Speak, VOLUME_OUTPUT + Shout};
                    double roll = whim(agent.identifier ^ 0x564F4C55, turn_);
                    int picked = outputs[VOLUME_CHOICES - 1];
                    for (const auto& [output, chance] : choice_odds(values[index], outputs, CALL_TEMPERATURE)) {
                        roll -= chance;
                        picked = output;
                        if (roll < 0) break;
                    }
                    agent.volume_choice = picked - VOLUME_OUTPUT;
                    agent.volume = agent.volume_choice;
                }
            }
            agent.last_call = agent.call;
            agent.last_sounds = agent.sounds;
            agent.last_call2 = agent.call2;
            agent.last_sounds2 = agent.sounds2;
            agent.call_turn = turn_;
            if (agent.call >= FirstCall) agent.voiced_turn = turn_;
            {  // how much it would now rather keep quiet than make its best sound (see PARENT_HUSH)
                double best_sound = values[index][call_output(FirstCall)];
                for (int c = FirstCall + 1; c < CALL_OPTIONS; ++c) best_sound = std::max(best_sound, values[index][call_output(c)]);
                agent.quiet_wish = values[index][call_output(Silent)] - best_sound;
            }
            if (INTENT > 0 && agent.call >= FirstCall) {
                agent.intent = 0;
                const bool ready = agent.can_breed();
                agent.intent = choose_wish(agent, values[index], situation.panic);
                if (PROMISE_TURNS > 0 && own_to_do(agent.intent)) {  // a word given (see PROMISE_TURNS)
                    agent.promise_wish = agent.intent;
                    agent.promise_turn = turn_;
                    agent.promise_state = 0;
                }
                if (agent.intent == WishBreed && !ready && UNREADY_BREED_CALL > 0) agent.reward -= UNREADY_BREED_CALL;  // see UNREADY_BREED_CALL
            }
            if (POINTING > 0 && agent.call >= FirstCall) {  // and what it points at, by its brain's odds, as it picks a sound
                // Or one animal in its sight (see NAMES_SIZE): the one it is learning a name for, else one it has a name for.
                const bool learning_one = choice == Learn && situation.learn_by && situation.learn_thing == PointOne;
                const int one = NAMES_SIZE > 0 ? one_to_point_at(agent, learning_one ? situation.learn_one : -1) : -1;
                std::vector<int> outputs;
                for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) outputs.push_back(POINT + thing);
                if (one >= 0) outputs.push_back(POINT_ONE);
                if (DEEDS_SIZE > 0) outputs.push_back(POINT_SELF);  // or itself, and what it does
                int target = one;
                double roll = whim(agent.identifier ^ 0x504F494E, turn_);
                int picked = outputs[0];
                if (echoed) {
                    picked = POINT_SELF;  // its guess is what it does
                } else if (choice == Learn && situation.learn_by && situation.learn_thing >= 0 &&
                    whim(agent.identifier ^ 0x494E5349, turn_) < LEARN_INSIGHT * agent.mind[Intellect] / TRAIT_MAX) {
                    picked = point_output(situation.learn_thing);  // it sees what the speaker meant, the more surely the cleverer
                    if (learning_one) target = situation.learn_one;
                } else if (repeated && agent.point >= 0 && agent.point_turn == turn_ - 1) {
                    picked = point_output(agent.point);  // the same thing again
                    target = agent.point_one;
                } else if (choice == Address && situation.retry_to && agent.word_point >= 0) {
                    picked = point_output(agent.word_point);  // what it pointed at as it first said the word
                    target = agent.word_one;
                } else {
                    for (const auto& [output, chance] : choice_odds(values[index], outputs, CALL_TEMPERATURE)) {
                        roll -= chance;
                        picked = output;
                        if (roll < 0) break;
                    }
                }
                // Pointing at itself as it addresses another, its word means what it did the turn before, not the addressing.
                const auto self_deed = [](const Bitzkey& self, int now) { return now == Address ? self.last_choice : now; };
                agent.prior_point = agent.point;
                agent.prior_point_one = agent.point_one;
                agent.prior_point_turn = agent.point_turn;
                agent.point = picked == POINT_ONE ? (target >= 0 ? PointOne : -1) : picked == POINT_SELF ? PointSelf : picked - POINT;
                agent.point_one = agent.point == PointOne ? target : agent.point == PointSelf ? self_deed(agent, choice) : -1;
                agent.point_turn = turn_;
                // A thing it has a word for: it says that word, the more surely the more sociable (see LEXICON_SPEAK);
                // not when it cries out, says back another's word, or says its own again.
                const bool cried = CUES && (situation.panic || agent.struck_turn >= turn_ - 1);
                if (LEXICON_SIZE > 0 && LEXICON_SPEAK > 0 && !cried && !repeated && choice != Learn && !(choice == Address && situation.retry_to)) {
                    const bool pairing = WISH_THING > 0 && MESSAGE_UNITS > 0 && agent.wish_said_turn == turn_;  // see WISH_THING
                    for (LexiconWord& word : agent.lexicon) {
                        if (word.thing != agent.point) continue;
                        if (pairing) {  // after its wish word, not in its stead
                            if (whim(agent.identifier ^ 0x50414952, turn_) < WISH_THING * agent.feeling(Sociability)) {
                                agent.pair_turn = turn_;
                                agent.pair_call = word.call;
                                agent.pair_sounds = word.sounds;
                                agent.pair_thing = word.thing;
                                ++word.uses;
                                ++wish_word_tally_[static_cast<std::size_t>(agent.species)].pairs_said;
                            }
                            break;
                        }
                        if (whim(agent.identifier ^ 0x4C455853, turn_) < LEXICON_SPEAK * agent.feeling(Sociability)) {
                            agent.call = agent.last_call = word.call;
                            agent.sounds = agent.last_sounds = word.sounds;
                            agent.voiced_turn = turn_;
                            agent.lexicon_spoke_turn = turn_;
                            ++word.uses;
                        }
                        break;
                    }
                }
                // One it has a name for: it says that name, as it says a word.
                // A deed it has a word for, pointing at itself: it says that word.
                if (DEEDS_SIZE > 0 && LEXICON_SPEAK > 0 && agent.point == PointSelf && !cried && !repeated && choice != Learn && !echoed &&
                    !(choice == Address && situation.retry_to)) {
                    for (LexiconWord& word : agent.deeds) {
                        if (word.thing != agent.point_one) continue;
                        if (whim(agent.identifier ^ 0x44454544, turn_) < LEXICON_SPEAK * agent.feeling(Sociability)) {
                            agent.call = agent.last_call = word.call;
                            agent.sounds = agent.last_sounds = word.sounds;
                            agent.voiced_turn = turn_;
                            agent.deed_spoke_turn = turn_;
                            ++word.uses;
                        }
                        break;
                    }
                }
                // An idea on its mind, pointing at itself and saying no deed-word: its concept-word for it (see CONCEPTS_SIZE).
                if (CONCEPTS_SIZE > 0 && LEXICON_SPEAK > 0 && agent.point == PointSelf && agent.deed_spoke_turn != turn_ && !cried && !repeated &&
                    choice != Learn && !echoed && !(choice == Address && situation.retry_to) && !agent.concepts.empty()) {
                    const int topic = concept_on_mind(agent);
                    for (LexiconWord& word : agent.concepts) {
                        if (word.thing != topic) continue;
                        if (whim(agent.identifier ^ 0x434F4E43, turn_) < LEXICON_SPEAK * agent.feeling(Sociability)) {
                            agent.call = agent.last_call = word.call;
                            agent.sounds = agent.last_sounds = word.sounds;
                            agent.voiced_turn = turn_;
                            agent.concept_spoke_turn = turn_;
                            ++word.uses;
                        }
                        break;
                    }
                }
                if (NAMES_SIZE > 0 && LEXICON_SPEAK > 0 && agent.point == PointOne && !cried && !repeated && choice != Learn &&
                    !(choice == Address && situation.retry_to)) {
                    for (LexiconWord& name : agent.names) {
                        if (name.thing != agent.point_one) continue;
                        if (whim(agent.identifier ^ 0x4E414D45, turn_) < LEXICON_SPEAK * agent.feeling(Sociability)) {
                            agent.call = agent.last_call = name.call;
                            agent.sounds = agent.last_sounds = name.sounds;
                            agent.voiced_turn = turn_;
                            agent.name_spoke_turn = turn_;
                            ++name.uses;
                        }
                        break;
                    }
                }
            }
            if (choice == Address && agent.call >= FirstCall && agent.point_turn == turn_) {  // a word said to one, with its point
                const bool again = situation.retry_to && agent.call == agent.word_call;
                agent.word_tries = again ? agent.word_tries + 1 : 0;
                agent.word_turn = turn_;
                agent.word_call = agent.call;
                agent.word_sounds = agent.sounds;
                agent.word_point = agent.point;
                agent.word_one = agent.point_one;
            }
            if ((choice == Learn || echoed) && situation.learn_by && agent.call == situation.learn_call) {  // and whether it guessed right
                agent.learn_turn = turn_;
                agent.learn_from = situation.learn_by->identifier;
                agent.learn_correct = agent.point_turn == turn_ && agent.point == situation.learn_thing &&
                                      (agent.point < OUTSIDE_SEEN || agent.point_one == situation.learn_one);
                agent.learn_gain = 0.0;
                agent.learn_call = agent.call;
                agent.learn_thing = situation.learn_thing;
                agent.learn_one = situation.learn_one;
                agent.learn_sounds = agent.sounds;
            }
            // Its urgency, carried in its call's tag: the strongest of what stirs it, surprise, a threat in sight (the
            // more for the fearful), hunger and pain.
            const double threat = plans[index].senses[static_cast<std::size_t>(SenseThreatCloseness)] * (0.5 + agent.fearfulness()) / 1.5;
            const double pain = 1 - std::max(0.0, agent.health) / agent.max_health;
            agent.call_urgency = std::clamp(std::max({most, threat, std::min(100.0, agent.hunger) / 100, pain}), 0.0, 1.0);
            if (itchy && forced < 0 && agent.call >= FirstCall) {  // it told, surprised
                agent.named = startled;
                agent.named_turn = turn_;
                agent.surprised = surprise;
            }
        }
        if (ECHO > 0 && startled >= 0 && situation.loudest_sounds[0] >= 0) {  // echo: the call heard, kept against what surprised it
            for (std::size_t place = 0; place < MAX_SOUNDS; ++place)
                agent.echo_of[static_cast<std::size_t>(startled)][place] = static_cast<std::int8_t>(situation.loudest_sounds[place] + 1);
        }
        keep_habit(agent, plans[index].senses);  // how its call kept to its habits, and the call remembered
        // What its memory now holds, written as it chose, unless its brain wasn't asked (asleep or spent, it keeps what
        // it held); and the senses it chose by before, while each choice since wrote its memory, to learn back in time.
        if (agent.has_last_senses && agent.last_wrote && MEMORY_STEPS > 0) {
            agent.past.insert(agent.past.begin(), agent.last_senses);
            if (agent.past.size() > static_cast<std::size_t>(MEMORY_STEPS)) agent.past.resize(static_cast<std::size_t>(MEMORY_STEPS));
        } else {
            agent.past.clear();
        }
        agent.last_wrote = !idle[index];
        if (!idle[index]) agent.held = memory_after(values[index], agent.held);
        agent.expects = agent.expects_other = false;
        for (const auto& [option, sight] : imagined[index]) {
            if (option != choice) {  // the best-valued other it pictured, for the probe (see SelfTally)
                if (!agent.expects_other) agent.expected_other = sight;
                agent.expects_other = true;
                continue;
            }
            agent.expects = true;
            agent.expected = sight;
        }
        if (agent.expects) {  // and what it foresaw with nothing pictured, as its brain valued all
            for (int thing = 0; thing < FORESEEN; ++thing) agent.expected_plain[thing] = values[index][FORESIGHT + thing];
        }
        // The self-model (see SELF_FORESIGHT): what its brain foresees of itself as it chooses, and of the one it knows
        // nearest; and where it turns its focus, by its brain's odds as its actions are, and its schema of that focus.
        agent.own_guess = agent.other_target = -1;
        if (!idle[index]) {
            const auto guessed = [&](int first) {
                int guess = 0;
                for (int bit = 0; bit < IMAGINED_BITS; ++bit) guess |= (values[index][first + bit] > 0 ? 1 : 0) << bit;
                return guess;
            };
            agent.unsure = std::clamp(values[index][UNSURE_OUTPUT], 0.0, 1.0);
            if (SELF_FORESIGHT > 0) agent.own_guess = guessed(OWN_CHOICE);
            if (OTHER_FORESIGHT > 0 && situation.known_one >= 0) {
                agent.other_target = situation.known_one;
                agent.other_guess = guessed(OTHER_CHOICE);
            }
            agent.gazer = situation.gazer, agent.gazer_focus = situation.gazer_focus, agent.gazed_at = situation.gazed_at;
            agent.reflected = situation.reflected;
            agent.gazer_turn = situation.gazer >= 0 ? turn_ : -1;
            if (OTHER_FOCUS_FORESIGHT > 0 && situation.gazer >= 0) {  // the focus it foresees that one turn to this turn
                for (int kind = 0; kind < FOCUS_KINDS; ++kind) agent.other_focus[static_cast<std::size_t>(kind)] = values[index][OTHER_FOCUS + kind];
                agent.other_focus_turn = turn_;
            }
            if (FOCUS_DIM > 0) {
                std::array<int, FOCUS_KINDS> outputs{};
                for (int kind = 0; kind < FOCUS_KINDS; ++kind) outputs[static_cast<std::size_t>(kind)] = FOCUS + kind;
                const bool held = agent.focus_turn >= 0 && agent.focus >= 0;  // held across turns its brain was idle (asleep), so tiring builds past a day
                // Tired of each kind, it values turning to it less: each kind's value falls FOCUS_BOREDOM * FOCUS_TIRE_STEP
                // for each unit of its tiredness of it, by restlessness, before the odds, without limit (see FOCUS_BOREDOM).
                Values focus_values{};
                const double tire = FOCUS_BOREDOM * FOCUS_TIRE_STEP * (1.5 - agent.feeling(Patience));
                for (int kind = 0; kind < FOCUS_KINDS; ++kind) {
                    const auto at = static_cast<std::size_t>(FOCUS + kind);
                    agent.focus_valued[static_cast<std::size_t>(kind)] = values[index][at];
                    focus_values[at] = values[index][at] - tire * agent.focus_tired[static_cast<std::size_t>(kind)];
                }
                const auto odds = choice_odds(focus_values, outputs);
                double total = 0;
                for (const auto& [output, chance] : odds) total += chance;
                double roll = whim(agent.identifier ^ 0x464F4355, turn_) * total;
                int picked = outputs.back();
                for (const auto& [output, chance] : odds) {
                    roll -= chance;
                    picked = output;
                    if (roll < 0) break;
                }
                // Capture (see CAPTURE_RATE): the unsensed pulls build; past the threshold the strongest takes its focus,
                // unless it chose to hold it, at a cost.
                agent.hold_choice = -1;
                if (CAPTURE_RATE > 0) {
                    const std::array<int, HOLD_OPTIONS> holds{HOLD + HoldOn, HOLD + HoldLet};
                    const auto hold_odds = choice_odds(values[index], holds);
                    double hold_total = 0;
                    for (const auto& [output, chance] : hold_odds) hold_total += chance;
                    double hold_roll = whim(agent.identifier ^ 0x484F4C44, turn_) * hold_total;
                    int hold = holds.back();
                    for (const auto& [output, chance] : hold_odds) {
                        hold_roll -= chance;
                        hold = output;
                        if (hold_roll < 0) break;
                    }
                    agent.hold_choice = hold - HOLD, agent.hold_turn = turn_;
                    if (agent.hold_choice == HoldOn) agent.hunger += HOLD_COST * agent.burn;
                    const double rate = std::clamp(CAPTURE_RATE * (1.5 - agent.feeling(Patience)), 0.0, 1.0);
                    std::array<double, FOCUS_KINDS> near{};
                    for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) {
                        double& most = near[static_cast<std::size_t>(FOCUS_OF[static_cast<std::size_t>(thing)])];
                        most = std::max(most, plans[index].senses[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(thing)])]);
                    }
                    int strongest = -1;
                    for (int kind = 0; kind < FOCUS_KINDS; ++kind) {
                        double& pull = agent.focus_pull[static_cast<std::size_t>(kind)];
                        if (held && kind == agent.focus) { pull = 0; continue; }
                        const double noise = CAPTURE_NOISE * (2 * whim(agent.identifier ^ (0x50554C00u + static_cast<unsigned>(kind)), turn_) - 1);
                        pull += rate * (2 * near[static_cast<std::size_t>(kind)] + noise - pull);
                        if (pull > CAPTURE_THRESHOLD && (strongest < 0 || pull > agent.focus_pull[static_cast<std::size_t>(strongest)])) strongest = kind;
                    }
                    if (strongest >= 0 && strongest != picked - FOCUS) {  // counted the turn after, in turn (see CaptureTally)
                        if (agent.hold_choice == HoldOn) agent.resisted_turn = turn_;
                        else {
                            picked = FOCUS + strongest;
                            agent.captured_turn = turn_;
                            agent.focus_pull[static_cast<std::size_t>(strongest)] = 0;
                        }
                    }
                }
                agent.gauge_prev_kind = agent.gauge_kind, agent.gauge_prev_held = agent.gauge_held, agent.gauge_prev_turn = agent.gauge_turn;
                agent.gauge_kind = held ? agent.focus : -1, agent.gauge_held = agent.focus_held, agent.gauge_turn = turn_;  // see GaugeTally
                agent.focus_held = held && picked - FOCUS == agent.focus ? agent.focus_held + 1 : 1;
                const double recovery = std::clamp(FOCUS_RECOVERY, 0.0, 1.0);
                for (int kind = 0; kind < FOCUS_KINDS; ++kind) {  // the kind turned to tires; the rest rest (see FOCUS_RECOVERY)
                    double& tired = agent.focus_tired[static_cast<std::size_t>(kind)];
                    tired = kind == picked - FOCUS ? tired + 1 : tired * (1 - recovery);
                }
                agent.prior_focus = agent.focus;
                agent.focus = picked - FOCUS;
                agent.focus_turn = turn_;
                agent.forecast = agent.schema, agent.forecast_turn = agent.schema_turn;  // see SCHEMA_FORECAST
                for (int kind = 0; kind < FOCUS_KINDS; ++kind) agent.schema[static_cast<std::size_t>(kind)] = std::clamp(values[index][SCHEMA + kind], 0.0, 1.0);
                agent.schema_turn = turn_;
            }
        }
        if (SCHEMA_FORECAST > 0) agent.forecast_senses = agent.last_senses, agent.forecast_senses_turn = agent.has_last_senses ? agent.last_senses_turn : -1;
        agent.has_last_senses = true;
        agent.last_senses = plans[index].senses;
        agent.last_senses_turn = turn_;
        agent.prior_choice = agent.last_choice;
        agent.last_choice = choice;
        agent.last_forced = options.size() == 1;
        agent.last_panicked = situation.panic;
        agent.last_wellbeing = wellbeing(agent);
        agent.last_comfort = comforts[index];
        agent.reward = -BOREDOM_UNEASE * agent.boredom;
        agent.joy_mark = agent.reward;  // its joys from here on are known by what it rises above this (see DESIRE)
        agent.liked = 0.0;
        agent.call_pleasure = 0.0;
        agent.assailant.reset();  // the chance to strike back, or need to flee, passes with this choice
        agent.panicked = false;
        agent.alarm.reset();
        agent.herd_assailant.reset();
        agent.kill_alert.reset();
        choices[index] = choice;
    });
    for (std::size_t index = 0; index < agents.size(); ++index) {  // its surprise and how unsure it foresaw it would be, against what it then did
        const Bitzkey& agent = *agents[index];
        if (idle[index] || agent.last_forced) continue;
        const Situation& situation = plans[index].situation;
        const std::vector<int>& options = plans[index].options;
        const bool attending = situation.attend_to >= 0 && agent.attend_choice >= 0;
        const bool learning = std::find(options.begin(), options.end(), Learn) != options.end();
        double spread = 0.0;
        int offered = 0;
        for (const int option : options) {  // its odds among what it might do, as it chose
            if (option < 0 || option >= ACTION_COUNT) continue;
            ++offered;
            const double chance = agent.odds[static_cast<std::size_t>(option)];
            if (chance > 0) spread -= chance * std::log(chance);
        }
        {  // how unsure it foresaw it would be (see UnsureTally)
            UnsureTally& unsure = unsure_tally_[static_cast<std::size_t>(agent.species)];
            const bool calm = agent.surprised_turn == turn_ && agent.surprised_u < 0.5;
            for (auto* acts : {&unsure.acts, calm ? &unsure.calm : nullptr}) {
                if (!acts) continue;
                (*acts)[0].add(agent.unsure, choices[index] == Rest);
                if (attending) (*acts)[1].add(agent.unsure, agent.attend_choice != AttendNo);
                if (learning) (*acts)[2].add(agent.unsure, choices[index] == Learn);
                if (offered > 1) (*acts)[3].add(agent.unsure, spread / std::log(static_cast<double>(offered)));
                (*acts)[4].add(agent.unsure, choices[index] == Flee);
            }
            auto& mind = self_by_mind_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
            mind.unsure_rested.add(agent.unsure, choices[index] == Rest), mind.unsure_fled.add(agent.unsure, choices[index] == Flee);
            if (calm) mind.calm_rested.add(agent.unsure, choices[index] == Rest), mind.calm_fled.add(agent.unsure, choices[index] == Flee);
        }
        if (agent.surprised_turn != turn_) continue;
        SelfTally& tally = self_tally_[static_cast<std::size_t>(agent.species)];
        const double surprise = agent.surprise;
        tally.surprise_acts[0].add(surprise, choices[index] == Rest);
        if (attending) tally.surprise_acts[1].add(surprise, agent.attend_choice != AttendNo);
        if (learning) tally.surprise_acts[2].add(surprise, choices[index] == Learn);
        if (offered > 1) tally.surprise_acts[3].add(surprise, spread / std::log(static_cast<double>(offered)));
    }
    insights_.record_all(agents.size(), [&](std::size_t index) -> std::optional<Insights::Choice> {
        const Situation& situation = plans[index].situation;
        if (situation.panic || situation.frozen) return std::nullopt;  // no choice of its own
        return Insights::Choice{agents[index]->species, agents[index]->profile(), plans[index].options, choices[index]};
    });
    for (std::size_t index = 0; NAMING > 0 && index < agents.size(); ++index) {  // a caller relieved: one who heard it is then less surprised
        Bitzkey& hearer = *agents[index];
        if (idle[index]) continue;
        if (hearer.told_by >= 0 && hearer.told_turn == turn_ - 1) {  // its foresight made as it heard, judged now
            Bitzkey* caller = find_agent(hearer.told_by);
            if (caller && caller->alive() && hearer.outside_surprise < hearer.told_surprise) caller->relieved = true;
        }
        hearer.told_by = told[index] ? told[index]->identifier : -1;
        hearer.told_turn = turn_;
        hearer.told_surprise = hearer.outside_surprise;
    }
    if (MESSAGE_UNITS > 0) {  // each caller's message, unit by unit (see MESSAGE_UNITS)
        clock = std::chrono::steady_clock::now();
        std::vector<Senses> chose_by(agents.size());
        for (std::size_t index = 0; index < agents.size(); ++index) chose_by[index] = plans[index].senses;
        speak_units(agents, choices, chose_by);
        timings.think += lap(clock);
    }
    if (gpu_) {  // the brains of all about to breed, and their mates', back from the GPUs at once
        std::vector<Bitzkey*> breeding;
        for (std::size_t index = 0; index < agents.size(); ++index) {
            if (choices[index] == Breed && plans[index].situation.mate) {
                breeding.push_back(agents[index]);
                breeding.push_back(plans[index].situation.mate);
            }
        }
        sync(breeding);
    }
    timings.choose += lap(clock);
    batching_deeds_ = true;  // the deeds seen in acting, taken in together once all have acted
    const bool tiled = act_in_tiles(agents, choices, plans);
    if (tiled) timings.act += lap(clock);  // as long as the turn waited for them
    for (std::size_t index = 0; !tiled && index < agents.size(); ++index) {  // each in turn, in the world as those before it left it
        if (!agents[index]->alive()) continue;
        act(*agents[index], choices[index], plans[index].situation);
        const double took = lap(clock);
        timings.actions[static_cast<std::size_t>(choices[index])] += took;
        timings.taken[static_cast<std::size_t>(choices[index])] += 1;
        timings.act += took;
    }
    settle_fights();  // after every turn, however it was acted
    settle_help();
    settle_promises();
    witness_deeds();
    const double witnessing = lap(clock);
    timings.witnessing += witnessing;
    timings.act += witnessing;
    conceive();  // before any parent learns again, which would copy the brain the young are made from
    const double conceiving = lap(clock);
    timings.conceiving += conceiving;
    timings.actions[Breed] += conceiving;
    timings.act += conceiving;
    learn_witnessed();
    const double witnessed_learning = lap(clock);
    teach_all();
    const double teaching = lap(clock);
    timings.witnessed_learning += witnessed_learning;
    timings.teaching += teaching;
    timings.witnessed += witnessed_learning + teaching;
    timings.act += witnessed_learning + teaching;
    std::vector<Sensed>().swap(plans);  // the turn's working memory, let go here so its cost is seen
    decltype(imagined)().swap(imagined);
    timings.cleanup += lap(clock);
}

thread_local Simulation::ActingTile* Simulation::acting_ = nullptr;
thread_local std::deque<Senses>* Simulation::queue_senses_ = nullptr;
thread_local std::vector<gpu::BrainEngine::Lesson>* Simulation::queue_lessons_ = nullptr;

bool Simulation::act_in_tiles(const std::vector<Bitzkey*>& agents, const std::vector<int>& choices, std::vector<Sensed>& plans) {
    // An animal acting touches, and looks at, nothing further than `reach` from its tile: as far as it goes, and a little
    // more for a blow and those beside it.
    if (agents.empty()) return false;
    int fastest = 0;
    for (const Bitzkey* agent : agents) fastest = std::max(fastest, agent->pace());
    const int stride = fastest + HUNT_STEPS;
    // What those about to court or breed go by from further than a tile reaches, counted now, on every core.
    std::vector<std::size_t> suitors;
    for (std::size_t index = 0; index < agents.size(); ++index) {
        if (choices[index] == Breed || choices[index] == Court) suitors.push_back(index);
    }
    std::for_each(std::execution::par, suitors.begin(), suitors.end(), [&](std::size_t index) {
        Bitzkey& agent = *agents[index];
        int crowd = 0;
        for (const Bitzkey* other : around(agent, agent.sight)) crowd += other->species != Species::Plant && same_kind(agent, *other);
        agent.crowd_seen = crowd;
        agent.food_seen = food_supply(agent);
    });
    return in_tiles(agents, stride + 3, stride, [&](std::size_t index) {
        if (!agents[index]->alive()) return;
        ActingTile* const tile = acting_;
        act(*agents[index], choices[index], plans[index].situation);
        const double took = lap(tile->clock);
        tile->took[static_cast<std::size_t>(choices[index])] += took;
        tile->taken[static_cast<std::size_t>(choices[index])] += 1;
    });
}

bool Simulation::in_tiles(const std::vector<Bitzkey*>& agents, int reach, int stride, const std::function<void(std::size_t)>& each) {
    // The map parted into tiles, coloured as a chessboard of four colours, the tiles of a colour at work all at once, a
    // colour at a time. None touches, or looks at, anything further than `reach` from its tile, and a tile is wider
    // than twice that, so no two tiles at work at once touch the same squares or animals. Within a tile, its animals
    // take their turns in the turn's order, by the tile's own stream of chance, drawn from the world's in the tiles'
    // order. Whatever reaches further (what is seen, heard or shot from afar, alarms, a far caller answered, deaths'
    // records, conceptions, the lists the whole world shares) is noted and done when all are through, in the tiles'
    // order; and one too far to look at is taken as it stood when the tiles began (see in_reach). So a world unfolds
    // the same on one core as on many.
    if (agents.empty()) return false;
    auto timer = std::chrono::steady_clock::now();
    std::array<double, 3>& spent = timings.tiles[stride > 0 ? 1 : 0];
    const int side = std::max(2 * reach + 1, 12);
    int columns = width_ / side;
    columns -= columns % 2;  // even, so the colours alternate round the east-west wrap
    const int rows = height_ / side;
    if (columns < 2 || rows < 1) return false;
    const int tile_width = width_ / columns, tile_height = height_ / rows;
    std::vector<ActingTile> tiles(static_cast<std::size_t>(columns * rows));
    for (int column = 0; column < columns; ++column) {
        for (int row = 0; row < rows; ++row) {
            ActingTile& tile = tiles[static_cast<std::size_t>(column * rows + row)];
            tile.seed = random_.getrandbits(64);
            tile.left = column * tile_width;
            tile.top = row * tile_height;
            tile.wide = column == columns - 1 ? width_ - tile.left : tile_width;
            tile.tall = row == rows - 1 ? height_ - tile.top : tile_height;
            tile.reach = reach;
            tile.stride = stride;
            tile.world_wide = width_;
        }
    }
    std::for_each(std::execution::par, agents_.begin(), agents_.end(), [](const std::unique_ptr<Bitzkey>& agent) {
        agent->was_x = agent->x;  // where each stands as the tiles begin, the dead and the plants too
        agent->was_y = agent->y;
        agent->was_alive = agent->alive();
    });
    for (std::size_t index = 0; index < agents.size(); ++index) {
        const Bitzkey& agent = *agents[index];
        const int column = std::min(columns - 1, py_mod(agent.x, width_) / tile_width);
        const int row = std::min(rows - 1, std::max(0, agent.y) / tile_height);
        tiles[static_cast<std::size_t>(column * rows + row)].members.push_back(index);
    }
    spent[0] += lap(timer);
    const auto run = [&](ActingTile* tile) {
        acting_ = tile;
        queue_senses_ = &tile->lesson_senses;
        queue_lessons_ = &tile->lessons;
        tile->clock = std::chrono::steady_clock::now();
        for (const std::size_t index : tile->members) {
            tile->actor = agents[index];
            tile->answering = -1;
            each(index);
        }
        tile->actor = nullptr;
        acting_ = nullptr;
        queue_senses_ = nullptr;
        queue_lessons_ = nullptr;
    };
    for (int colour = 0; colour < 4; ++colour) {
        std::vector<ActingTile*> now;
        for (int column = colour % 2; column < columns; column += 2) {
            for (int row = colour / 2; row < rows; row += 2) {
                ActingTile& tile = tiles[static_cast<std::size_t>(column * rows + row)];
                if (!tile.members.empty()) now.push_back(&tile);
            }
        }
        if (tiles_one_by_one) {
            std::for_each(now.begin(), now.end(), run);
        } else {
#ifdef BITZKEY_TILE_THREADS  // a thread to a tile, which a thread sanitizer can follow where it can't the pool's
            std::vector<std::thread> threads;
            for (ActingTile* tile : now) threads.emplace_back(run, tile);
            for (std::thread& thread : threads) thread.join();
#else
            std::for_each(std::execution::par, now.begin(), now.end(), run);
#endif
        }
    }
    spent[1] += lap(timer);
    // What reached beyond the tiles, in the tiles' order.
    for (ActingTile& tile : tiles) {
        for (const ActingTile::DeathNote& death : tile.deaths) record_death(*death.agent, death.cause, death.killer, death.killer_species, death.activity);
        kill_count_ = kill_count_ + static_cast<std::size_t>(tile.kills) - static_cast<std::size_t>(tile.kills_gone);
        carrion_count_ -= static_cast<std::size_t>(tile.carrion_gone);
        for (auto& brain : tile.dead_brains) dead_brains_.push_back(std::move(brain));
        for (Conception& young : tile.conceptions) conceptions_.push_back(std::move(young));
        for (std::size_t action = 0; action < tile.took.size(); ++action) {
            timings.actions[action] += tile.took[action];
            timings.taken[action] += tile.taken[action];
        }
        if (tile.fire_lit) any_fires_ = true;
        if (gpu_) {
            for (const gpu::BrainEngine::Handle handle : tile.detached) gpu_->detach(handle);
        }
        if (!tile.lessons.empty()) {  // the senses stay where the lessons point, in the deque moved whole
            lessons_.insert(lessons_.end(), tile.lessons.begin(), tile.lessons.end());
            tile_lesson_senses_.push_back(std::move(tile.lesson_senses));
        }
    }
    for (ActingTile& tile : tiles) {
        for (const NotedFirst& first : tile.firsts) note_first(first.event, first.species, first.who, first.craft);
    }
    for (ActingTile& tile : tiles) {
        for (ActingTile::Later& far : tile.later) {
            if (far.answer < 0) {
                far.deed();
                continue;
            }
            ActingTile::Answer& answer = tile.answers[static_cast<std::size_t>(far.answer)];
            const double mine = answer.listener->reward, theirs = answer.caller->reward;
            far.deed();
            answer.mine += answer.listener->reward - mine;
            answer.theirs += answer.caller->reward - theirs;
        }
        for (const ActingTile::Answer& answer : tile.answers) {
            if (answer.listener->alive() && answer.caller->alive()) answered(*answer.listener, *answer.caller, answer.mine, answer.theirs);
        }
    }
    {  // each one's witnesses found on every core (none moves, lives or dies while they are), then taken in order
        std::vector<std::pair<const Bitzkey*, double>> shown;
        for (ActingTile& tile : tiles) shown.insert(shown.end(), tile.witnessed.begin(), tile.witnessed.end());
        std::vector<std::vector<std::pair<Bitzkey*, double>>> seen(shown.size());
        std::vector<std::size_t> each_shown(shown.size());
        std::iota(each_shown.begin(), each_shown.end(), std::size_t{0});
        std::for_each(std::execution::par, each_shown.begin(), each_shown.end(), [&](std::size_t index) { seen[index] = witnesses_of(*shown[index].first); });
        for (std::size_t index = 0; index < shown.size(); ++index) witnessed_by(*shown[index].first, shown[index].second, seen[index]);
    }
    for (ActingTile& tile : tiles) {
        seeds_.insert(seeds_.end(), tile.sown.begin(), tile.sown.end());
    }
    for (ActingTile& tile : tiles) {
        for (const auto& [agent, about] : tile.alerts) alert(*agent, *about);
    }
    for (ActingTile& tile : tiles) {
        for (const auto& [doer, deed, target, kind, craft, culture] : tile.deeds_seen) {
            if (batching_deeds_) seen_deeds_.push_back({doer, deed, target, kind, craft, culture});
            else deed_seen(*doer, deed, target, kind, craft, culture);
        }
    }
    for (ActingTile& tile : tiles) fights_.insert(fights_.end(), tile.fights_begun.begin(), tile.fights_begun.end());
    for (ActingTile& tile : tiles) {
        for (const auto& [parent, young] : tile.feeding) feed_young(*parent, young);
    }
    for (ActingTile& tile : tiles) {
        teachings_.insert(teachings_.end(), tile.teaching.begin(), tile.teaching.end());
    }
    spent[2] += lap(timer);
    return true;
}

void Simulation::breach(int x, int y) const {
    const long long count = ++claim_breaches;
    if (count > 20) return;
    const ActingTile* tile = acting_;
    std::fprintf(stderr, "claim breach %lld: square %d,%d by animal %d at %d,%d (action %s), tile %d,%d %dx%d reach %d\n", count, x, y,
                 tile->actor ? tile->actor->identifier : -1, tile->actor ? tile->actor->x : -1, tile->actor ? tile->actor->y : -1,
                 tile->actor ? std::string(tile->actor->last_action).c_str() : "", tile->left, tile->top, tile->wide, tile->tall, tile->reach);
}

std::uint64_t Simulation::digest() const {
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](std::uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    const auto real = [&](double value) {
        std::uint64_t bits;
        std::memcpy(&bits, &value, sizeof bits);
        mix(bits);
    };
    for (const auto& agent : agents_) {
        mix(static_cast<std::uint64_t>(agent->identifier));
        mix(static_cast<std::uint64_t>(agent->x) << 32 | static_cast<std::uint32_t>(agent->y));
        real(agent->health);
        real(agent->hunger);
        real(agent->stamina);
        real(agent->reward);
        mix(static_cast<std::uint64_t>(agent->age));
        mix(static_cast<std::uint64_t>(agent->carried_meat + 3 * agent->carried_fruit + 7 * agent->carried_stone + 11 * agent->carried_bone + 13 * agent->carried_wood));
        mix(static_cast<std::uint64_t>(agent->crafts));
        mix(agent->known.size());
        for (const double trait : agent->mind) real(trait);
    }
    for (const int tufts : grass_) mix(static_cast<std::uint64_t>(tufts));
    for (const auto& piles : piles_) {
        for (const int pile : piles) mix(static_cast<std::uint64_t>(pile));
    }
    mix(wagons_.size());
    mix(fights_.size());
    return hash;
}

void Simulation::learn_from_parent(Bitzkey& child, double target, double call_target, double rate) {
    if (CHILD_CALL_LEARNING <= 0 || !child.infant() || child.heard_turn != turn_ || child.heard_from < 0 ||
        (child.heard_from != child.mother && child.heard_from != child.father)) {
        return;
    }
    const Bitzkey* parent = find_agent(child.heard_from);
    if (!parent || !parent->alive() || !parent->has_last_senses) return;
    const double share = rate * CHILD_CALL_LEARNING;
    const auto lesson = [&](const Senses& senses, int output, double value) {
        if (gpu_) queue_lesson(child, senses, output, value, share, false, 0.0);
        else child.own_brain().learn(senses, output, value, share);
    };
    if (parent->last_call >= FirstCall) {
        const double copied = copied_call_target(child, *parent, call_target);
        for (const int output : utterance_outputs(*parent)) {
            if (output >= 0) lesson(COPY_OWN_SENSES ? child.last_senses : parent->last_senses, output, copied);
        }
    }
    lesson(child.last_senses, parent->last_choice, target);
}

void Simulation::hushed_by_parent(Bitzkey& child, double rate) {
    // A young one that called with a parent in sight is taught, of that call, how much its parent would now rather keep
    // quiet than call: only a parent that has itself come to prefer quiet hushes.
    if (PARENT_HUSH <= 0 || CHILD_CALL_LEARNING <= 0 || !child.infant() || child.last_call < FirstCall) return;
    const Bitzkey* hushing = nullptr;
    for (const int id : {child.mother, child.father}) {
        const Bitzkey* parent = id >= 0 ? find_agent(id) : nullptr;
        if (!parent || !parent->alive() || parent->quiet_wish <= 0) continue;
        if (distance(parent->x, parent->y, child.x, child.y) > sight_now(*parent) || !in_view(*parent, child.x, child.y)) continue;  // it must see its young call
        if (!hushing || parent->quiet_wish > hushing->quiet_wish) hushing = parent;
    }
    if (!hushing) return;
    const double value = limited_value(-PARENT_HUSH * hushing->quiet_wish);
    const double share = rate * CHILD_CALL_LEARNING;
    for (const int output : utterance_outputs(child)) {
        if (output < 0) continue;
        if (gpu_) queue_lesson(child, child.last_senses, output, value, share, false, 0.0);
        else child.own_brain().learn(child.last_senses, output, value, share);
    }
}

void Simulation::read_body_language(Bitzkey& listener, double target, double call_target, double rate) {
    if (BODY_LANGUAGE <= 0 || listener.heard_turn != turn_ || listener.heard_from < 0) return;
    if (CHILD_CALL_LEARNING > 0 && listener.infant() && (listener.heard_from == listener.mother || listener.heard_from == listener.father)) {
        return;  // its parent's call, learnt as a child learns it
    }
    const Bitzkey* caller = find_agent(listener.heard_from);
    if (!caller || !caller->alive() || !caller->has_last_senses || caller->last_call < FirstCall) return;
    if (distance(caller->x, caller->y, listener.x, listener.y) > sight_now(listener) || !in_view(listener, caller->x, caller->y)) return;  // heard, but not seen
    if (whim(~listener.identifier, turn_) >= BODY_LANGUAGE * listener.mind[Intellect]) return;  // seen, but not read
    const auto lesson = [&](const Senses& senses, int output, double value) {
        if (gpu_) queue_lesson(listener, senses, output, value, rate, false, 0.0);
        else listener.own_brain().learn(senses, output, value, rate);
    };
    const Senses senses = COPY_OWN_SENSES ? listener.last_senses : caller->last_senses;
    const double copied = copied_call_target(listener, *caller, call_target);
    for (const int output : utterance_outputs(*caller)) {  // its whole call, sound by sound
        if (output >= 0) lesson(senses, output, copied);
    }
    lesson(listener.last_senses, caller->last_choice, target);  // what the caller then did
    const int pointed = caller->pointed_at(turn_ - 1);
    if (pointed >= 0 && pointed < OUTSIDE_SEEN) {  // what the caller pointed at as it called: one of the outside things
        const int point_output = POINT + pointed;
        for (const int output : utterance_outputs(*caller)) {
            if (output >= 0) lesson(senses, point_output, copied);
        }
    }
}

void Simulation::copy_cue(Bitzkey& listener) {
    if (!CUES || CUE_COPY <= 0 || listener.heard_turn != turn_ || listener.heard_from < 0) return;
    const Bitzkey* caller = find_agent(listener.heard_from);
    if (!caller || !caller->alive() || !caller->has_last_senses || caller->last_call < FirstCall || caller->species != listener.species) return;
    if (caller->call_kind == 1) return;  // a cry tells of pain, not of what it did
    if (distance(caller->x, caller->y, listener.x, listener.y) > sight_now(listener) || !in_view(listener, caller->x, caller->y)) return;  // heard, but not seen
    if (whim(listener.identifier ^ 0xC0B1, turn_) >= CUE_COPY) return;
    listener.cues[static_cast<std::size_t>(caller->last_choice)] = static_cast<std::int8_t>(caller->last_call);
}

void Simulation::learn_witnessed() {
    if (gpu_) {
        for (const Witnessed& seen : witnessed_) {
            if (seen.observer->brain && seen.rate > 0) queue_lesson(*seen.observer, seen.senses, seen.choice, seen.outcome, seen.rate, false, 0.0);
        }
    } else {  // each observer its lessons in their order, on its own brain alone, so all at once on every core
        std::vector<std::size_t> order(witnessed_.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return witnessed_[a].observer < witnessed_[b].observer; });
        std::vector<std::pair<std::size_t, std::size_t>> runs;  // each observer's lessons, [from, to) in `order`
        for (std::size_t from = 0, to = 0; from < order.size(); from = to) {
            while (to < order.size() && witnessed_[order[to]].observer == witnessed_[order[from]].observer) ++to;
            runs.emplace_back(from, to);
        }
        std::for_each(std::execution::par, runs.begin(), runs.end(), [&](const std::pair<std::size_t, std::size_t>& run) {
            for (std::size_t at = run.first; at < run.second; ++at) {
                const Witnessed& seen = witnessed_[order[at]];
                if (!seen.observer->brain || seen.rate <= 0) continue;  // not since dead
                seen.observer->own_brain().learn(seen.senses, seen.choice, seen.outcome, seen.rate);
            }
        });
    }
    witnessed_.clear();
    learn_queued();
}

void Simulation::survey(Bitzkey& agent) {
    if (agent.species != Species::Plant) {
        agent.plenty = food_about(agent);
        agent.plenty_known = agent.plenty_known < 0 ? agent.plenty : agent.plenty_known + (agent.plenty - agent.plenty_known) / DAY_LENGTH;
    }
    if (agent.species == Species::Predator || agent.species == Species::Omnivore) {
        std::tie(agent.rivalry, agent.own_rivalry) = territory(agent);
        std::tie(agent.hunts_grazers, agent.hunts_omnivores) = prey_switching(agent);
        if (agent.species == Species::Omnivore) agent.hunts_predators = other_food(agent) <= OMNIVORE_PREDATOR_FOOD;
    }
}

void Simulation::MatingTally::add(const Bitzkey& one) {
    wished_matings += one.wished_matings;
    wished_comings += one.wished_comings;
    for (std::size_t k = 0; k < 2; ++k) {
        tries[k] += one.breed_tries[k];
        bred[k] += one.breed_bred[k];
        wishes[k] += one.breed_wishes[k];
        for (std::size_t s = 0; s < 5; ++s) sounds[k][s] += one.calls_by_readiness[k][s];
    }
}

Simulation::Sensed Simulation::sense(Bitzkey& agent, bool surveyed) {
    if (!surveyed) survey(agent);
    Sensed sensed;
    Situation& s = sensed.situation;
    const std::vector<Bitzkey*> neighbors = nearby(agent, 1);
    // An envious one wants the best-provided mate too.
    const auto appeal = [&](const Bitzkey& other) { return other.mind[Dominance] + TRAIT_MAX * envy_of(agent) * possessions(other); };
    for (Bitzkey* other : around(agent, MATE_REACH)) {  // close enough to breed with: the most dominant, the first found on a tie
        const bool ready = BLIND_BREEDING > 0 ? !other->infant() && !other->feeble : other->can_breed();  // blind: any willing adult
        if (other->species == agent.species && ready && compatible(agent, *other) && (!s.mate || appeal(*other) > appeal(*s.mate))) {
            s.mate = other;
        }
    }
    if (s.mate) s.nurseries = free_cells_near(agent);  // room for young matters only with a mate
    std::vector<Bitzkey*> prey, threats;
    for (Bitzkey* other : neighbors) {
        if (preys_on(agent, *other)) prey.push_back(other);
    }
    for (Bitzkey* other : neighbors) {
        if (preys_on(*other, agent)) threats.push_back(other);
    }
    double best = 0.0;
    for (Bitzkey* other : prey) {
        const double frailty = damage(agent, *other) / other->health;
        if (!s.prey || frailty > best) {
            s.prey = other;
            best = frailty;
        }
    }
    for (Bitzkey* other : threats) {
        const double danger = damage(*other, agent);
        if (!s.threat || danger > best) {
            s.threat = other;
            best = danger;
        }
    }
    s.threats = static_cast<int>(threats.size());
    for (const Bitzkey* other : around(agent, 2)) {
        s.kin += other->species == agent.species;
        s.others += other->species != agent.species && other->species != Species::Plant;
    }
    const int sight = sight_now(agent);
    const bool grazes = agent.species != Species::Predator;
    s.grass_here = grazes && grass_at(agent.x, agent.y) > 0;
    if (grazes) s.grass = nearest_grass(agent, sight);
    if (agent.species != Species::Grazer) s.carrion = nearest_carrion(agent, sight);  // grazers don't scavenge
    if (agent.species == Species::Omnivore || agent.species == Species::Predator) s.kill = nearest_kill(agent, sight);
    if (any_piles_) {
        s.meat_pile = nearest_pile(agent, sight, MeatPile);
        s.fruit_pile = nearest_pile(agent, sight, FruitPile);
        if (!s.meat_pile) s.meat_pile = told_pile(agent, MeatPile);  // or one it was shown, unseen (see TOLD_MEMORY)
        if (!s.fruit_pile) s.fruit_pile = told_pile(agent, FruitPile);
        // cooked food in sight first, then raw, then cooked food smelt beyond sight
        const int reach = std::min(MAX_SIGHT, std::max(sight, static_cast<int>(py_round(sight * SMELL_REACH))));
        const auto cooked_meat = nearest_pile(agent, reach, CookedMeatPile), cooked_fruit = nearest_pile(agent, reach, CookedFruitPile);
        const auto seen = [&](const std::optional<Cell>& cell) { return cell && distance(cell->x, cell->y, agent.x, agent.y) <= sight; };
        s.eat_meat = seen(cooked_meat) ? cooked_meat : s.meat_pile ? s.meat_pile : cooked_meat;
        s.eat_fruit = seen(cooked_fruit) ? cooked_fruit : s.fruit_pile ? s.fruit_pile : cooked_fruit;
        s.stone_pile = nearest_pile(agent, sight, StonePile);
        s.bone_pile = nearest_pile(agent, sight, BonePile);
        s.wood_pile = nearest_pile(agent, sight, WoodPile);
        if (!s.stone_pile) s.stone_pile = told_pile(agent, StonePile);
        if (!s.bone_pile) s.bone_pile = told_pile(agent, BonePile);
        if (!s.wood_pile) s.wood_pile = told_pile(agent, WoodPile);
        const bool room = agent.load() < agent.capacity();  // a tool beside those it has, if it has room to carry it
        for (const PileKind kind : {BoneAxePile, ClubPile, StoneAxePile, BoneArmourPile, WoodArmourPile}) {
            const bool wields = kind <= StoneAxePile;
            if (wields ? agent.has_tool(BoneAxe + (kind - BoneAxePile)) || !room : agent.armour != NoArmour) continue;
            if (const auto pile = nearest_pile(agent, sight, kind)) {
                s.gear_pile = pile;
                s.gear_kind = kind;
                break;
            }
        }
        if (!s.gear_pile && !agent.bow) {  // a bow, carried apart from all else
            if (const auto pile = nearest_pile(agent, sight, BowPile)) {
                s.gear_pile = pile;
                s.gear_kind = BowPile;
            }
        }
    }
    if (any_fires_) {
        const Side side = tie_side(agent);
        for (const Offset& offset : SEEN_WITHIN[static_cast<std::size_t>(sight)]) {
            const int x = agent.x + side.x * offset.dx, y = agent.y + side.y * offset.dy;
            if (fire_at(x, y) > turn_ && in_view(agent, x, y)) {
                s.fire = Cell{x, y};
                break;
            }
        }
    }
    const int prey_sight = sight + (agent.species == Species::Predator ? PREDATOR_SIGHT : 0);
    const Seen seen = look_around(agent, sight, prey_sight);
    s.quarry = seen.quarry;
    if (HUNTERS_HEAR && !s.quarry && (agent.species == Species::Predator || agent.species == Species::Omnivore)) {
        // Prey it heard call last turn, out of sight: the nearest, the first met on a tie (see HUNTERS_HEAR).
        int nearest = std::numeric_limits<int>::max();
        for (Bitzkey* other : around(agent, MAX_CALL_REACH)) {
            if (DEAF || other->call < FirstCall || other->call_turn != turn_ - 1 || other->spoke_alone() || !other->alive() || !preys_on(agent, *other)) continue;
            const int away = distance(other->x, other->y, agent.x, agent.y);
            if (away <= call_reach(*other) && (away < nearest || (away == nearest && other->identifier < s.quarry->identifier))) {
                nearest = away;
                s.quarry = other;
            }
        }
    }
    s.hunter = seen.hunter;
    s.suitor = BLIND_BREEDING > 0 ? nullptr : seen.suitor;  // blind: none is seen to be ready
    const double call_range = agent.species == Species::Predator  ? MATING_CALL_RANGE
                              : agent.species == Species::Omnivore ? OMNIVORE_MATING_CALL_RANGE
                                                                   : 0.0;
    if (BLIND_BREEDING <= 0 && !s.suitor && call_range > 0 && agent.can_breed()) {  // the mating call reaches further
        for (Bitzkey* other : around(agent, static_cast<int>(std::min(call_range, MAX_MATING_CALL_RANGE) * sight), false)) {  // heard, so through terrain
            if (compatible(agent, *other) && other->can_breed()) {
                s.suitor = other;
                break;
            }
        }
    }
    if (s.suitor && !s.suitor->leader && leaders_ > 0 && agent.can_breed()) {  // a leader in sight is courted first
        for (Bitzkey* other : around(agent, sight)) {
            if (other != &agent && other->leader && other->alive() && other->can_breed() && compatible(agent, *other)) {
                s.suitor = other;
                break;
            }
        }
    }
    if (s.suitor) s.suitor_at = Cell{s.suitor->x, s.suitor->y};
    s.flora = seen.flora;
    if (agent.bow_uses > 0) {  // what it might shoot at: the prey it would hunt, else the nearest foe; and a plant to practise on
        if (s.quarry && distance(s.quarry->x, s.quarry->y, agent.x, agent.y) <= sight) s.shoot_at = s.quarry;
        int foe_away = sight + 1, plant_away = sight + 1;
        for (Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive()) continue;
            const int away = distance(other->x, other->y, agent.x, agent.y);
            if (away > sight) continue;
            if (other->species == Species::Plant) {
                if (away < plant_away) {
                    plant_away = away;
                    s.practise_on = other;
                }
            } else if (!s.quarry && away < foe_away && is_foe(agent, *other)) {
                foe_away = away;
                s.shoot_at = other;
            }
        }
    }
    for (Bitzkey* other : neighbors) {
        if (agent.assailant && other->identifier == *agent.assailant) {
            s.assailant = other;
            break;
        }
    }
    Bitzkey* herd_assailant = nullptr;
    for (Bitzkey* other : neighbors) {
        if (agent.herd_assailant && other->identifier == *agent.herd_assailant) {
            herd_assailant = other;
            break;
        }
    }
    s.defend_target = s.assailant ? s.assailant : herd_assailant;
    if (!s.defend_target && (agent.assailant || agent.herd_assailant)) {  // struck from afar, as by an archer: one in sight to answer
        for (Bitzkey* other : around(agent, sight)) {
            if (other->alive() && ((agent.assailant && other->identifier == *agent.assailant) ||
                                   (agent.herd_assailant && other->identifier == *agent.herd_assailant))) {
                s.defend_target = other;
                break;
            }
        }
    }
    const HerdView view = herd(agent);
    const double here = in_bounds(agent.x, agent.y) ? temperature(agent.y) : Medium;
    const double discomfort = agent.climate_steps(here);
    // The nearest row it would feel at home in, however far, and the same only if within sight.
    const std::optional<Cell> home = discomfort > 0 ? comfort_row(agent, height_) : std::nullopt;
    const std::optional<Cell> comfort = home && std::abs(home->y - agent.y) <= sight ? home : std::nullopt;
    const double home_distance = discomfort <= 0 ? 0.0 : home ? std::min(1.0, std::abs(home->y - agent.y) / (0.5 * height_)) : 1.0;
    Bitzkey* const seen_hunter = s.hunter;  // what it sees itself, to alert its herd to
    bool alarmed = false;
    if (agent.alarm) {
        for (Bitzkey* other : around(agent, ALARM_REACH)) {
            if (other->identifier == *agent.alarm) {
                alarmed = true;
                if (!s.hunter) s.hunter = other;  // the herd's alarm: flight from whatever struck a herd-mate, or it was alerted to
                break;
            }
        }
    }
    Bitzkey* const seen_kill = s.kill;
    Bitzkey* alerted_kill = nullptr;
    if (agent.kill_alert && in_bounds(agent.kill_alert->x, agent.kill_alert->y)) {  // a pack-mate's alert
        for (Bitzkey* corpse : kills_[static_cast<std::size_t>(agent.kill_alert->y) * width_ + agent.kill_alert->x]) {
            if (feeds_on(agent, *corpse) && !spares(agent, *corpse)) {
                alerted_kill = corpse;
                break;
            }
        }
        if (!s.kill) s.kill = alerted_kill;  // a fresh kill it may not see itself
    }

    std::array<bool, ACTION_COUNT> available{};
    available[GoEast] = available[GoWest] = available[WalkEast] = available[WalkWest] = true;
    available[Rest] = !agent.aloft_at_sea();  // a flyer can't rest over the sea
    available[Eat] = s.grass_here;
    available[Forage] = s.grass.has_value();
    available[Browse] = s.flora != nullptr;
    available[Scavenge] = s.carrion != nullptr;
    available[Feast] = s.kill != nullptr;
    // A pack keeps to its temperature as a herd does: a predator courts and hunts only toward a row no further from
    // its home temperature than where it stands.
    const bool pack = agent.species == Species::Predator;
    const auto homeward = [&](int y) { return agent.climate_steps(temperature(y)) <= discomfort; };
    available[Court] = s.suitor && may_breed(agent, *s.suitor) && (!pack || homeward(s.suitor->y));  // courting only a partner it could then breed with
    available[Breed] = s.mate && !s.nurseries.empty() && (BLIND_BREEDING > 0 ? may_breed(agent, agent) : may_breed(agent, *s.mate));  // blind: its own readiness alone
    available[Hunt] = s.quarry != nullptr && (!pack || homeward(s.quarry->y));
    available[Attack] = s.prey != nullptr;
    // Only from a hunter close by, unless the herd raised the alarm.
    available[Flee] = s.hunter && (alarmed || distance(s.hunter->x, s.hunter->y, agent.x, agent.y) <=
                                                  flee_range(agent, view.close));
    available[Defend] = s.defend_target != nullptr &&  // a grazer only when strong enough, or with arrows to shoot
                        (agent.species != Species::Grazer || agent.trait(Strength) > GRAZER_DEFENCE_STRENGTH || agent.bow_uses > 0);
    // The more fearful it is, the closer it keeps to the herd's middle, but not where the middle is
    // further from its home temperature than here.
    const double spread = agent.infant() ? 1.0 : HERD_SPREAD * (1 - agent.fearfulness());  // an infant wants to be right among them
    available[Herd] = view.middle && distance(view.middle->x, view.middle->y, agent.x, agent.y) > spread && homeward(view.middle->y);
    if (agent.species == Species::Grazer && agent.hunger >= UPROOT_HUNGER) {
        for (Bitzkey* other : neighbors) {
            if (other->species == Species::Plant) {
                s.uprootable = other;
                break;
            }
        }
        // Starving, with food scarce: it may tear into a plant beside it.
        available[Uproot] = s.uprootable && food_supply(agent) < UPROOT_FOOD && !convinced(agent, Empathy);  // unless it would rather starve
        s.tears = available[Uproot];
    }
    // Food to carry off, with room for it; what it carries to put down; a pile with food in it for this gut.
    const bool room = agent.load() < agent.capacity();
    available[TakeMeat] = room && (s.kill || s.eat_meat);
    available[TakeFruit] = room && (s.flora || s.tears || s.eat_fruit);
    available[DropMeat] = agent.carried_meat + agent.cooked_meat > 0;
    available[DropFruit] = agent.carried_fruit + agent.cooked_fruit > 0;
    available[TakeStone] = room && s.stone_pile;
    available[TakeBone] = room && s.bone_pile;
    available[TakeWood] = room && s.wood_pile;
    available[DropStone] = agent.carried_stone > 0;
    available[DropBone] = agent.carried_bone > 0;
    available[DropWood] = agent.carried_wood > 0;
    s.dressable = s.kill ? s.kill : s.carrion;
    if (agent.species == Species::Grazer) s.dressable = nearest_carrion(agent, sight);  // it won't eat one, but may dress it
    available[Dress] = s.dressable != nullptr;
    const auto known = [&](int action) { return (agent.crafts >> (action - MakeBoneAxe) & 1) != 0; };
    // A tool beside those it has, one of each kind at most: what it holds in hand goes to its pack (see arrange).
    // From what it has at hand (see at_hand); a bow or wagon it cannot finish, worked on with a part it carries.
    available[MakeBoneAxe] = known(MakeBoneAxe) && !agent.has_tool(BoneAxe) && has_set(agent, MakeBoneAxe - MakeBoneAxe, neighbors);
    available[MakeClub] = known(MakeClub) && !agent.has_tool(Club) && has_set(agent, MakeClub - MakeBoneAxe, neighbors);
    available[MakeStoneAxe] = known(MakeStoneAxe) && !agent.has_tool(StoneAxe) && has_set(agent, MakeStoneAxe - MakeBoneAxe, neighbors);
    available[MakeBow] = known(MakeBow) && (can_finish(agent, MakeBow) || can_add(agent, MakeBow - MakeBoneAxe));
    available[Shoot] = s.shoot_at != nullptr;
    available[Practise] = s.practise_on != nullptr;
    const bool bare = !agent.armour;  // a bone axe or club in hand goes to its pack (see arrange)
    available[MakeBoneArmour] = known(MakeBoneArmour) && bare && has_set(agent, MakeBoneArmour - MakeBoneAxe, neighbors);
    available[MakeWoodArmour] = known(MakeWoodArmour) && bare && has_set(agent, MakeWoodArmour - MakeBoneAxe, neighbors);
    available[TakeGear] = s.gear_pile.has_value();
    const bool axe = agent.has_tool(BoneAxe) || agent.has_tool(StoneAxe);
    if (axe) {  // a plant beside it to fell, bare or bearing, else the bearing one it sees
        for (Bitzkey* other : neighbors) {
            if (other->species == Species::Plant && other->alive()) {
                s.timber = other;
                break;
            }
        }
        if (!s.timber) s.timber = s.flora;
    }
    // A farmed plant, on worked land, the kindest won't fell; a wild one is fair game.
    available[Cut] = s.timber && !(arable_at(s.timber->x, s.timber->y) && convinced(agent, Empathy));
    available[MakeWagon] = known(MakeWagon) && !sea(agent.x, agent.y) && (can_finish(agent, MakeWagon) || can_add(agent, MakeWagon - MakeBoneAxe));
    for (const auto [dx, dy] : {std::pair{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}}) {  // a wagon no one drags, within a step
        const int x = py_mod(agent.x + dx, width_), y = agent.y + dy;
        if (y < 0 || y >= height_) continue;
        if (const auto parked = parked_.find(cell_index(x, y)); parked != parked_.end()) {
            s.wagon_near = parked->second;
            break;
        }
    }
    available[Hitch] = agent.wagon < 0 && s.wagon_near >= 0;
    available[Unhitch] = agent.wagon >= 0;
    available[Dig] = agent.any_tool() && !sea(agent.x, agent.y);
    available[EatSeed] = agent.carried_seed > 0 && agent.browsing > 0;
    available[PlantSeed] = agent.carried_seed + agent.carried_fruit > 0 && arable_at(agent.x, agent.y);  // a seed, else a whole fruit
    available[DropWeapon] = agent.weapon != NoWeapon;
    available[DropArmour] = agent.armour != NoArmour;
    available[EatCarried] = (agent.carried_meat + agent.cooked_meat > 0 && MEAT_PORTION * agent.digestion > 0) || (agent.carried_fruit + agent.cooked_fruit > 0 && FRUIT_PORTION * agent.browsing > 0) ||
                            (agent.cooked_fruit > 0 && FRUIT_PORTION * fruit_share(agent, true) > 0);
    // fruit eaten from a pile: a predator only cooked (PREDATOR_COOKED_FRUIT)
    const bool fruit_edible = s.eat_fruit && FRUIT_PORTION * fruit_share(agent, pile_at(s.eat_fruit->x, s.eat_fruit->y, CookedFruitPile) > 0) > 0;
    available[EatPile] = (s.eat_meat && MEAT_PORTION * agent.digestion > 0) || fruit_edible;
    const bool beside_fire = s.fire && distance(s.fire->x, s.fire->y, agent.x, agent.y) <= 1;
    available[Construct] = agent.any_tool() && agent.carried_stone + agent.carried_wood > 0 && !shelter_at(agent.x, agent.y) && !sea(agent.x, agent.y);
    available[Skin] = axe && s.dressable && s.dressable->species != Species::Plant && !s.dressable->skinned &&
                      (hide_from(*s.dressable) > agent.hide || agent.load() < agent.capacity());  // to wear, or carry
    available[EatMarrow] = can_crush(agent) && agent.scavenger() > 0 && MEAT_PORTION * agent.digestion > 0;
    available[Fertilize] = can_crush(agent) && arable_at(agent.x, agent.y) && !fertilized_at(agent.x, agent.y);
    available[BuildRoad] = agent.has_tool(StoneAxe) && agent.carried_stone >= ROAD_STONES && !road_at(agent.x, agent.y) && !shelter_at(agent.x, agent.y) && !site_at(agent.x, agent.y) && !sea(agent.x, agent.y);
    available[LightFire] = (agent.carried_stone >= FIRE_STONES || (agent.has_tool(Club) && agent.carried_wood > 0)) && !sea(agent.x, agent.y);
    available[FeedFire] = beside_fire && agent.carried_wood > 0;
    available[Cook] = beside_fire && food_to_cook(agent, s) != HandFood::None;
    if (view.middle && agent.carried_meat + agent.carried_fruit + agent.cooked_meat + agent.cooked_fruit > 0) s.store = herd_store(agent, *view.middle, sight);
    available[StoreFood] = s.store.has_value();
    available[Cache] = CACHE_SPOIL > 0 && !sea(agent.x, agent.y) && agent.carried_meat + agent.carried_fruit > 0;  // see CACHE_SPOIL
    if (known(MakeBow)) {  // arrows: for its own bow, else a bow beside it, with a wood at hand
        const auto worn = [](const Bitzkey& archer) { return archer.bow && archer.bow_uses < BOW_USES; };  // empty, or not full
        if (worn(agent)) s.fletch_for = &agent;
        for (Bitzkey* other : neighbors) {
            if (s.fletch_for) break;
            if (other != &agent && other->alive() && other->species != Species::Plant && worn(*other) && !is_foe(agent, *other)) s.fletch_for = other;
        }
        available[CraftArrows] = s.fletch_for && at_hand(agent, -1, neighbors).wood > 0;
    }
    if (view.any && ALERTS) {  // with a herd to tell: a grazer of a hunter it sees, a hunter of a fresh kill it sees
        if (agent.species == Species::Grazer && seen_hunter) s.alert_to = seen_hunter;
        else if ((agent.species == Species::Omnivore || agent.species == Species::Predator) && seen_kill) s.alert_to = seen_kill;
    }
    sensed.calls = {Silent};
    if (s.alert_to) sensed.calls.push_back(AlertCall);
    for (int call = FirstCall; call < CALL_OPTIONS; ++call) sensed.calls.push_back(call);
    const double fed_at = remembered(agent, agent.food_memory);
    if (agent.food_memory) s.revisit = Cell{agent.food_memory->x, agent.food_memory->y};
    available[Revisit] = !MAP_BLIND && fed_at > 0 && !(s.revisit->x == agent.x && s.revisit->y == agent.y);  // back to where it last fed
    // Its own infants within its sight, which it may feed once one of them is hungry.
    if (agent.children) {
        for (Bitzkey* other : around(agent, sight)) {
            if ((other->mother == agent.identifier || other->father == agent.identifier) && other->infant()) s.young.push_back(other);
        }
    }
    available[FeedYoung] = !agent.infant() && std::any_of(s.young.begin(), s.young.end(), [](const Bitzkey* child) { return child->hunger >= FEED_HUNGER; });
    {  // the nearest foe in sight; possessions to claim from those beside it, or to give a friend beside it
        int nearest = sight + 1;
        for (Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive() || other->species == Species::Plant) continue;
            const int steps = distance(other->x, other->y, agent.x, agent.y);
            if (steps < nearest && is_foe(agent, *other)) nearest = steps;
        }
        if (nearest <= sight) s.foe_closeness = 1.0 - static_cast<double>(nearest - 1) / std::max(1, sight);
        s.cooking_smell = cooking_smell(agent, sight);
        const auto kind = static_cast<std::size_t>(agent.species);
        const bool taker = TAKE_LEVEL < 1 && take_drive(agent) > take_cut_[kind] && !fight_of(agent.identifier);
        const bool giver = GIVE_LEVEL < 1 && give_drive(agent) > give_cut_[kind];
        if (taker || giver) {
            for (Bitzkey* other : neighbors) {
                if (other == &agent || !other->alive() || other->species == Species::Plant || other->infant()) continue;
                if (taker && !s.claim_from && !fight_of(other->identifier)) {
                    if (const int claim = GEAR_SENSE == 1 ? best_possession(*other) : better_possession(agent, *other); claim >= 0) {
                        s.claim_from = other;
                        s.claim = claim;
                    }
                }
                if (giver && !s.gift_to && is_friend(agent, *other)) {
                    if (const int gift = better_possession(*other, agent); gift >= 0) {
                        s.gift_to = other;
                        s.gift = gift;
                    }
                }
            }
        }
    }
    available[Demand] = available[Steal] = s.claim_from != nullptr;
    if (s.claim_from && surveyed) count_gear(agent, *s.claim_from, -1);
    available[Give] = s.gift_to != nullptr;
    {  // an offer: the deal that seems to gain it most, giving what it seems to miss least, to one that would gain by it
        double best = 0.0;
        const double clouded = TRADE_MISJUDGE * (1.0 - agent.intelligence());  // as it sees each kind of good, always
        for (Bitzkey* other : neighbors) {
            if (other == &agent || !other->alive() || other->species == Species::Plant || other->infant() || is_foe(agent, *other)) continue;
            for (int wanted = 0; wanted < GOODS; ++wanted) {
                if (!holds(*other, wanted)) continue;
                const double gain = trade_gain(agent, *other, wanted) + clouded * trade_bias(agent.identifier, wanted);
                if (gain <= best) continue;
                int offered = -1;
                double least = 0.0;
                for (int good = 0; good < GOODS; ++good) {
                    if (good == wanted || !holds(agent, good) || trade_gain(*other, agent, good) <= 0) continue;
                    const double loss = good_worth(agent, agent, good) + clouded * trade_bias(agent.identifier, good);
                    if (offered < 0 || loss < least) {
                        offered = good;
                        least = loss;
                    }
                }
                if (offered < 0 || gain <= least) continue;
                best = gain;
                s.trade_with = other;
                s.wanted = wanted;
                s.offered = offered;
            }
        }
    }
    available[Offer] = s.trade_with != nullptr;
    if (GEAR_SENSE == 0 && envy_of(agent) > 0) {  // the best possessions it sees, beside its own (none sensed or felt in the raw gear test)
        const double mine = possessions(agent, agent);  // each weighed by its own desires
        for (Bitzkey* other : around(agent, sight)) {
            if (other != &agent && other->alive() && other->species != Species::Plant) s.envy = std::max(s.envy, possessions(*other, agent) - mine);
        }
    }
    {  // the oldest of its kind in sight, and, an elder itself, the students beside it
        int students = 0;
        const Bitzkey* oldest = nullptr;
        for (Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive() || !same_kind(agent, *other)) continue;
            if (!oldest || other->age > oldest->age) oldest = other;
            if (other->identifier == agent.taught_by) s.teacher_steps = distance(other->x, other->y, agent.x, agent.y);
            if (distance(other->x, other->y, agent.x, agent.y) <= 1 && willing_student(agent, *other)) {
                ++students;
                if (!s.student) s.student = other;
            }
            if (!s.pupil && distance(other->x, other->y, agent.x, agent.y) <= 1 && !is_foe(agent, *other)) {
                if (const int lesson = lesson_for(agent, *other, turn_); lesson >= 0) {
                    s.pupil = other;
                    s.lesson = lesson;
                }
            }
        }
        sensed.senses[SenseStudentNear] = std::min(3, students) / 3.0;
        if (oldest) {
            sensed.senses[SenseElderAge] = std::min(1.0, static_cast<double>(oldest->age) / YEAR_LENGTH);
            sensed.senses[SenseElderCloseness] = closeness(agent, cell_of(oldest), sight);
            sensed.senses[SenseElderEast] = std::clamp(static_cast<double>(oldest->x - agent.x) / sight, -1.0, 1.0);
            sensed.senses[SenseElderSouth] = std::clamp(static_cast<double>(oldest->y - agent.y) / sight, -1.0, 1.0);
        }
    }
    available[Teach] = s.student != nullptr;
    available[Tutor] = s.pupil != nullptr;
    {  // whom it would address: the nearest in sight it knows (an acquaintance, a parent or its young), else the nearest of its kind
        const Bitzkey* kind = nullptr;
        int known_away = sight + 1, kind_away = sight + 1;
        for (Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive() || !other->brain) continue;
            const int away = distance(other->x, other->y, agent.x, agent.y);
            if (away > sight) continue;
            if (away < known_away && recognises(agent, *other)) {
                known_away = away;
                s.addressee = other;
            } else if (away < kind_away && other->species == agent.species) {
                kind_away = away;
                kind = other;
            }
        }
        if (!s.addressee) s.addressee = const_cast<Bitzkey*>(kind);
        // Its word, said to one alone two turns ago and not since answered with a right guess: it may say it again.
        if (ADDRESS_RETRIES > 0 && agent.word_turn == turn_ - 2 && agent.address_turn == agent.word_turn && agent.address_to >= 0 &&
            agent.word_tries < ADDRESS_RETRIES) {
            Bitzkey* other = find_agent(agent.address_to);
            if (other && other->alive() && other != &agent && distance(other->x, other->y, agent.x, agent.y) <= sight &&
                !(other->learn_turn == turn_ - 1 && other->learn_from == agent.identifier && other->learn_correct)) {
                s.retry_to = other;
                s.addressee = other;
            }
        }
    }
    available[Address] = s.addressee != nullptr;
    available[Confide] = s.addressee != nullptr && agent.project_aim >= 0 && !agent.project_confided;  // see CONFIDE_SHARE
    if (agent.realm >= 0 && agent.humbled_until <= turn_ && !fight_of(agent.identifier)) {  // a leader of its own group in sight (see CHALLENGE_GLORY)
        int nearest = sight + 1;
        for (Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive() || !other->leader || other->realm != agent.realm || other->species != agent.species) continue;
            const int away = distance(other->x, other->y, agent.x, agent.y);
            if (away <= sight && away < nearest && !fight_of(other->identifier)) {
                nearest = away;
                s.challenge_to = other;
            }
        }
    }
    available[Challenge] = s.challenge_to != nullptr;
    available[GoNorth] = available[WalkNorth] = agent.y > 0;
    available[GoSouth] = available[WalkSouth] = agent.y < height_ - 1;
    for (int action = 0; action < ACTION_COUNT; ++action) {
        if (available[action]) sensed.options.push_back(action);
    }

    Senses& senses = sensed.senses;
    senses[SenseHunger] = std::min(1.0, agent.hunger / 100);
    senses[SenseHealth] = std::max(0.0, agent.health / agent.max_health);
    senses[SenseGrassHere] = s.grass_here;
    senses[SenseGrassSeen] = s.grass.has_value();
    senses[SenseGrassCloseness] = closeness(agent, s.grass, sight);
    senses[SenseMateNear] = s.mate != nullptr;
    senses[SenseMateCloseness] = closeness(agent, cell_of(s.suitor), sight);
    senses[SenseReadyToBreed] = agent.cooldown == 0 && agent.in_heat;  // rested, and in heat
    senses[SensePreyNear] = std::min<int>(4, static_cast<int>(prey.size())) / 4.0;
    senses[SenseFoeSheltered] = (s.prey && safe_inside(*s.prey)) || (s.defend_target && safe_inside(*s.defend_target));
    senses[SensePreyFrailty] = s.prey ? std::min(1.0, damage(agent, *s.prey) / s.prey->health) : 0.0;
    senses[SensePreyCloseness] = closeness(agent, cell_of(s.quarry), prey_sight);
    senses[SensePreyPregnant] = s.quarry && !s.quarry->womb.empty();
    senses[SenseThreatNear] = std::min<int>(4, static_cast<int>(threats.size())) / 4.0;
    senses[SenseThreatDanger] = s.threat ? std::min(1.0, damage(*s.threat, agent) / agent.health) : 0.0;
    senses[SenseThreatCloseness] = closeness(agent, cell_of(s.hunter), sight);
    senses[SenseKinNear] = std::min(3, s.kin) / 3.0;
    senses[SenseOthersNear] = std::min(3, s.others) / 3.0;
    senses[SenseCarrionCloseness] = closeness(agent, cell_of(s.carrion), sight);
    senses[SenseKillCloseness] = closeness(agent, cell_of(s.kill), sight);
    senses[SensePlantCloseness] = closeness(agent, cell_of(s.flora), sight);
    senses[SenseLoad] = std::min(1.0, static_cast<double>(agent.load()) / agent.capacity());
    senses[SenseMeatCarried] = agent.load() ? static_cast<double>(agent.carried_meat) / agent.load() : 0.0;
    senses[SenseFruitCarried] = agent.load() ? static_cast<double>(agent.carried_fruit) / agent.load() : 0.0;
    senses[SenseMeatPileCloseness] = pile_closeness(agent, s.meat_pile, sight);
    senses[SenseFruitPileCloseness] = pile_closeness(agent, s.fruit_pile, sight);
    senses[SenseStoneCarried] = agent.load() ? static_cast<double>(agent.carried_stone) / agent.load() : 0.0;
    senses[SenseBoneCarried] = agent.load() ? static_cast<double>(agent.carried_bone) / agent.load() : 0.0;
    senses[SenseWoodCarried] = agent.load() ? static_cast<double>(agent.carried_wood) / agent.load() : 0.0;
    senses[SenseStonePileCloseness] = pile_closeness(agent, s.stone_pile, sight);
    senses[SenseBonePileCloseness] = pile_closeness(agent, s.bone_pile, sight);
    senses[SenseWoodPileCloseness] = pile_closeness(agent, s.wood_pile, sight);
    senses[SenseGearPileCloseness] = closeness(agent, s.gear_pile, sight);
    senses[SenseFireCloseness] = closeness(agent, s.fire, sight);
    senses[SenseFireFriendly] = s.fire && fire_friendly(agent, *s.fire);
    senses[SenseArableHere] = arable_at(agent.x, agent.y) ? 1.0 : 0.0;
    senses[SenseSeedCarried] = agent.carried_seed > 0 ? 1.0 : 0.0;
    senses[SenseBoredom] = agent.boredom;
    senses[SenseHideWorn] = agent.hide / 3.0;
    senses[SenseRegarded] = agent.regarded;
    senses[SenseEnvy] = std::min(1.0, s.envy);
    senses[SenseFighting] = fight_of(agent.identifier) ? 1.0 : 0.0;
    senses[SenseFoeCloseness] = s.foe_closeness;
    senses[SenseCookingSmell] = s.cooking_smell;
    {  // its pack beside the one it would strike: prey, its opponent in a fight, or a rival it would take from
        const Bitzkey* target = s.prey ? s.prey : s.quarry;
        if (!target) {
            if (const Fight* fight = fight_of(agent.identifier)) {
                const Bitzkey* other = find_agent(fight->thief == agent.identifier ? fight->victim : fight->thief);
                if (other && other->alive()) target = other;
            }
        }
        if (!target) target = s.claim_from;
        if (target) s.prey_flanked = std::min(2, pack_beside(agent, *target)) / 2.0;
    }
    senses[SensePreyFlanked] = s.prey_flanked;
    {  // its land, its group's wars, trespassers in its land, and marks of the victor
        const auto realm = realms_.find(agent.realm);
        const bool holds = realm != realms_.end() && !realm->second.patches.empty();
        const bool at_home = in_own_land(agent);
        s.land = at_home ? 1.0 : holds ? -1.0 : 0.0;
        s.war = war_standing(agent.realm);
        senses[SenseOwnLand] = at_home ? 1.0 : 0.0;
        senses[SenseForeignLand] = trespassing(agent) ? 1.0 : 0.0;
        if (const LandClaims* here = !at_home && agent.realm >= 0 ? claims_at(agent.x, agent.y) : nullptr) {
            for (const Claim& claim : *here) {  // the first other claimant it holds a view of
                if (claim.realm < 0 || claim.realm == agent.realm) continue;
                const std::optional<double> view = view_of_realm(agent, claim.realm);
                if (!view) continue;
                senses[SenseLandOwnerRegard] = std::clamp(*view, -1.0, 1.0);
                s.ambition = ambition(agent, senses[SenseLandOwnerRegard], welcomed(claim.realm, agent.realm));
                break;
            }
        }
        if (holds && !at_home) {  // which way the nearest square of its own land lies
            int square = -1, nearest = 0;
            for (const int patch : realm->second.patches) {
                const int cx = patch % land_columns_ * land_patch_ + land_patch_ / 2, cy = patch / land_columns_ * land_patch_ + land_patch_ / 2;
                const int steps = std::max(std::abs(cx - agent.x), std::abs(cy - agent.y));
                if (square < 0 || steps < nearest) {
                    square = patch;
                    nearest = steps;
                }
            }
            const int dx = square % land_columns_ * land_patch_ + land_patch_ / 2 - agent.x, dy = square / land_columns_ * land_patch_ + land_patch_ / 2 - agent.y;
            senses[SenseOwnLandEast] = static_cast<double>(dx) / std::max(1, nearest);
            senses[SenseOwnLandSouth] = static_cast<double>(dy) / std::max(1, nearest);
        }
        int trespasser = sight + 1, best_mark = NoMark;
        for (const Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive() || other->species == Species::Plant) continue;
            best_mark = std::max(best_mark, other->mark);
            if (!holds || other->realm == agent.realm) continue;
            const LandClaims* there = claims_at(other->x, other->y);
            if (there && claims(*there, agent.realm) && !welcomed(agent.realm, other->realm)) trespasser = std::min(trespasser, distance(other->x, other->y, agent.x, agent.y));
        }
        if (trespasser <= sight) senses[SenseTrespasser] = 1.0 - static_cast<double>(trespasser - 1) / std::max(1, sight);
        senses[SenseWarStanding] = s.war;
        senses[SenseMarked] = agent.mark / 2.0;
        senses[SenseMarkSeen] = best_mark / 2.0;
    }
    {  // its standing: who about it hold it a friend; and its standout, the one of its group in sight it esteems most
        int admirers = 0;
        const Bitzkey* standout = nullptr;
        double best = 0.0;
        for (const Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive() || other->species != agent.species) continue;
            if (distance(other->x, other->y, agent.x, agent.y) <= other->sight && regard_for(*other, agent) >= REGARD_STRONG) admirers += 1;
            if (agent.realm >= 0 && other->realm != agent.realm) continue;
            const double esteem = std::min(1.0, regard_for(agent, *other));
            if (esteem > best) {
                best = esteem;
                standout = other;
            }
        }
        // Its standout is remembered out of sight while it lives, is of its group and is held in esteem, until one in
        // sight is held in more: it has proved itself the better.
        const Bitzkey* remembered = agent.standout >= 0 ? find_agent(agent.standout) : nullptr;
        if (remembered && remembered->alive() && remembered->species == agent.species && (agent.realm < 0 || remembered->realm == agent.realm)) {
            const double esteem = std::min(1.0, regard_for(agent, *remembered));
            const bool loyal = remembered->leader && !swayed(agent.feeling(Loyalty), best - esteem, whim(agent.identifier, turn_));
            if (esteem > 0 && (esteem >= best || loyal)) {  // a leader is kept against a better as its loyalty bids
                best = esteem;
                standout = remembered;
            }
        }
        s.admired = std::min(3, admirers) / 3.0;
        if (agent.follows >= 0 && agent.follows == agent.standout && (!standout || standout->identifier != agent.standout)) {
            // Why it no longer holds its leader its standout, counted at its turn (the senses are read in parallel).
            if (!remembered || !remembered->alive()) agent.left_leader = 0;
            else if (remembered->species != agent.species || (agent.realm >= 0 && remembered->realm != agent.realm)) agent.left_leader = 1;
            else if (regard_for(agent, *remembered) <= 0) agent.left_leader = 2;
            else agent.left_leader = 3;
        }
        agent.standout = standout ? standout->identifier : -1;
        senses[SenseLeader] = agent.leader ? 1.0 : 0.0;
        senses[SenseRank] = static_cast<double>(agent.rank) / MAX_RANK;
        senses[SenseBow] = BOW_USES > 0 ? std::min(1.0, static_cast<double>(agent.bow_uses) / BOW_USES) : 0.0;
        senses[SenseArchery] = agent.archery;
        if (agent.leader && LEADER_FOLLOWERS > 0) {
            int followed = 0;
            for (const Bitzkey* other : around(agent, sight)) followed += other != &agent && other->alive() && follows(*other, agent);
            s.followed = std::min(1.0, static_cast<double>(followed) / LEADER_FOLLOWERS);
        }
        if (standout) {
            senses[SenseStandoutLeads] = standout->leader ? 1.0 : 0.0;
            senses[SenseStandoutRank] = static_cast<double>(standout->rank) / MAX_RANK;
            const int away = distance(standout->x, standout->y, agent.x, agent.y);
            const bool seen = away <= sight;
            const double near = seen ? closeness(agent, Cell{standout->x, standout->y}, sight) : 0.0;
            s.standout = best * near;  // at ease in its presence
            senses[SenseStandoutEsteem] = best;
            senses[SenseStandoutCloseness] = near;
            double heard = 0.0;  // its voice known among the rest, and from where, in sight or out of it
            if (!DEAF && standout->call >= FirstCall && standout->call_turn == turn_ - 1 && away <= call_reach(*standout) &&
                !standout->spoke_alone()) {  // not a call said to another alone
                heard = 1 - static_cast<double>(away) / (call_reach(*standout) + 1);
            }
            senses[SenseStandoutHeard] = heard;
            if (seen || heard > 0) {
                const int span = std::max(1, seen ? sight : call_reach(*standout));
                senses[SenseStandoutEast] = std::clamp(static_cast<double>(standout->x - agent.x) / span, -1.0, 1.0);
                senses[SenseStandoutSouth] = std::clamp(static_cast<double>(standout->y - agent.y) / span, -1.0, 1.0);
            }
        }
    }
    senses[SenseFoodPlenty] = agent.plenty + agent.plenty_known > 0 ? agent.plenty / (agent.plenty + std::max(0.0, agent.plenty_known)) : 0.5;
    senses[SenseFertilizedHere] = fertilized_at(agent.x, agent.y) ? 1.0 : 0.0;
    senses[SenseRoadHere] = road_at(agent.x, agent.y) ? 1.0 : static_cast<double>(road_work_at(agent.x, agent.y)) / ROAD_TURNS;
    senses[SenseShelterHere] = shelter_at(agent.x, agent.y) ? 1.0 : static_cast<double>(site_at(agent.x, agent.y)) / SHELTER_UNITS;
    senses[SenseWielding] = gear_force(agent) > 1;
    senses[SenseArmoured] = agent.armour != NoArmour;
    senses[SenseAssailantNear] = s.assailant != nullptr;
    senses[SenseCounterFrailty] =
        s.defend_target ? std::min(1.0, damage(agent, *s.defend_target) / s.defend_target->health) : 0.0;
    senses[SenseRivalry] = agent.rivalry;
    senses[SenseHerdNear] = std::min(3, view.close) / 3.0;
    senses[SenseHerdCloseness] =
        view.middle ? std::max(0.0, 1 - static_cast<double>(distance(view.middle->x, view.middle->y, agent.x, agent.y)) / agent.sight)
                    : 0.0;
    senses[SenseAlarm] = agent.alarm.has_value();
    senses[SenseKillAlert] = alerted_kill != nullptr;
    senses[SenseHerdSuccess] = agent.seen_success;
    senses[SenseHerdFailure] = agent.seen_failure;
    senses[SenseClimateDiscomfort] = std::min(2.0, discomfort) / 2;
    senses[SenseComfortCloseness] = discomfort > 0 ? closeness(agent, comfort, sight) : 1.0;
    senses[SenseAge] = std::min(1.0, agent.age / 400.0);
    const double day = static_cast<double>(turn_ % YEAR_LENGTH) / YEAR_LENGTH;  // 0 at the year's start, nearly 1 at its end
    senses[SenseTimeOfYearA] = std::abs(2 * day - 1);
    senses[SenseTimeOfYearB] = std::abs(2 * std::fmod(day + 0.25, 1.0) - 1);
    senses[SenseLatitude] = 2 * (agent.y + 0.5) / height_ - 1;
    senses[SenseWarmth] = warmth(agent, agent.y);
    senses[SenseWarmthNorth] = warmth(agent, std::max(0, agent.y - sight));
    senses[SenseWarmthSouth] = warmth(agent, std::min(height_ - 1, agent.y + sight));
    senses[SenseFoodRemembered] = fed_at;
    senses[SenseDangerRemembered] =
        remembered(agent, agent.danger_memory) *
        std::max(0.0, closeness(agent, agent.danger_memory ? std::optional<Cell>(Cell{agent.danger_memory->x, agent.danger_memory->y})
                                                           : std::nullopt, sight));
    senses[SenseHomeFood] = home_food_sense(agent);
    senses[SenseHomeDirection] = home ? (home->y > agent.y ? 1.0 : -1.0) : 0.0;
    senses[SenseHomeDistance] = home_distance;
    const int young = static_cast<int>(s.young.size());  // its own young, still infants, within its sight
    senses[SenseYoungNear] = std::min(3, young) / 3.0;
    senses[SenseSeaHere] = agent.wet;
    senses[SenseStamina] = agent.stamina / FULL_STAMINA;
    senses[SenseNight] = night(agent.x);
    if (agent.infant()) {  // its nearest living parent in sight, and which way it lies
        const Bitzkey* nearest = nullptr;
        for (const int parent : {agent.mother, agent.father}) {
            const Bitzkey* found = parent >= 0 ? find_agent(parent) : nullptr;
            if (found && found->alive() && distance(found->x, found->y, agent.x, agent.y) <= sight &&
                (!nearest || distance(found->x, found->y, agent.x, agent.y) < distance(nearest->x, nearest->y, agent.x, agent.y))) {
                nearest = found;
            }
        }
        if (nearest) {
            senses[SenseParentCloseness] = closeness(agent, cell_of(nearest), sight);
            senses[SenseParentEast] = std::clamp(static_cast<double>(nearest->x - agent.x) / sight, -1.0, 1.0);
            senses[SenseParentSouth] = std::clamp(static_cast<double>(nearest->y - agent.y) / sight, -1.0, 1.0);
        }
    }
    const Bitzkey* caller = nullptr;  // the loudest it heard of all
    const Bitzkey* addressed = nullptr;  // one who spoke to it alone from beside it last turn, heard over all others
    {  // the calls made about it last turn, by any kind, each as its loudest caller made it
        std::array<double, CALL_COUNT> loudest{};
        double loudest_of_all = 0.0;
        const int furthest = std::min(MAX_CALL_REACH, static_cast<int>(std::ceil(CALL_REACH * 1.5)));  // the largest caller's
        // Those who called, in the order they lie about it: from this turn's index of callers when there is one (see
        // index_callers), else found among all about it; either way the same callers in the same order.
        // Each caller in turn, as it is met: the loudest of all, of each call and of its own kind (each the first
        // heard at its loudness).
        double kin_loudest = 0.0;  // the loudest of its own kind, to credit should the call help
        const auto hear = [&](const Bitzkey* other, int reach) {
            if (other->spoke_alone()) {  // said to one alone: none else hears it
                if (other->address_to == agent.identifier && (!addressed || other->identifier < addressed->identifier)) addressed = other;
                return;
            }
            if (reach < 1) return;  // whispered (see VOLUME)
            const int away = distance(other->x, other->y, agent.x, agent.y);
            if (away > reach) return;
            const double loudness = (1 - static_cast<double>(away) / (reach + 1)) * attention(other->chatter);  // a chatterer, tuned out
            if (other->species == agent.species && loudness > kin_loudest) {
                kin_loudest = loudness;
                s.heard_from = other->identifier;
                s.heard_call = other->call;
            }
            if (loudness > loudest_of_all) {
                loudest_of_all = loudness;
                caller = other;
            }
            const auto heard = [&](int call) {  // each of its sounds, as if called alone
                double& louder = loudest[static_cast<std::size_t>(call - FirstCall)];
                if (loudness <= louder) return;
                louder = loudness;
                senses[heard_sense(call, HeardLoudness)] = loudness;
                senses[heard_sense(call, HeardEast)] =
                    std::clamp(static_cast<double>(py_mod(other->x - agent.x + width_ / 2, width_) - width_ / 2) / reach, -1.0, 1.0);
                senses[heard_sense(call, HeardSouth)] = std::clamp(static_cast<double>(other->y - agent.y) / reach, -1.0, 1.0);
                senses[heard_sense(call, HeardKin)] = other->species == agent.species;
            };
            heard(other->call);
            for (const int sound : other->sounds) {
                if (sound >= 0) heard(FirstCall + sound);
            }
        };
        if (callers_turn_ == turn_) {
            for (const Offset& offset : nearby_offsets(furthest)) {
                const int x = agent.x + offset.dx, y = agent.y + offset.dy;
                if (!in_bounds(x, y)) continue;
                const std::size_t cell = cell_index(x, y);
                for (int at = caller_start_[cell]; at < caller_start_[cell + 1]; ++at) {
                    const Heard& one = callers_[static_cast<std::size_t>(at)];
                    if (one.who != &agent) hear(one.who, one.reach);
                }
            }
        } else {
            for (Bitzkey* other : around(agent, furthest)) {
                if (!DEAF && other->call >= FirstCall && other->call_turn == turn_ - 1) hear(other, call_reach(*other));
            }
        }
        if (addressed) {  // spoken to: that call is the one it hears, whatever else was louder
            const double ADDRESS_LOUDNESS = 0.5 * attention(addressed->chatter);  // as a call with a reach of one, from beside it
            caller = addressed;
            if (addressed->species == agent.species) {
                s.heard_from = addressed->identifier;
                s.heard_call = addressed->call;
            }
            const auto spoken = [&](int call) {
                loudest[static_cast<std::size_t>(call - FirstCall)] = ADDRESS_LOUDNESS;
                senses[heard_sense(call, HeardLoudness)] = ADDRESS_LOUDNESS;
                senses[heard_sense(call, HeardEast)] =
                    std::clamp(static_cast<double>(py_mod(addressed->x - agent.x + width_ / 2, width_) - width_ / 2), -1.0, 1.0);
                senses[heard_sense(call, HeardSouth)] = std::clamp(static_cast<double>(addressed->y - agent.y), -1.0, 1.0);
                senses[heard_sense(call, HeardKin)] = addressed->species == agent.species;
            };
            spoken(addressed->call);
            for (const int sound : addressed->sounds) {
                if (sound >= 0) spoken(FirstCall + sound);
            }
            senses[SensePointed + Addressed] = 1.0;
            const int thing = POINTING > 0 && LEARN_GAIN > 0 ? addressed->pointed_at(turn_ - 1) : -1;
            const int one = thing >= OUTSIDE_SEEN ? addressed->pointed_one_at(turn_ - 1) : -1;
            if (thing >= 0 && addressed->call >= FirstCall && (thing < OUTSIDE_SEEN || one >= 0)) {  // a word it may say back, pointing at what it guesses it means
                s.learn_by = const_cast<Bitzkey*>(addressed);
                s.learn_thing = thing;
                s.learn_one = one;
                s.learn_call = addressed->call;
                s.learn_sounds = addressed->sounds;
                if (thing != PointSelf) sensed.options.push_back(Learn);  // any one addressed may try; whether it does is its own choice
            }
        }
    }
    if (!caller && !DEAF && INNER_VOICE > 0 && VOLUME > 0 && agent.volume == Whisper && agent.call_turn == turn_ - 1 &&
        agent.call >= FirstCall && !agent.spoke_alone()) {
        // Its inner voice (see INNER_VOICE): hearing no other, its own whisper, as from beside it, in its own voice, with
        // nothing to tell it whose it is but that voice. Sensed alone: it is no caller heard, its words taken from none.
        const double loudness = std::min(1.0, INNER_VOICE);
        const auto own = [&](int call) {
            senses[heard_sense(call, HeardLoudness)] = loudness;
            senses[heard_sense(call, HeardEast)] = 0.0;
            senses[heard_sense(call, HeardSouth)] = 0.0;
            senses[heard_sense(call, HeardKin)] = 1.0;
        };
        own(agent.call);
        for (const int sound : agent.sounds) {
            if (sound >= 0) own(FirstCall + sound);
        }
        senses[utterance_sense(0, agent.call - FirstCall)] = 1.0;
        for (int place = 1; place < MAX_SOUNDS && agent.sounds[static_cast<std::size_t>(place - 1)] >= 0; ++place) {
            senses[utterance_sense(place, agent.sounds[static_cast<std::size_t>(place - 1)])] = 1.0;
        }
        if (agent.call2 >= FirstCall) {
            senses[utterance2_sense(0, agent.call2 - FirstCall)] = 1.0;
            for (int place = 1; place < MAX_SOUNDS && agent.sounds2[static_cast<std::size_t>(place - 1)] >= 0; ++place) {
                senses[utterance2_sense(place, agent.sounds2[static_cast<std::size_t>(place - 1)])] = 1.0;
            }
        }
        const CallTag tag = call_tag(agent, agent);
        for (int part = 0; part < VOICE_SENSES; ++part) senses[voice_sense(part)] = tag[static_cast<std::size_t>(part)];
        s.inner_voice = true;
    }
    if (caller) {
        s.loudest_from = caller->identifier;
        s.loudest_call = caller->call;
        if (caller->call >= FirstCall) s.loudest_sounds = {caller->call - FirstCall, caller->sounds[0], caller->sounds[1]};
        senses[utterance_sense(0, caller->call - FirstCall)] = 1.0;  // and its call, sound by sound
        if (caller->call2 >= FirstCall) {  // and its second word
            senses[utterance2_sense(0, caller->call2 - FirstCall)] = 1.0;
            for (int place = 1; place < MAX_SOUNDS && caller->sounds2[static_cast<std::size_t>(place - 1)] >= 0; ++place) {
                senses[utterance2_sense(place, caller->sounds2[static_cast<std::size_t>(place - 1)])] = 1.0;
            }
        }
        for (int place = 1; place < MAX_SOUNDS && caller->sounds[static_cast<std::size_t>(place - 1)] >= 0; ++place) {
            senses[utterance_sense(place, caller->sounds[static_cast<std::size_t>(place - 1)])] = 1.0;
        }
        const CallTag tag = call_tag(*caller, agent);  // and the tag it carries, read by all who hear it
        for (int part = 0; part < VOICE_SENSES; ++part) senses[voice_sense(part)] = tag[static_cast<std::size_t>(part)];
        agent.heard_unit_count = 0;
        if (caller->units_turn == turn_ - 1 && caller->call_turn == turn_ - 1) {  // and its message's units (see MESSAGE_UNITS)
            hear_units(agent, *caller, senses);
            agent.heard_unit_count = caller->unit_count;
            if (agent.order_turn != turn_) {  // its word pairs, against the ways round it has heard them (see ORDER_JOY)
                int judged = 0, sum = 0, last = -1;
                for (int place = 0; place < caller->unit_count && place < MAX_UNITS; ++place) {
                    const int unit = caller->units[static_cast<std::size_t>(place)].unit;
                    if (unit < UnitThing) continue;
                    const int kind = unit - UnitThing;
                    if (last >= 0 && last != kind) {
                        const int with = agent.heard_orders[static_cast<std::size_t>(last)][static_cast<std::size_t>(kind)];
                        const int against = agent.heard_orders[static_cast<std::size_t>(kind)][static_cast<std::size_t>(last)];
                        ++judged;
                        const int said = (with > against) - (with < against);
                        sum += said;
                        MessageTally& tally = message_tally_[static_cast<std::size_t>(agent.species)];
                        ++tally.agree_judged;
                        tally.agreed += said > 0;
                        tally.disagreed += said < 0;
                        ++agent.heard_orders[static_cast<std::size_t>(last)][static_cast<std::size_t>(kind)];
                    }
                    last = kind;
                }
                if (judged > 0) {
                    agent.order_agreed = static_cast<double>(sum) / judged;
                    agent.order_turn = turn_;
                    agent.order_from = caller->identifier;
                }
            }
        }
    } else {
        agent.heard_unit_count = 0;
    }
    if (has_sea() && agent.terrain != Terrain::Avian && agent.terrain != Terrain::Amphibious) {
        for (int heading = 0; heading < 4; ++heading) {  // north, south, east, west: the nearest shore it can't cross
            const Heading& way = HEADINGS[static_cast<std::size_t>(heading)];
            for (int cells = 1; cells <= sight; ++cells) {
                const int y = agent.y + way.dy * cells;
                if (y < 0 || y >= height_) break;
                if (!can_enter(agent, Cell{py_mod(agent.x + way.dx * cells, width_), y})) {
                    senses[SenseShoreNorth + heading] = 1 - static_cast<double>(cells - 1) / sight;
                    break;
                }
            }
        }
    }
    for (int held = 0; held < MEMORY_NEURONS; ++held) senses[SenseMemory + held] = agent.held[held];
    {  // its mental map: the best place it remembers for food this season, the worst for danger, the best for comfort next
        const int quarter = season(turn_);
        const auto heed = [&](int at, int in_season, const std::array<double, 4> MapPlace::*kind) {
            const MapPlace* best = nullptr;
            double best_score = 0.0;
            int best_east = 0, best_south = 0;
            for (const MapPlace& place : agent.places) {
                if (!place.seen[static_cast<std::size_t>(in_season)]) continue;
                const int east = py_mod(place.column * MAP_PATCH + MAP_PATCH / 2 - agent.x + width_ / 2, width_) - width_ / 2;
                const int south = place.row * MAP_PATCH + MAP_PATCH / 2 - agent.y;
                const double score = (place.*kind)[static_cast<std::size_t>(in_season)] -
                                     MAP_NEARNESS * (std::abs(east) + std::abs(south)) / MAP_PATCH;
                if (!best || score > best_score) {
                    best = &place;
                    best_score = score;
                    best_east = east;
                    best_south = south;
                }
            }
            if (!best) return;
            senses[at] = (best->*kind)[static_cast<std::size_t>(in_season)];
            senses[at + 1] = std::clamp(best_east / (4.0 * MAP_PATCH), -1.0, 1.0);
            senses[at + 2] = std::clamp(best_south / (4.0 * MAP_PATCH), -1.0, 1.0);
        };
        if (!MAP_BLIND) {  // withheld for experiments, so only its own memory holds where things are
            heed(SenseMapFood, quarter, &MapPlace::food);
            heed(SenseMapDanger, quarter, &MapPlace::danger);
            heed(SenseMapComfort, (quarter + 1) % 4, &MapPlace::comfort);
        }
    }
    {  // those it knows: the nearest within its sight, and whether it knows the loudest caller
        const Bitzkey* nearest = nullptr;
        double regard = 0.0, danger = 0.0, skill = 0.0;
        for (const Acquaintance& known : agent.known) {
            const Bitzkey* other = find_agent(known.identifier);
            if (caller && known.identifier == caller->identifier) {
                senses[SenseCallerKnown] = 1.0;
                senses[SenseCallerRegard] = known.regard;
            }
            if (!other || !other->alive() || distance(other->x, other->y, agent.x, agent.y) > sight) continue;
            if (!nearest || distance(other->x, other->y, agent.x, agent.y) < distance(nearest->x, nearest->y, agent.x, agent.y)) {
                nearest = other;
                regard = known.regard;
                danger = known.danger;
                skill = known.skill;
            }
        }
        if (!nearest && !agent.factions.empty()) {  // none it knows in sight: the nearest of a colour it has a view of
            for (const Bitzkey* other : around(agent, sight)) {
                if (other == &agent || !other->alive() || !other->brain) continue;
                const Faction* faction = faction_of(agent, *other);
                if (!faction) continue;
                if (!nearest || distance(other->x, other->y, agent.x, agent.y) < distance(nearest->x, nearest->y, agent.x, agent.y)) {
                    nearest = other;
                    regard = faction->regard;
                    danger = faction->danger;
                    skill = faction->skill;
                }
            }
        }
        if (caller && senses[SenseCallerKnown] <= 0) senses[SenseCallerRegard] = regard_for(agent, *caller);
        if (nearest) {
            senses[SenseKnownCloseness] = closeness(agent, cell_of(nearest), sight);
            senses[SenseKnownRegard] = regard;
            senses[SenseKnownDanger] = danger;
            senses[SenseKnownSkill] = skill;
            s.known_steps = distance(nearest->x, nearest->y, agent.x, agent.y);
            s.known_one = nearest->identifier;  // whose choice it may foresee (see OTHER_FORESIGHT)
            senses[SenseKnownEast] = std::clamp(static_cast<double>(nearest->x - agent.x) / sight, -1.0, 1.0);
            senses[SenseKnownSouth] = std::clamp(static_cast<double>(nearest->y - agent.y) / sight, -1.0, 1.0);
        }
    }
    if (GAZE_SENSE > 0 && GAZE_RANGE > 0) {
        // Gaze: the nearest other animal in sight within GAZE_RANGE, the kind its focus was on last turn, and whether on it.
        const Bitzkey* gazer = nullptr;
        int gazer_focus = -1, nearest = 0;
        for (const Bitzkey* other : around(agent, std::min(sight, GAZE_RANGE))) {
            if (other == &agent || !other->alive() || other->species == Species::Plant) continue;
            const int focus = focus_last_turn(*other);
            if (focus < 0) continue;
            const int steps = distance(other->x, other->y, agent.x, agent.y);
            if (!gazer || steps < nearest) gazer = other, gazer_focus = focus, nearest = steps;
        }
        // Still water beside it: at the rule's chance it sees itself as the nearest gaze (see REFLECTION).
        if (const int own = focus_last_turn(agent); REFLECTION > 0 && own >= 0 && !sea(agent.x, agent.y) &&
            own_draw(turn_, agent.identifier, 0x3E7) < REFLECTION) {
            bool water = false;
            for (int dy = -1; dy <= 1 && !water; ++dy)
                for (int dx = -1; dx <= 1 && !water; ++dx) water = sea(agent.x + dx, agent.y + dy);
            if (water) gazer = &agent, gazer_focus = own;
        }
        s.reflected = gazer == &agent;
        if (gazer) {
            senses[SenseGaze + gazer_focus] = 1.0;
            s.gazer = gazer->identifier;
            s.gazer_focus = gazer_focus;
            s.gazed_at = s.reflected ? gazer_focus == FocusCompany : looks_at(*gazer, agent);
            senses[SenseGazedAt] = s.gazed_at ? 1.0 : 0.0;
        }
    }
    senses[SenseCacheWatched] = agent.cache_watched ? 1.0 : 0.0;  // see CACHE_SPOIL
    senses[SenseSurge] = agent.surge;  // see SURGE_THRESHOLD
    if (agent.startle_turn == turn_ - 1) {  // see STARTLE_RATE
        senses[SenseStartle] = 1.0;
        senses[SenseStartle + 1] = agent.startle_east;
        senses[SenseStartle + 2] = agent.startle_south;
    }
    if (POINTING > 0) {
        // Seen pointing, heard or not: the nearest in sight whose finger is up, as it called last turn.
        const Bitzkey* pointer = nullptr;
        double pointer_closeness = 0.0;
        for (const Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive()) continue;
            if (other->attending == agent.identifier && other->attend_turn == turn_ - 1) {  // watched by it
                senses[SensePointed + Watched] = 1.0;
                s.watched = true;
            }
            if (other->pointed_at(turn_ - 1) < 0) continue;
            const double near = closeness(agent, cell_of(other), sight);
            if (!pointer || near > pointer_closeness) {
                pointer = other;
                pointer_closeness = near;
            }
        }
        senses[SensePointed + SeesPointing] = pointer_closeness;
        const Bitzkey* turn_to = caller ? caller : pointer;
        s.attend_to = turn_to ? turn_to->identifier : -1;  // whom it may attend to now
        s.attend_known = turn_to && recognises(agent, *turn_to);
        // Attending, as it chose last turn: the one it watches, if still in sight, and that one's finger, where the thing
        // it points at lies for this one, not what it is; that thing kept clear, all else outside dimmed.
        const Bitzkey* watched = agent.attend_turn == turn_ - 1 && agent.attending >= 0 ? find_agent(agent.attending) : nullptr;
        if (watched && watched->alive() && watched != &agent && distance(watched->x, watched->y, agent.x, agent.y) <= sight && in_view(agent, watched->x, watched->y)) {
            senses[SensePointed + Attending] = 1.0;
            s.attend_to = watched->identifier;  // it may keep its focus, or lose it
            s.attend_known = recognises(agent, *watched);
            const int thing = watched->pointed_at(turn_ - 1);
            if (thing >= 0) {
                s.pointed = thing;
                s.pointed_from = watched->identifier;
                if (TOLD_MEMORY > 0 && thing < OUTSIDE_SEEN && senses[OUTSIDE_SENSES[static_cast<std::size_t>(thing)]] <= 0) tell_place(agent, *watched, thing);
                senses[SensePointed + PointedAny] = 1.0;
                senses[SensePointed + PointedCloseness] = thing == PointSelf  ? closeness(agent, cell_of(watched), sight)
                                                        : thing == PointOne ? one_closeness(agent, watched->pointed_one_at(turn_ - 1), sight)
                                                                            : senses[OUTSIDE_SENSES[static_cast<std::size_t>(thing)]];
            }
            if (ATTENTION > 0) {
                for (int seen = 0; seen < OUTSIDE_SEEN; ++seen) {
                    if (seen != thing) senses[OUTSIDE_SENSES[static_cast<std::size_t>(seen)]] *= 1 - std::min(1.0, ATTENTION);
                }
            }
        }
    }
    // The self-model (see SELF_FORESIGHT): its agency and its surprise, as last judged, and how surprised it foresaw it
    // would be; its attention schema's foresight of its focus, its only sense of it; and the kinds of thing it did not
    // turn its focus to, as it chose last turn, sensed dimmer (see FOCUS_DIM).
    senses[SenseAgency] = AGENCY > 0 ? agent.agency : 0.0;
    senses[SenseSurprised] = agent.surprised_u;
    senses[SenseUnsure] = agent.unsure;
    senses[SenseWordKept] = PROMISE_TURNS > 0 ? agent.word_kept : 0.0;
    senses[SenseFightsWon] = agent.fights_won;
    if (GEAR_SENSE == 1) {  // the raw gear: the bare facts, its own and the claimed-from's, never weighed against each other
        senses[SenseMyWeapon] = value_of(agent, WeaponPossession) / 2.0;
        senses[SenseMyArmour] = value_of(agent, ArmourPossession);
        if (s.claim_from) {
            senses[SenseTheirWeapon] = value_of(*s.claim_from, WeaponPossession) / 2.0;
            senses[SenseTheirArmour] = value_of(*s.claim_from, ArmourPossession);
            senses[SenseTheirHide] = s.claim_from->hide / 3.0;
        }
    }
    if (const long lesion = std::lround(SCHEMA_LESION); agent.schema_turn == turn_ - 1 && lesion != 1) {  // none sensed, lesioned (see SCHEMA_LESION)
        for (int kind = 0; kind < FOCUS_KINDS; ++kind)  // or scrambled, each kind's value read as the next kind's
            senses[SenseSchema + kind] = agent.schema[static_cast<std::size_t>(lesion == 2 ? (kind + 1) % FOCUS_KINDS : kind)];
    }
    if (FOCUS_DIM > 0 && agent.focus_turn >= 0 && agent.focus >= 0) {  // its own focus and how long held, across sleep (see SenseOwnFocus)
        senses[SenseOwnFocus + agent.focus] = 1.0;
        senses[SenseFocusHeld] = agent.focus_held / (agent.focus_held + FOCUS_HELD_SCALE);
    }
    if (FOCUS_DIM > 0 && agent.focus_turn == turn_ - 1 && agent.focus >= 0) {
        for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) {
            if (FOCUS_OF[static_cast<std::size_t>(thing)] != agent.focus) senses[OUTSIDE_SENSES[static_cast<std::size_t>(thing)]] *= 1 - std::min(1.0, FOCUS_DIM);
            else if (FOCUS_FATIGUE > 0 && agent.focus_held > 1)  // its focus, tired by holding it (see FOCUS_FATIGUE)
                senses[OUTSIDE_SENSES[static_cast<std::size_t>(thing)]] *= 1 - std::min(std::min(1.0, FOCUS_DIM), FOCUS_FATIGUE * (agent.focus_held - 1));
        }
    }
    heed_words(agent, s, senses);  // what it has learnt of each thing, and of words heard, before habit dulls what it sees
    pursue(agent, s, senses, sight, available);  // and its needs and goal, likewise
    // Getting used to things: each outside thing sensed by how much nearer it is than it has lately been, in part.
    if (HABITUATION > 0) {
        const double weight = std::min(1.0, HABITUATION);
        const double rate = std::clamp(HABITUATION_RATE, 0.0, 1.0);
        for (std::size_t seen = 0; seen < OUTSIDE_SENSES.size(); ++seen) {
            double& level = senses[static_cast<std::size_t>(OUTSIDE_SENSES[seen])];
            double& used = agent.used_to[seen];
            const double fresh = std::max(0.0, level - used);
            used += rate * (level - used);
            level = (1.0 - weight) * level + weight * fresh;
        }
    }
    // The arena, for experiments only: the outside things past the first ARENA_THINGS unseen, and, with chance ARENA_BLIND,
    // one that heard a call sees none of them this turn, so the call is all it has to go by.
    if (ARENA_THINGS > 0) {
        for (std::size_t kept = static_cast<std::size_t>(ARENA_THINGS); kept < ARENA_ORDER.size(); ++kept) {
            senses[OUTSIDE_SENSES[static_cast<std::size_t>(ARENA_ORDER[kept])]] = 0.0;
        }
    }
    if (LEXICON_SIZE > 0 && caller && caller->call >= FirstCall) {  // a word it holds, heard: it knows what is meant
        agent.unknown_turn = turn_;  // till found among its words: a call it knows no meaning of (for the probe)
        agent.unknown_deed = caller->prior_choice;  // what it did the turn before it spoke, as a deed-word means
        const int voice = heard_voice(agent, *caller);
        for (LexiconWord& word : agent.lexicon) {
            if (word.voice != voice || !says(*caller, word.call, word.sounds)) continue;
            senses[SenseMeant + Meant] = 1.0;
            senses[SenseMeant + MeantCloseness] = senses[OUTSIDE_SENSES[static_cast<std::size_t>(word.thing)]];
            s.meant = word.thing;
            ++word.uses;
            agent.meant_turn = turn_;  // to be judged next turn: did it heed it (see LEXICON_HEED)
            agent.meant_thing = word.thing;
            agent.meant_close = agent.was_close[static_cast<std::size_t>(word.thing)];
            agent.meant_deed = caller->prior_choice;
            agent.word_from = caller->identifier;
            agent.meant_liked = family(agent, *caller) || regard_for(agent, *caller) > 0;
            agent.meant_by_deed = false;
            agent.unknown_turn = -1;
            break;
        }
    }
    if (WISH_THING > 0 && caller && caller->call >= FirstCall && caller->pair_turn == caller->call_turn && caller->unit_count > 0 &&
        caller->units[0].unit == UnitThing) {  // a wish and its thing heard (see WISH_THING)
        const MessageUnit& second = caller->units[0];
        agent.pair_heard_turn = turn_;
        agent.pair_heard_call = second.call;
        agent.pair_heard_sounds = second.sounds;
        agent.pair_heard_thing = caller->pair_thing;
        agent.pair_known = false;
        for (LexiconWord& word : agent.lexicon) {
            if (word.call != second.call || word.sounds != second.sounds || word.voice != heard_voice(agent, *caller)) continue;
            agent.pair_known = true;
            if (agent.meant_turn == turn_) break;  // its call already meant a thing to it
            senses[SenseMeant + Meant] = 1.0;
            senses[SenseMeant + MeantCloseness] = senses[OUTSIDE_SENSES[static_cast<std::size_t>(word.thing)]];
            s.meant = word.thing;
            ++word.uses;
            agent.meant_turn = turn_;
            agent.meant_thing = word.thing;
            agent.meant_close = agent.was_close[static_cast<std::size_t>(word.thing)];
            agent.meant_deed = caller->prior_choice;
            agent.word_from = caller->identifier;
            agent.meant_liked = family(agent, *caller) || regard_for(agent, *caller) > 0;
            agent.meant_by_deed = false;
            agent.unknown_turn = -1;
            break;
        }
    }
    if (DEEDS_SIZE > 0 && caller && caller->call >= FirstCall) {  // a deed-word it holds, heard: the deed meant, to do or not
        for (LexiconWord& word : agent.deeds) {
            if (word.voice != heard_voice(agent, *caller) || !says(*caller, word.call, word.sounds)) continue;
            senses[SenseMeantDeed + word.thing] = 1.0;
            ++word.uses;
            if (agent.meant_turn != turn_) {  // no word for a thing heard in it
                agent.meant_thing = -1;
                agent.meant_close = 0.0;
            }
            agent.meant_turn = turn_;  // judged next turn: did it do the deed meant (see LEXICON_ACT)
            agent.meant_deed = word.thing;
            agent.meant_by_deed = true;
            agent.word_from = caller->identifier;
            agent.meant_liked = family(agent, *caller) || regard_for(agent, *caller) > 0;
            agent.unknown_turn = -1;
            break;
        }
    }
    if (CONCEPTS_SIZE > 0 && caller && caller->call >= FirstCall) {  // a concept-word it holds, heard: it knows the idea meant
        for (LexiconWord& word : agent.concepts) {
            if (word.voice != heard_voice(agent, *caller) || !says(*caller, word.call, word.sounds)) continue;
            ++word.uses;
            ++agent.heard_concepts;
            agent.concept_heard_turn = turn_;
            agent.word_from = caller->identifier;
            break;
        }
    }
    if (ANNOYANCE > 0 && caller && caller->species == agent.species && caller->call >= FirstCall) {  // the same again, from the same one
        if (caller->identifier == agent.repeat_from && caller->call == agent.repeat_call && caller->sounds == agent.repeat_sounds) {
            s.annoyed_by = caller->identifier;
        }
        agent.repeat_from = caller->identifier;
        agent.repeat_call = caller->call;
        agent.repeat_sounds = caller->sounds;
    }
    agent.meant_for_me = agent.meant_for_other = false;
    if (NAMES_SIZE > 0 && caller && caller->call >= FirstCall) {  // a name heard: its own, or of one it knows by it
        if (caller->species == agent.species && says(*caller, agent.own_call, agent.own_sounds)) {  // its name is in its own voice
            senses[SenseNamed + NamedMe] = 1.0;
            agent.called_me_turn = turn_;
        }
        for (LexiconWord& name : agent.names) {
            if (name.voice != heard_voice(agent, *caller) || !says(*caller, name.call, name.sounds)) continue;
            senses[SenseNamed + Named] = 1.0;
            ++name.uses;
            if (name.thing == agent.identifier) {
                senses[SenseNamed + NamedMe] = 1.0;
                agent.called_me_turn = turn_;
            } else if (const Bitzkey* named = find_agent(name.thing); named && named->alive()) {
                const double near = one_closeness(agent, name.thing, sight);
                senses[SenseNamed + NamedCloseness] = near;
                senses[SenseNamed + NamedRegard] = std::clamp(regard_for(agent, *named), -1.0, 1.0);
                agent.called_turn = turn_;  // to be judged next turn: did it come nearer that one
                agent.called_one = name.thing;
                agent.called_close = near;
                agent.word_from = caller->identifier;
            }
            break;
        }
    }
    if (WISH_WORDS > 0 && caller && caller->call >= FirstCall && caller != &agent) {  // a wish-word it holds, heard (see WISH_WORDS)
        const int key = heard_key(agent, *caller, word_key(caller->call, caller->sounds));  // in the caller's voice
        agent.wish_recognised = false;
        const double weight = word_weight(agent, *caller);  // its dialect and trust, felt before this word is judged
        const double trusted = trust_in(agent, caller->identifier);
        const int trust_band = trusted < 0.4 ? 0 : trusted > 0.6 ? 2 : 1;
        bool held = false;
        for (int wish = 0; wish < WISHES; ++wish) {
            if (agent.wish_word[static_cast<std::size_t>(wish)] != key) continue;
            senses[static_cast<std::size_t>(SenseHeardWish + wish)] = std::min(1.0, WISH_SENSE * agent.wish_sure[static_cast<std::size_t>(wish)] * weight);
            agent.wish_recognised = agent.wish_recognised || wish == caller->intent;
            held = true;
        }
        if (TRUST_WEIGHT > 0 && held && caller->intent >= 0) judge_speaker(agent, caller->identifier, agent.wish_recognised);
        if (held && PROMISE_TURNS > 0 && caller->promise_wish >= 0 && caller->promise_turn == caller->call_turn) {  // its word, held (see PROMISE_TURNS)
            agent.heard_promise_from = caller->identifier;
            agent.heard_promise_turn = caller->promise_turn;
        }
        if (caller->intent >= 0) {  // what it wished, to judge this one's deeds against for a while
            agent.wish_heard_from = caller->identifier;
            agent.wish_heard_turn = turn_;
            agent.wish_heard_wish = caller->intent;
            agent.wish_heard_word = key;
            agent.wish_heard_voice = std::clamp(caller->wish_voice, 0, 3);
            agent.wish_heard_trust = trust_band;
            agent.wish_heard_group = caller->species != agent.species ? 2 : other_dialect(agent, *caller) ? 1 : 0;
        }
    }
    if (caller) {  // a call with its own name is for it; with a name it has for another, for that one (see CALL_WORDS)
        agent.meant_for_me = senses[SenseNamed + NamedMe] > 0;
        agent.meant_for_other = !agent.meant_for_me && agent.called_turn == turn_;
        // a chatterer's words felt the less (see TUNE_OUT), and one of another dialect or little trusted (see TRUST_WEIGHT)
        const double heed = std::min(1.0, attention(caller->chatter) * word_weight(agent, *caller));
        senses[SenseMeant + Meant] *= heed;
        for (int deed = 0; deed < ACTION_COUNT; ++deed) senses[SenseMeantDeed + deed] *= heed;
        senses[SenseNamed + Named] *= heed;
        senses[SenseNamed + NamedMe] *= heed;
    }
    if (ARENA_BLIND > 0 && caller && whim(agent.identifier ^ 0x424C4E44, turn_) < ARENA_BLIND) {
        agent.blinded_turn = turn_;
        for (int seen = 0; seen < OUTSIDE_SEEN; ++seen) senses[OUTSIDE_SENSES[static_cast<std::size_t>(seen)]] = 0.0;
        senses[SensePointed + PointedCloseness] = 0.0;
        senses[SenseMeant + MeantCloseness] = 0.0;
        senses[SenseNamed + NamedCloseness] = 0.0;
    }
    for (int trait = 0; trait < TEMPERAMENT_COUNT; ++trait) senses[SenseMind + trait] = agent.feeling(trait);
    gene_senses(agent.dna, senses);

    s.rivalry = agent.rivalry;
    s.regard_near = senses[SenseKnownRegard];
    s.skill_near = senses[SenseKnownSkill];
    s.for_herd = s.assailant == nullptr;
    s.herd = view.any;
    s.herd_near = view.close;
    s.herd_middle = view.middle;
    s.exposure = std::min(2.0, discomfort) / 2 * agent.exposure_share(here);
    s.inside = under_cover(agent) ? (agent.last_choice == Rest ? 2 : 1) : 0;
    if (s.exposure > 0 && (s.inside || sheltered(agent) || warmed_by_fire(agent, here))) {  // kept from the weather, it feels none, only relief
        s.spared = s.exposure;
        s.exposure = 0.0;
    }
    s.home_distance = home_distance * agent.exposure_share(here);
    s.young_near = young;
    return sensed;
}

void Simulation::note_place(Bitzkey& agent, const Senses& senses) {
    std::vector<MapPlace>& places = agent.places;
    while (static_cast<int>(places.size()) > std::max(0, MAP_PLACES)) {  // fewer held since: the longest ago let go
        places.erase(std::min_element(places.begin(), places.end(), [](const MapPlace& a, const MapPlace& b) { return a.last < b.last; }));
    }
    if (MAP_PLACES <= 0 || !in_bounds(agent.x, agent.y)) return;
    const int column = agent.x / MAP_PATCH, row = agent.y / MAP_PATCH;
    auto here = std::find_if(places.begin(), places.end(), [&](const MapPlace& place) { return place.column == column && place.row == row; });
    if (here == places.end()) {
        if (static_cast<int>(places.size()) >= MAP_PLACES) {
            places.erase(std::min_element(places.begin(), places.end(), [](const MapPlace& a, const MapPlace& b) { return a.last < b.last; }));
        }
        places.push_back(MapPlace{column, row, turn_});
        here = places.end() - 1;
    }
    const double food = food_near(agent, senses);
    const double danger = std::max(senses[SenseThreatCloseness], senses[SenseAssailantNear]);
    const double comfort = 1 - senses[SenseClimateDiscomfort];
    const auto quarter = static_cast<std::size_t>(season(turn_));
    MapPlace& place = *here;
    if (!place.seen[quarter]) {
        place.seen[quarter] = true;
        place.food[quarter] = food;
        place.danger[quarter] = danger;
        place.comfort[quarter] = comfort;
    } else {
        place.food[quarter] += MAP_LEARNING * (food - place.food[quarter]);
        place.danger[quarter] += MAP_LEARNING * (danger - place.danger[quarter]);
        place.comfort[quarter] += MAP_LEARNING * (comfort - place.comfort[quarter]);
    }
    place.last = turn_;
}

namespace {

template <typename Memory>
double impact(const Memory& one) { return std::max(std::max(std::abs(one.regard), one.danger), one.skill); }  // not max({...}): a vector scan, slow for three

template <typename Memory>
bool least_impact(const Memory& a, const Memory& b) {
    const double first = impact(a), second = impact(b);
    return first != second ? first < second : a.last < b.last;
}

template <typename Memory>
void note_reputation(Memory& one, DeedKind kind, double rate) {
    one.danger += rate * ((kind == HarmDeed ? 1.0 : 0.0) - one.danger);
    if (kind == SkillDeed) one.skill += rate * (1 - one.skill);
}

}  // namespace

void Simulation::note_deed(Bitzkey& agent, const Bitzkey& other, double deed, double weight, DeedKind kind, bool regarded, bool faction) {
    std::vector<Acquaintance>& known = agent.known;
    const auto least = [](const Acquaintance& a, const Acquaintance& b) { return least_impact(a, b); };
    while (static_cast<int>(known.size()) > std::max(0, ACQUAINTANCES)) known.erase(std::min_element(known.begin(), known.end(), least));
    if (&agent != &other && faction) note_faction(agent, other, deed, weight, kind, regarded);
    if (ACQUAINTANCES <= 0 || &agent == &other) return;
    auto found = std::find_if(known.begin(), known.end(), [&](const Acquaintance& one) { return one.identifier == other.identifier; });
    if (found == known.end()) {
        const auto held = inherited(agent, other);  // a child first met as its parents' child
        if (static_cast<int>(known.size()) >= ACQUAINTANCES) known.erase(std::min_element(known.begin(), known.end(), least));
        if (!held) {
            known.push_back(Acquaintance{other.identifier, regarded ? deed * weight : 0.0, turn_});
            note_reputation(known.back(), kind, weight);
            return;
        }
        known.push_back(*held);
        found = known.end() - 1;
    }
    if (regarded) found->regard += REGARD_LEARNING * weight * (deed - found->regard);
    note_reputation(*found, kind, REGARD_LEARNING * weight);
    found->last = turn_;
}

double Simulation::regard_for(const Bitzkey& agent, const Bitzkey& other) const {
    // While it fights to take from another, those who see the fight hold it a foe, or a friend if its victim is theirs.
    if (const Fight* fight = fight_of(other.identifier); fight && fight->thief == other.identifier && agent.identifier != fight->victim) {
        // (one too far to look at while others act, as it stood and was when acting began)
        const Bitzkey* victim = find_agent(fight->victim);
        const bool near = victim && in_reach(*victim);
        if (victim && (near ? victim->alive() : victim->was_alive) &&
            distance(near ? victim->x : victim->was_x, near ? victim->y : victim->was_y, agent.x, agent.y) <= agent.sight) {
            return raw_regard_for(agent, *victim) <= -foe_level(agent) ? 1.0 : -1.0;
        }
    }
    return raw_regard_for(agent, other);
}

double Simulation::raw_regard_for(const Bitzkey& agent, const Bitzkey& other) const {
    for (const Acquaintance& known : agent.known) {
        if (known.identifier == other.identifier) return known.regard;
    }
    if (const auto held = inherited(agent, other)) return held->regard;
    const Faction* faction = faction_of(agent, other);
    return faction ? faction->regard : 0.0;
}

std::optional<Acquaintance> Simulation::inherited(const Bitzkey& agent, const Bitzkey& other) const {
    if (INHERITED_REGARD <= 0 || (other.mother < 0 && other.father < 0)) return std::nullopt;
    Acquaintance held{other.identifier, 0.0, turn_};
    int parents = 0;
    for (const Acquaintance& known : agent.known) {
        if (known.identifier != other.mother && known.identifier != other.father) continue;
        held.regard += known.regard;
        held.danger += known.danger;
        held.skill += known.skill;
        ++parents;
    }
    if (parents == 0) return std::nullopt;
    const double share = INHERITED_REGARD / parents;
    held.regard *= share;
    held.danger *= share;
    held.skill *= share;
    return held;
}

const Faction* Simulation::faction_of(const Bitzkey& agent, const Bitzkey& other) {
    for (const Faction& faction : agent.factions) {
        if (colour_difference(faction.ring, body_word(other.dna)) <= FACTION_WIDTH) return &faction;
    }
    return nullptr;
}

void Simulation::note_faction(Bitzkey& agent, const Bitzkey& other, double deed, double weight, DeedKind kind, bool regarded) {
    std::vector<Faction>& factions = agent.factions;
    const auto least = [](const Faction& a, const Faction& b) { return least_impact(a, b); };
    while (static_cast<int>(factions.size()) > std::max(0, FACTIONS)) factions.erase(std::min_element(factions.begin(), factions.end(), least));
    if (FACTIONS <= 0 || FACTION_SHARE <= 0) return;
    if (Faction* found = const_cast<Faction*>(faction_of(agent, other))) {
        if (regarded) found->regard += REGARD_LEARNING * weight * FACTION_SHARE * (deed - found->regard);
        note_reputation(*found, kind, REGARD_LEARNING * weight * FACTION_SHARE);
        found->last = turn_;
        return;
    }
    if (static_cast<int>(factions.size()) >= FACTIONS) factions.erase(std::min_element(factions.begin(), factions.end(), least));
    factions.push_back(Faction{body_word(other.dna), regarded ? deed * weight * FACTION_SHARE : 0.0, turn_});
    note_reputation(factions.back(), kind, weight * FACTION_SHARE);
}

double Simulation::harm_felt(const Bitzkey& agent, double regard) const {
    if (regard <= -REGARD_STRONG) return -GRUDGE_JOY * regard * (0.5 + agent.feeling(Aggression));
    if (regard >= REGARD_STRONG) return -GRUDGE_JOY * regard * (0.5 + agent.feeling(Empathy));
    return 0.0;
}

double Simulation::help_felt(const Bitzkey& agent, double regard) const {
    return regard >= REGARD_STRONG ? FRIEND_JOY * regard * (0.5 + agent.feeling(Empathy)) : 0.0;
}

int Simulation::focus_last_turn(const Bitzkey& other) const {
    if (other.focus_turn == turn_ - 1) return other.focus;
    if (other.focus_turn == turn_) return other.prior_focus;  // it has chosen already this turn
    return -1;
}

int Simulation::kind_to(const Bitzkey& watcher, const Bitzkey& seen) const {
    if (seen.species == Species::Plant) return -1;
    if (preys_on(watcher, seen)) return FocusFood;
    if (preys_on(seen, watcher) || is_foe(watcher, seen)) return FocusDanger;
    if (seen.species == watcher.species) return FocusCompany;
    return -1;
}

bool Simulation::looks_at(const Bitzkey& watcher, const Bitzkey& seen) const {
    const int focus = focus_last_turn(watcher);
    if (focus < 0 || kind_to(watcher, seen) != focus) return false;
    // and it is the nearest of that kind to the watcher, within its sight
    const int steps = distance(seen.x, seen.y, watcher.x, watcher.y);
    for (const Bitzkey* other : around(watcher, std::min(steps, watcher.sight))) {
        if (other == &watcher || other == &seen || !other->alive()) continue;
        if (distance(other->x, other->y, watcher.x, watcher.y) < steps && kind_to(watcher, *other) == focus) return false;
    }
    return true;
}

void Simulation::tally_attack(const Bitzkey& agent, const Bitzkey& victim) {
    const double regard = regard_for(agent, victim);
    if (regard <= -REGARD_STRONG) ++regard_counts[BlowsEnemy];
    if (regard >= REGARD_STRONG) ++regard_counts[BlowsFriend];
    if (victim.species != agent.species) return;
    ++regard_counts[KinBlows];
    if (regard <= -REGARD_STRONG) ++regard_counts[KinBlowsEnemy];
    if (regard >= REGARD_STRONG) ++regard_counts[KinBlowsFriend];
    const auto census = [this, &agent] {
        for (const Bitzkey* other : around(agent, agent.sight)) {
            if (other == &agent || other->species != agent.species || !other->alive()) continue;
            const double seen = regard_for(agent, *other);
            ++regard_counts[KinInSight];
            if (seen <= -REGARD_STRONG) ++regard_counts[EnemiesInSight];
            if (seen >= REGARD_STRONG) ++regard_counts[FriendsInSight];
        }
    };
    if (!later(census)) census();
}

void Simulation::heed_words(Bitzkey& agent, Situation& s, const Senses& senses) {
    if (agent.close_turn == turn_) {  // sensed again this turn: as it was judged
        if (agent.judged_turn == turn_) s.word_reward = agent.word_reward;
        if (agent.name_judged_turn == turn_) s.word_reward += agent.name_reward;
        return;
    }
    std::array<double, OUTSIDE_SEEN> close{};
    for (int seen = 0; seen < OUTSIDE_SEEN; ++seen) close[static_cast<std::size_t>(seen)] = senses[OUTSIDE_SENSES[static_cast<std::size_t>(seen)]];
    const bool last = agent.close_turn == turn_ - 1;
    if (last && LEXICON_WORTH_RATE > 0) {  // how it felt last turn, after going nearer each thing or further the turn before
        const double rate = std::min(1.0, LEXICON_WORTH_RATE);
        for (std::size_t seen = 0; seen < close.size(); ++seen) {
            if (agent.moved[seen] > 0) agent.nearer_comfort[seen] += rate * (agent.last_comfort - agent.nearer_comfort[seen]);
            if (agent.moved[seen] < 0) agent.farther_comfort[seen] += rate * (agent.last_comfort - agent.farther_comfort[seen]);
        }
    }
    for (std::size_t seen = 0; seen < close.size(); ++seen) {
        agent.moved[seen] = !last ? 0 : close[seen] > agent.was_close[seen] ? 1 : close[seen] < agent.was_close[seen] ? -1 : 0;
    }
    if (last && agent.unknown_turn == turn_ - 1) {  // a call that was no word it knew: for the probe's chance alone
        agent.unknown_same = agent.unknown_deed >= 0 && agent.last_choice == agent.unknown_deed;
        agent.unknown_judged_turn = turn_;
    }
    if (last && agent.meant_turn == turn_ - 1 && (agent.meant_thing >= 0 || agent.meant_by_deed)) {  // a word heard last turn: heeded, and fittingly?
        agent.heeded = agent.acted_good = false;
        if (agent.meant_thing >= 0) {  // a thing meant: came nearer it, and as its life taught it
            const auto thing = static_cast<std::size_t>(agent.meant_thing);
            const double now = close[thing], then = agent.meant_close;
            const double worth = agent.nearer_comfort[thing] - agent.farther_comfort[thing];
            agent.heeded = now > then;
            agent.acted_good = (worth > 0 && now > then) || (worth < 0 && now < then);
        }
        agent.judged_by_deed = agent.meant_by_deed;
        agent.acted_same = agent.meant_deed >= 0 && agent.last_choice == agent.meant_deed;
        const double dutiful = agent.meant_liked && !agent.meant_for_other ? 1.0 + DUTY_FELT * (duty(agent) - 1.0) : 1.0;  // told by one it heeds
        agent.judged_for_me = agent.meant_for_me;
        agent.word_reward = LEXICON_HEED * agent.heeded + LEXICON_ACT * (agent.acted_good + dutiful * agent.acted_same);
        agent.judged_liked = agent.meant_liked;
        agent.judged_turn = turn_;
        agent.judged_thing = agent.meant_thing;
        agent.judged_deed = agent.meant_deed;
        s.word_reward = agent.word_reward;
        if (agent.heeded || agent.acted_same) s.answers[0] = agent.word_from;  // it did as told: an answer (see ANSWERED_JOY)
    }
    if (last && agent.called_turn == turn_ - 1 && agent.called_one >= 0) {  // a name heard last turn: nearer that one?
        agent.name_heeded = one_closeness(agent, agent.called_one, sight_now(agent)) > agent.called_close;
        agent.name_reward = LEXICON_HEED * agent.name_heeded;
        agent.name_judged_turn = turn_;
        s.word_reward += agent.name_reward;
        if (agent.name_heeded) s.answers[0] = agent.word_from;
    }
    agent.was_close = close;
    agent.close_turn = turn_;
}

int Simulation::lexicon_capacity(const Bitzkey& agent) {
    return LEXICON_SIZE <= 0 ? 0 : static_cast<int>(std::lround(LEXICON_SIZE * (1 + agent.mind[Intellect])));
}

int Simulation::concepts_capacity(const Bitzkey& agent) {
    return CONCEPTS_SIZE <= 0 ? 0 : static_cast<int>(std::lround(CONCEPTS_SIZE * (1 + agent.mind[Intellect])));
}

int Simulation::top_value_concept(const Bitzkey& agent) {
    int best = 0;
    for (int kind = 1; kind < VALUE_KINDS; ++kind) {
        if (agent.value(kind) > agent.value(best)) best = kind;
    }
    return PROJECT_AIMS + best;
}

int Simulation::concept_on_mind(const Bitzkey& agent) {
    return agent.project_aim >= 0 ? agent.project_aim : top_value_concept(agent);
}

std::optional<LexiconWord> Simulation::concept_word(Bitzkey& teller, int idea) {
    if (CONCEPTS_SIZE <= 0 || idea < 0) return std::nullopt;
    for (LexiconWord& word : teller.concepts) {
        if (word.thing == idea) {
            ++word.uses;
            return word;
        }
    }
    if (teller.call < FirstCall || teller.call_turn != turn_) return std::nullopt;  // none held, and silent: nothing to say
    const LexiconWord coined{teller.call, teller.sounds, idea, 1.0, 1};
    if (!take_concept(teller, coined, 1.0)) return std::nullopt;
    return coined;
}

bool Simulation::take_concept(Bitzkey& who, const LexiconWord& word, double regard, int voice) {
    const int room = concepts_capacity(who);
    if (room <= 0) return false;
    for (const LexiconWord& held : who.concepts) {
        if ((held.call == word.call && held.sounds == word.sounds && held.voice == voice) || held.thing == word.thing) return false;
    }
    if (static_cast<int>(who.concepts.size()) >= room) {  // full: it forgets the one used least
        auto least = std::min_element(who.concepts.begin(), who.concepts.end(), [](const LexiconWord& a, const LexiconWord& b) { return a.uses < b.uses; });
        who.concepts.erase(least);
    }
    who.concepts.push_back(LexiconWord{word.call, word.sounds, word.thing, regard, 0, voice});
    return true;
}

int Simulation::deeds_capacity(const Bitzkey& agent) {
    return DEEDS_SIZE <= 0 ? 0 : static_cast<int>(std::lround(DEEDS_SIZE * (1 + agent.mind[Intellect])));
}

int Simulation::names_capacity(const Bitzkey& agent) {
    return NAMES_SIZE <= 0 ? 0 : static_cast<int>(std::lround(NAMES_SIZE * (1 + agent.mind[Intellect])));
}

double Simulation::one_closeness(const Bitzkey& agent, int one, int sight) const {
    const Bitzkey* other = one >= 0 ? find_agent(one) : nullptr;
    if (!other || !other->alive() || distance(other->x, other->y, agent.x, agent.y) > sight || !in_view(agent, other->x, other->y)) return 0.0;
    return closeness(agent, cell_of(other), sight);
}

int Simulation::one_to_point_at(const Bitzkey& agent, int prefer) const {
    const int sight = sight_now(agent);
    if (prefer >= 0) {
        const Bitzkey* other = find_agent(prefer);
        if (other && other->alive() && other != &agent && distance(other->x, other->y, agent.x, agent.y) <= sight && in_view(agent, other->x, other->y)) return prefer;
    }
    const Bitzkey* named = nullptr;
    const Bitzkey* kind = nullptr;
    int named_at = sight + 1, kind_at = sight + 1;
    for (const Bitzkey* other : around(agent, sight)) {
        if (other == &agent || !other->alive()) continue;
        const int away = distance(other->x, other->y, agent.x, agent.y);
        if (away > sight) continue;
        if (away < named_at && std::any_of(agent.names.begin(), agent.names.end(), [&](const LexiconWord& name) { return name.thing == other->identifier; })) {
            named = other;
            named_at = away;
        }
        if (away < kind_at && other->species == agent.species) {
            kind = other;
            kind_at = away;
        }
    }
    return named ? named->identifier : kind ? kind->identifier : -1;
}

void Simulation::name_at_birth(Bitzkey& child, Bitzkey& mother) {
    if (NAMES_SIZE <= 0) return;
    const auto taken = [&](int call, const std::array<int, MAX_SOUNDS - 1>& sounds) {
        if (mother.own_call == call && mother.own_sounds == sounds) return true;
        return std::any_of(mother.names.begin(), mother.names.end(), [&](const LexiconWord& name) { return name.call == call && name.sounds == sounds; });
    };
    int call = mother.last_call;
    std::array<int, MAX_SOUNDS - 1> sounds = mother.last_sounds;
    if (call < FirstCall || taken(call, sounds)) {  // another, by chance among every word of up to three sounds, the first free
        constexpr int WORDS = CALL_COUNT * (1 + CALL_COUNT + CALL_COUNT * CALL_COUNT);
        const int start = std::min(WORDS - 1, static_cast<int>(whim(child.identifier ^ 0x4E414D, turn_) * WORDS));
        call = -1;
        for (int step = 0; step < WORDS && call < 0; ++step) {
            const int word = (start + step) % WORDS, rest = word / CALL_COUNT;
            const std::array<int, MAX_SOUNDS - 1> tried = rest == 0 ? std::array<int, MAX_SOUNDS - 1>{-1, -1}
                                                        : rest <= CALL_COUNT ? std::array<int, MAX_SOUNDS - 1>{rest - 1, -1}
                                                                             : std::array<int, MAX_SOUNDS - 1>{(rest - 1 - CALL_COUNT) / CALL_COUNT, (rest - 1 - CALL_COUNT) % CALL_COUNT};
            if (!taken(FirstCall + word % CALL_COUNT, tried)) {
                call = FirstCall + word % CALL_COUNT;
                sounds = tried;
            }
        }
        if (call < 0) return;
    }
    child.own_call = call;
    child.own_sounds = sounds;
    accord(mother, child, call, sounds, PointOne, false, child.identifier);
    ++name_tally_[static_cast<std::size_t>(child.species)].named_at_birth;
    for (Bitzkey* other : around(mother, MAX_SIGHT)) {  // family in sight learn it
        if (other == &mother || other == &child || !other->alive() || !family(*other, child)) continue;
        if (distance(other->x, other->y, mother.x, mother.y) > other->sight) continue;
        accord(*other, mother, call, sounds, PointOne, true, child.identifier);
    }
}

void Simulation::accord(Bitzkey& who, const Bitzkey& teacher, int call, const std::array<int, MAX_SOUNDS - 1>& sounds, int thing, bool witnessed, int one) {
    const bool naming = thing == PointOne;  // a name: its thing the one named
    const bool deed = thing == PointSelf;   // a deed-word: its thing the deed
    if (naming || deed) thing = one;
    const int room = naming ? names_capacity(who) : deed ? deeds_capacity(who) : lexicon_capacity(who);
    if (room <= 0 || call < FirstCall || thing < 0 || (!naming && thing >= (deed ? ACTION_COUNT : OUTSIDE_SEEN)) || &who == &teacher || !who.alive()) return;
    std::vector<LexiconWord>& lexicon = naming ? who.names : deed ? who.deeds : who.lexicon;
    LexiconTally& tally = (naming ? name_tally_ : deed ? deed_tally_ : lexicon_tally_)[static_cast<std::size_t>(who.species)];
    const bool kin = family(who, teacher);
    double regard = regard_for(who, teacher);
    if (kin) regard = std::max(regard, LEXICON_FAMILY);
    bool friendly = kin;  // a friend: one it knows and regards well
    for (const Acquaintance& known : who.known) friendly = friendly || (known.identifier == teacher.identifier && known.regard > 0);
    double held = -2.0;
    bool clash = false;
    const int voice = heard_voice(who, teacher);  // as the teacher said it, in its voice
    for (LexiconWord& word : lexicon) {
        const bool same_word = word.call == call && word.sounds == sounds && word.voice == voice;
        if (same_word && word.thing == thing) {  // as it held it: held the more surely
            word.regard = std::max(word.regard, regard);
            ++word.uses;
            ++tally.confirmed;
            return;
        }
        if (same_word || word.thing == thing) {
            clash = true;
            held = std::max(held, word.regard);
        }
    }
    if (clash) {  // only a friend or family member regarded more than whoever settled it changes its mind
        if (!friendly || regard <= held) {
            ++tally.refused;
            return;
        }
        std::erase_if(lexicon, [&](const LexiconWord& word) { return (word.call == call && word.sounds == sounds && word.voice == voice) || word.thing == thing; });
        ++tally.overridden;
    }
    while (static_cast<int>(lexicon.size()) >= room) {  // full: a name of the dead first, else the word used least, is forgotten
        if (naming) {
            const auto dead = std::find_if(lexicon.begin(), lexicon.end(), [&](const LexiconWord& name) {
                const Bitzkey* named = find_agent(name.thing);
                return !named || !named->alive();
            });
            if (dead != lexicon.end()) {
                lexicon.erase(dead);
                continue;
            }
        }
        lexicon.erase(std::min_element(lexicon.begin(), lexicon.end(),
                                           [](const LexiconWord& a, const LexiconWord& b) { return a.uses < b.uses; }));
    }
    lexicon.push_back(LexiconWord{call, sounds, thing, regard, 0, voice});
    ++(witnessed ? tally.witnessed : tally.agreed);
}

void Simulation::witness_word(const Bitzkey& learner, const Bitzkey& speaker, int call, const std::array<int, MAX_SOUNDS - 1>& sounds, int thing, int one) {
    // Those of the learner's kind who see a word agreed take it up, as taught by the one whose word it was.
    if ((thing == PointOne ? NAMES_SIZE : thing == PointSelf ? DEEDS_SIZE : LEXICON_SIZE) <= 0 || LEXICON_WITNESS <= 0) return;
    for (Bitzkey* other : around(learner, MAX_SIGHT)) {
        if (other == &learner || other == &speaker || !other->alive() || other->species != learner.species) continue;
        if (distance(other->x, other->y, learner.x, learner.y) > other->sight) continue;
        if (whim(other->identifier ^ 0x57495453, turn_) >= LEXICON_WITNESS) continue;
        accord(*other, speaker, call, sounds, thing, true, one);
    }
}

void Simulation::inherit_words(Bitzkey& child, const Bitzkey& parent) {
    if (NAMES_SIZE > 0 && LEXICON_INHERIT > 0 && !parent.names.empty()) {  // and its names, alike, of the living
        std::vector<const LexiconWord*> names;
        for (const LexiconWord& name : parent.names) {
            const Bitzkey* named = find_agent(name.thing);
            if (named && named->alive() && named != &child) names.push_back(&name);
        }
        std::stable_sort(names.begin(), names.end(), [](const LexiconWord* a, const LexiconWord* b) { return a->uses > b->uses; });
        const auto count = static_cast<std::size_t>(std::lround(LEXICON_INHERIT * static_cast<double>(names.size())));
        const int room = names_capacity(child);
        for (std::size_t at = 0; at < std::min(count, names.size()); ++at) {
            const LexiconWord& name = *names[at];
            if (static_cast<int>(child.names.size()) >= room) break;
            const bool clash = std::any_of(child.names.begin(), child.names.end(), [&](const LexiconWord& held) {
                return (held.call == name.call && held.sounds == name.sounds && held.voice == name.voice) || held.thing == name.thing;
            });
            if (clash) continue;
            child.names.push_back(LexiconWord{name.call, name.sounds, name.thing, LEXICON_FAMILY, 0, name.voice});
            ++name_tally_[static_cast<std::size_t>(child.species)].inherited;
        }
    }
    if (DEEDS_SIZE > 0 && LEXICON_INHERIT > 0 && !parent.deeds.empty()) {  // and its deed-words, alike
        std::vector<const LexiconWord*> deeds;
        for (const LexiconWord& word : parent.deeds) deeds.push_back(&word);
        std::stable_sort(deeds.begin(), deeds.end(), [](const LexiconWord* a, const LexiconWord* b) { return a->uses > b->uses; });
        const auto count = static_cast<std::size_t>(std::lround(LEXICON_INHERIT * static_cast<double>(deeds.size())));
        const int room = deeds_capacity(child);
        for (std::size_t at = 0; at < std::min(count, deeds.size()); ++at) {
            const LexiconWord& word = *deeds[at];
            if (static_cast<int>(child.deeds.size()) >= room) break;
            const bool clash = std::any_of(child.deeds.begin(), child.deeds.end(), [&](const LexiconWord& held) {
                return (held.call == word.call && held.sounds == word.sounds && held.voice == word.voice) || held.thing == word.thing;
            });
            if (clash) continue;
            child.deeds.push_back(LexiconWord{word.call, word.sounds, word.thing, LEXICON_FAMILY, 0, word.voice});
            ++deed_tally_[static_cast<std::size_t>(child.species)].inherited;
        }
    }
    if (CONCEPTS_SIZE > 0 && LEXICON_INHERIT > 0 && !parent.concepts.empty()) {  // and its concept-words, alike
        std::vector<const LexiconWord*> ideas;
        for (const LexiconWord& word : parent.concepts) ideas.push_back(&word);
        std::stable_sort(ideas.begin(), ideas.end(), [](const LexiconWord* a, const LexiconWord* b) { return a->uses > b->uses; });
        const auto count = static_cast<std::size_t>(std::lround(LEXICON_INHERIT * static_cast<double>(ideas.size())));
        for (std::size_t at = 0; at < std::min(count, ideas.size()); ++at) {
            if (static_cast<int>(child.concepts.size()) >= concepts_capacity(child)) break;
            take_concept(child, *ideas[at], LEXICON_FAMILY, ideas[at]->voice);
        }
    }
    if (LEXICON_SIZE <= 0 || LEXICON_INHERIT <= 0 || parent.lexicon.empty()) return;
    std::vector<const LexiconWord*> words;
    for (const LexiconWord& word : parent.lexicon) words.push_back(&word);
    std::stable_sort(words.begin(), words.end(), [](const LexiconWord* a, const LexiconWord* b) { return a->uses > b->uses; });
    const auto count = static_cast<std::size_t>(std::lround(LEXICON_INHERIT * static_cast<double>(words.size())));
    const int room = lexicon_capacity(child);
    for (std::size_t at = 0; at < std::min(count, words.size()); ++at) {
        const LexiconWord& word = *words[at];
        if (static_cast<int>(child.lexicon.size()) >= room) break;
        const bool clash = std::any_of(child.lexicon.begin(), child.lexicon.end(), [&](const LexiconWord& held) {
            return (held.call == word.call && held.sounds == word.sounds && held.voice == word.voice) || held.thing == word.thing;
        });
        if (clash) continue;
        child.lexicon.push_back(LexiconWord{word.call, word.sounds, word.thing, LEXICON_FAMILY, 0, word.voice});
        ++lexicon_tally_[static_cast<std::size_t>(child.species)].inherited;
    }
}

bool Simulation::family(const Bitzkey& one, const Bitzkey& other) {
    const auto parent = [](const Bitzkey& child, const Bitzkey& of) { return child.mother == of.identifier || child.father == of.identifier; };
    return parent(one, other) || parent(other, one) || (one.mother >= 0 && one.mother == other.mother) || (one.father >= 0 && one.father == other.father);
}

void Simulation::culture_seen(Bitzkey& seer, const Bitzkey& doer, Culture culture) {
    if (CULTURE_REGARD <= 0 || seer.species != doer.species) return;
    const Culture esteemed = seer.species == Species::Predator ? VictoryCulture : seer.species == Species::Omnivore ? CraftCulture
                           : seer.species == Species::Grazer ? SowingCulture : NoCulture;
    if (culture != esteemed) return;
    const bool close = family(seer, doer) || (seer.species == Species::Predator && herd_mate(seer, doer));
    note_deed(seer, doer, 1.0, CULTURE_REGARD * (close ? 2.0 : 1.0), PlainDeed, true);
}

void Simulation::deed_seen(const Bitzkey& doer, double deed, const Bitzkey* target, DeedKind kind, int craft, Culture culture) {
    if (WITNESS_SHARE <= 0 && CULTURE_REGARD <= 0) return;
    if (acting_) {  // its witnesses may lie in other tiles
        acting_->deeds_seen.emplace_back(&doer, deed, target, kind, craft, culture);
        return;
    }
    const SeenDeed seen{&doer, deed, target, kind, craft, culture};
    if (batching_deeds_) {
        seen_deeds_.push_back(seen);
        return;
    }
    for (Bitzkey* other : around(doer, doer.sight)) {
        if (other == &doer || other == target || !other->alive() || !other->brain) continue;
        if (distance(other->x, other->y, doer.x, doer.y) > other->sight) continue;
        witness_deed(*other, seen);
    }
}

thread_local std::vector<Simulation::NotedFirst>* Simulation::noting_firsts_ = nullptr;
thread_local std::size_t Simulation::noting_order_ = 0;

void Simulation::witness_deeds() {
    // Each deed's witnesses found side by side, then each witness takes in what it saw in the order done, on its own core:
    // a witness changes only itself. Firsts it notes are kept and written in the order the deeds were done.
    batching_deeds_ = false;
    if (seen_deeds_.empty()) return;
    // Each witness with its place in agents_ (kept in identifier order), so the pairs are laid out by witness, in
    // identifier order, by counting, and within a witness in the order the deeds were done.
    std::vector<std::vector<std::pair<Bitzkey*, std::size_t>>> seers(seen_deeds_.size());
    std::vector<std::size_t> order(seen_deeds_.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::for_each(std::execution::par, order.begin(), order.end(), [&](std::size_t index) {
        const SeenDeed& seen = seen_deeds_[index];
        for (Bitzkey* other : around(*seen.doer, seen.doer->sight)) {
            if (other == seen.doer || other == seen.target || !other->alive() || !other->brain) continue;
            if (distance(other->x, other->y, seen.doer->x, seen.doer->y) > other->sight) continue;
            const auto found = std::lower_bound(agents_.begin(), agents_.end(), other->identifier,
                                                [](const std::unique_ptr<Bitzkey>& agent, int id) { return agent->identifier < id; });
            seers[index].emplace_back(other, static_cast<std::size_t>(found - agents_.begin()));
        }
    });
    std::vector<std::size_t> counts(agents_.size() + 1, 0);
    for (const auto& some : seers) {
        for (const auto& [other, place] : some) ++counts[place + 1];
    }
    for (std::size_t place = 0; place < agents_.size(); ++place) counts[place + 1] += counts[place];  // now each witness's first pair
    std::vector<std::pair<std::size_t, std::size_t>> runs;  // each witness's pairs, [from, to)
    for (std::size_t place = 0; place < agents_.size(); ++place) {
        if (counts[place + 1] > counts[place]) runs.emplace_back(counts[place], counts[place + 1]);
    }
    std::vector<std::pair<Bitzkey*, std::size_t>> pairs(counts.back());  // (witness, deed), by witness and then the order done
    std::vector<std::size_t> next(counts.begin(), counts.end() - 1);
    for (std::size_t index = 0; index < seers.size(); ++index) {
        for (const auto& [other, place] : seers[index]) pairs[next[place]++] = {other, index};
    }
    std::vector<std::vector<NotedFirst>> firsts(runs.size());
    std::vector<std::size_t> each(runs.size());
    std::iota(each.begin(), each.end(), std::size_t{0});
    std::for_each(std::execution::par, each.begin(), each.end(), [&](std::size_t run) {
        noting_firsts_ = &firsts[run];
        for (std::size_t at = runs[run].first; at < runs[run].second; ++at) {
            noting_order_ = pairs[at].second;
            witness_deed(*pairs[at].first, seen_deeds_[pairs[at].second]);
        }
        noting_firsts_ = nullptr;
    });
    std::vector<NotedFirst> noted;
    for (auto& some : firsts) std::move(some.begin(), some.end(), std::back_inserter(noted));
    std::stable_sort(noted.begin(), noted.end(), [](const NotedFirst& a, const NotedFirst& b) { return a.order < b.order; });
    for (const NotedFirst& first : noted) note_first(first.event, first.species, first.who, first.craft);
    seen_deeds_.clear();
}

void Simulation::witness_deed(Bitzkey& other, const SeenDeed& seen) {
    const auto& [doer_ptr, deed, target, kind, craft, culture] = seen;
    const Bitzkey& doer = *doer_ptr;
    if (kind == TrespassDeed) {  // one of the land's own, in its own land, thinks the worse of it (see trespass)
        const LandClaims* land = claims_at(doer.x, doer.y);
        if (land && other.realm != doer.realm && claims(*land, other.realm) && in_own_land(other)) note_deed(other, doer, -1.0, deed, PlainDeed, true);
        return;
    }
    // Eavesdropping: how one it holds a friend treats another, well or ill, colours its own view of that other, as
    // much as it regards the friend. Nothing is told; it is seen.
    if (target && EAVESDROP_SHARE > 0 && target->alive() && target->species != Species::Plant) {
        const double treated = kind == VictoryDeed || kind == TheftDeed ? -1.0 : kind == CultureDeed || kind == GarbDeed || kind == LieDeed || kind == MarkDeed ? 0.0
                               : deed > 0 ? 1.0 : deed < 0 ? -1.0 : 0.0;
        if (treated != 0) {  // its trust in the doer, looked up only when there is something to colour
            const double trust = regard_for(other, doer);
            if (trust > 0) note_deed(other, *target, treated, EAVESDROP_SHARE * trust, PlainDeed, true);
        }
    }
    if (culture != NoCulture || kind == VictoryDeed) culture_seen(other, doer, kind == VictoryDeed ? VictoryCulture : culture);
    if (kind == CultureDeed) return;
    if (kind == HelpDeed) {  // useful help seen: the helper esteemed, and a share of its joy (see HELP_WITNESS)
        note_deed(other, doer, 1.0, WITNESS_SHARE, PlainDeed, true);
        if (HELP_WITNESS > 0 && HELPING_JOY > 0) other.reward += HELP_WITNESS * HELPING_JOY * other.feeling(Sociability) * other.value(HelpValue);
        return;
    }
    if (kind == TitleDeed) {  // a titled leader, esteemed by all who see it and hold it no foe
        if (!is_foe(other, doer)) note_deed(other, doer, 1.0, deed, PlainDeed, true);
        return;
    }
    if (kind == GarbDeed || kind == LieDeed) {
        garb_seen(other, doer, deed, kind == LieDeed);
        return;
    }
    if (kind == MarkDeed) {
        mark_seen(other, doer, deed);
        return;
    }
    if (kind == VictoryDeed) {  // for a friend's, against a foe's, and the more over a foe
        if (is_friend(other, doer)) note_deed(other, doer, 1.0, VICTORY_REGARD, PlainDeed, true);
        else if (is_foe(other, doer)) note_deed(other, doer, -1.0, VICTORY_REGARD, PlainDeed, true);
        if (target && is_foe(other, *target)) note_deed(other, doer, 1.0, FOE_DEFEAT_REGARD, PlainDeed, true);
        return;
    }
    if (kind == CowardDeed) {
        if (is_friend(other, doer) || is_foe(other, doer)) note_deed(other, doer, -1.0, COWARD_DISREGARD, PlainDeed, true);
        return;
    }
    if (kind == TheftDeed) {  // a wrong, unless done to a foe
        note_deed(other, doer, target && is_foe(other, *target) ? 1.0 : -1.0, THEFT_DISREGARD, PlainDeed, true);
        return;
    }
    const bool wronged = deed >= 0 || !target || other.species == target->species;  // a hunt is no wrong to a stranger, yet shows its danger
    note_deed(other, doer, deed, WITNESS_SHARE, kind, wronged);
    if (kind == SkillDeed && SKILL_WITNESS > WITNESS_SHARE) note_deed(other, doer, 0.0, SKILL_WITNESS - WITNESS_SHARE, kind, false);  // the rest, on skill alone
    if (craft >= 0 && !(other.crafts >> craft & 1) && same_kind(other, doer) && !is_foe(other, doer) &&
        whim(other.identifier * 31 + seen.doer->identifier * 7 + craft, turn_) < WATCH_LEARNING) {  // a craft watched done by one of its kind it holds no foe, learnt from the watching
        other.crafts |= 1 << craft;
        other.craft_source[static_cast<std::size_t>(craft)] = 4;
        note_first("watched", other.species, other.identifier, ACTIONS[static_cast<std::size_t>(MakeBoneAxe + craft)]);
    }
}

void Simulation::garb_seen(Bitzkey& seer, const Bitzkey& wearer, double garb, bool lie) {
    const auto find = [&] {
        return std::find_if(seer.known.begin(), seer.known.end(), [&](const Acquaintance& one) { return one.identifier == wearer.identifier; });
    };
    auto found = find();
    if (lie) {  // what its garb won, lost, and as much again as disregard
        if (found == seer.known.end() || found->garb <= 0) return;
        found->regard = std::max(-1.0, found->regard - (1 + LIE_DISREGARD) * found->garb);
        found->garb = 0.0;
        found->liar = true;
        note_first("caught_lying", wearer.species, wearer.identifier);
        return;
    }
    if (found != seer.known.end() && found->liar) return;  // a liar's garb wins nothing
    const double before = found != seer.known.end() ? found->regard : 0.0;
    note_deed(seer, wearer, garb, GARB_REGARD, PlainDeed, true);
    found = find();
    if (found != seer.known.end()) found->garb += found->regard - before;
}

void Simulation::mark_seen(Bitzkey& seer, const Bitzkey& bearer, double worth) {
    if (!is_foe(seer, bearer)) {
        note_deed(seer, bearer, worth, MARK_REGARD, PlainDeed, true);
        return;
    }
    note_deed(seer, bearer, 0.0, MARK_REGARD * worth, HarmDeed, false);  // a foe's mark: the more dangerous, and dreaded
    seer.reward -= MARK_DREAD * worth * (0.5 + seer.fearfulness());
}

void Simulation::earn_mark(Bitzkey& victor, const Bitzkey& defeated) {
    if (victor.species == Species::Plant) return;
    const int earned = defeated.species == Species::Predator ? PrestigeMark : defeated.species == Species::Omnivore ? WarriorMark : NoMark;
    if (earned <= victor.mark) return;
    victor.mark = earned;
    note_first(earned == PrestigeMark ? "mark_of_prestige" : "mark_of_the_warrior", victor.species, victor.identifier);
}

const LandClaims* Simulation::claims_at(int x, int y) const {
    if (lands_.empty() || !in_bounds(x, y)) return nullptr;
    return &lands_[static_cast<std::size_t>(y / land_patch_ * land_columns_ + x / land_patch_)];
}

bool Simulation::in_own_land(const Bitzkey& agent) const {
    const LandClaims* land = agent.realm >= 0 ? claims_at(agent.x, agent.y) : nullptr;
    return land && claims(*land, agent.realm);
}

bool Simulation::trespassing(const Bitzkey& agent) const {
    if (agent.species == Species::Plant) return false;
    const LandClaims* land = claims_at(agent.x, agent.y);
    if (!land) return false;
    return std::any_of(land->begin(), land->end(),
                       [&](const Claim& claim) { return claim.realm >= 0 && claim.realm != agent.realm && !welcomed(claim.realm, agent.realm); });
}

std::optional<double> Simulation::view_of_realm(const Bitzkey& agent, int realm) const {
    const auto found = realms_.find(realm);
    if (found == realms_.end()) return std::nullopt;
    for (const Faction& faction : agent.factions) {
        if (colour_difference(faction.ring, found->second.ring) <= FACTION_WIDTH) return faction.regard;
    }
    return std::nullopt;
}

void Simulation::count_welcomes() {
    // For each owner of land, the groups standing in it, and what the owner's members think of each, on average.
    welcome_.clear();
    if (WELCOME_LEVEL > 1) return;
    std::map<int, std::set<int>> visiting;  // owner: the groups of those standing in its land
    for (const auto& agent : agents_) {
        if (!agent->alive() || agent->realm < 0 || agent->species == Species::Plant) continue;
        if (const LandClaims* land = claims_at(agent->x, agent->y)) {
            for (const Claim& claim : *land) {
                if (claim.realm >= 0 && claim.realm != agent->realm) visiting[claim.realm].insert(agent->realm);
            }
        }
    }
    std::map<std::pair<int, int>, std::pair<double, int>> views;  // (owner, guest): regard summed, views held
    for (const auto& agent : agents_) {
        const auto guests = agent->alive() ? visiting.find(agent->realm) : visiting.end();
        if (guests == visiting.end()) continue;
        for (const int guest : guests->second) {
            if (const std::optional<double> view = view_of_realm(*agent, guest)) {
                auto& [sum, count] = views[{agent->realm, guest}];
                sum += *view;
                ++count;
            }
        }
    }
    for (const auto& [pair, held] : views) {
        if (held.second > 0 && held.first / held.second >= WELCOME_LEVEL) welcome_.insert(pair);
    }
}

int Simulation::war_standing(int realm, int enemy) const {
    if (realm < 0) return 0;
    int standing = 0;
    for (const War& war : wars_) {
        if ((war.first != realm && war.second != realm) || (enemy >= 0 && war.first != enemy && war.second != enemy)) continue;
        const int ours = war.first == realm ? war.first_kills : war.second_kills;
        const int theirs = war.first == realm ? war.second_kills : war.first_kills;
        if (ours + theirs < std::max(1, WAR_KILLS)) continue;
        if (3 * ours >= 2 * (ours + theirs)) standing += 1;
        else if (3 * ours <= ours + theirs) standing -= 1;
    }
    return std::clamp(standing, -1, 1);
}

bool Simulation::drives_out(const Bitzkey& hunter, const Bitzkey& other) const {
    if ((hunter.species != Species::Omnivore && hunter.species != Species::Predator) || other.species == Species::Plant) return false;
    if (hunter.realm < 0 || other.realm == hunter.realm || other.guarded || !within_reach(hunter, other)) return false;
    const LandClaims* there = claims_at(other.x, other.y);
    return there && claims(*there, hunter.realm) && in_own_land(hunter) && !welcomed(hunter.realm, other.realm) && is_foe(hunter, other);
}

void Simulation::trespass(Bitzkey& agent) {
    if (!trespassing(agent)) {
        agent.trespass = 0;
        return;
    }
    agent.trespass += 1;
    if (TRESPASS_REGARD <= 0) return;
    const LandClaims& land = *claims_at(agent.x, agent.y);
    const double weight = std::min(1.0, TRESPASS_REGARD * std::pow(1 + TRESPASS_GROWTH, agent.trespass - 1));  // compounding
    if (ActingTile* tile = acting_) {  // its witnesses lie beyond its tile: seen with the turn's other deeds, on every core
        tile->deeds_seen.emplace_back(&agent, weight, nullptr, TrespassDeed, -1, NoCulture);
        return;
    }
    for (Bitzkey* other : around(agent, agent.sight)) {  // witnesses within both's sight, as of any deed
        if (other == &agent || !other->alive() || !other->brain || other->realm == agent.realm || !claims(land, other->realm)) continue;
        if (distance(other->x, other->y, agent.x, agent.y) > other->sight || !in_own_land(*other)) continue;
        note_deed(*other, agent, -1.0, weight, PlainDeed, true);
    }
}

void Simulation::tally_war(const Bitzkey& killer, const Bitzkey& victim) {
    if (killer.realm < 0 || victim.realm < 0 || killer.realm == victim.realm) return;
    for (War& war : wars_) {
        if (war.first == killer.realm && war.second == victim.realm) war.first_kills += 1;
        else if (war.second == killer.realm && war.first == victim.realm) war.second_kills += 1;
    }
}

void Simulation::index_realm_patches() {
    for (auto& [identifier, realm] : realms_) realm.patches.clear();
    for (std::size_t patch = 0; patch < lands_.size(); ++patch) {
        for (const Claim& claim : lands_[patch]) {
            if (const auto found = realms_.find(claim.realm); claim.realm >= 0 && found != realms_.end()) found->second.patches.push_back(static_cast<int>(patch));
        }
    }
}

void Simulation::pay_callers(Bitzkey& listener, const Situation& now, std::map<int, int>& paid) {
    // What came of the call it heard last time: an escape, or a meal when hungry.
    if (listener.heard_from >= 0 && listener.heard_turn == turn_ - 1 && (CALL_PAYOFF > 0 || HEEDED_REGARD > 0)) {
        const bool escaped = listener.heard_danger && listener.struck_turn < listener.heard_turn;
        const bool fed = listener.heard_hunger >= 50 && listener.hunger < listener.heard_hunger;
        Bitzkey* caller = escaped || fed ? find_agent(listener.heard_from) : nullptr;
        if (caller && caller->alive() && paid[caller->identifier] < CALL_PAYOFFS_A_TURN) {
            ++paid[caller->identifier];
            caller->reward += CALL_PAYOFF * (0.5 + std::max(caller->feeling(Empathy), caller->feeling(Sociability)));
            note_deed(listener, *caller, 1.0, HEEDED_REGARD, PlainDeed, true);
            ++call_payoffs_[static_cast<std::size_t>(caller->species)][static_cast<std::size_t>(listener.heard_call - FirstCall)][escaped ? 0 : 1];
            note_first("a_call_helped", caller->species, caller->identifier);
        }
    }
    if (now.loudest_from >= 0) {  // a call to answer, within a day
        listener.answer_to = now.loudest_from;
        listener.answer_call = now.loudest_call;
        listener.answer_turn = turn_;
    }
    listener.heard_from = now.heard_from;  // and what it hears now, to judge next time
    listener.heard_call = now.heard_call;
    listener.heard_turn = turn_;
    listener.heard_hunger = listener.hunger;
    listener.heard_danger = now.hunter || now.threat;
}

double Simulation::ambition(const Bitzkey& agent, double regard, bool welcome) {
    // The hard (aggressive, dominant, fearless) would impose themselves on a foe's land; the soft (empathetic, sociable,
    // tolerant) are uneasy there, and at ease as guests of friends. Uninvited in a friend's land, all are uneasy.
    const double hard = (agent.feeling(Aggression) + agent.feeling(Dominance) + 1 - agent.feeling(Fear)) / 3;
    const double soft = (agent.feeling(Empathy) + agent.feeling(Sociability) + agent.feeling(Tolerance)) / 3;
    if (regard < 0) return welcome ? 0.0 : -regard * (2 * hard - soft);
    return welcome ? regard * 2 * soft : -regard;
}

int Simulation::lesson_for(const Bitzkey& tutor, const Bitzkey& pupil, int turn) {
    if (pupil.species != tutor.species || !pupil.brain) return -1;
    if (pupil.tutored_turn >= 0 && turn - pupil.tutored_turn < DAY_LENGTH) return -1;  // a lesson a day at most
    const auto mastered = [&](int craft) { return (tutor.crafts >> craft & 1) && tutor.craft_tries[static_cast<std::size_t>(craft)] >= CRAFT_TRIES; };
    for (int craft = 0; craft < CRAFT_COUNT; ++craft) {  // a recipe it lacks, of those the tutor has mastered
        if (mastered(craft) && !(pupil.crafts >> craft & 1)) return craft;
    }
    if (tutor.archery > pupil.archery + ARCHERY_WORTH_TEACHING) return CRAFT_COUNT;  // a better shot
    for (int craft = 0; craft < CRAFT_COUNT; ++craft) {  // a recipe it has not mastered
        if (mastered(craft) && pupil.craft_tries[static_cast<std::size_t>(craft)] < CRAFT_TRIES) return craft;
    }
    return -1;
}

void Simulation::tutor(Bitzkey& tutor, Bitzkey& pupil, int lesson) {
    if (!pupil.alive() || distance(pupil.x, pupil.y, tutor.x, tutor.y) > 1 || lesson < 0) {
        tutor.last_action = "lost its pupil";
        return;
    }
    tutor.hunger = std::min(100.0, tutor.hunger + TUTOR_COST);
    pupil.tutored_turn = turn_;
    teach_values(pupil, shown_values(tutor), family(pupil, tutor) ? 1.0 : std::clamp(regard_for(pupil, tutor), 0.0, 1.0));  // see VALUE_TEACH
    if (CONCEPTS_SIZE > 0 && (family(pupil, tutor) || regard_for(pupil, tutor) > 0)) {  // its word for the value it feels most (see CONCEPTS_SIZE)
        if (const auto word = concept_word(tutor, top_value_concept(tutor))) take_concept(pupil, *word, family(pupil, tutor) ? LEXICON_FAMILY : regard_for(pupil, tutor), heard_voice(pupil, tutor));
    }
    if (lesson == CRAFT_COUNT) {
        pupil.archery += TUTOR_PRACTICE * ARCHERY_LEARNING * (1 - pupil.archery);  // worth part of a shot
    } else {
        const auto craft = static_cast<std::size_t>(lesson);
        if (!(pupil.crafts >> lesson & 1)) {  // a recipe it lacked, now known
            pupil.crafts |= 1 << lesson;
            pupil.craft_source[craft] = 5;
            pupil.craft_chain[craft] = std::max(tutor.craft_chain[craft], tutor.craft_source[craft] >= 2 ? 1 : 0) + 1;
            note_first("tutored", pupil.species, pupil.identifier, ACTIONS[static_cast<std::size_t>(MakeBoneAxe + lesson)]);
        }
        if (rng().random() < TUTOR_PRACTICE) pupil.craft_tries[craft] = std::min(CRAFT_TRIES, pupil.craft_tries[craft] + 1);  // perhaps a try nearer mastery
    }
    tutor.last_action = "tutored";
    tutor.reward += TUTOR_JOY * (0.5 + tutor.feeling(Empathy)) + help_felt(tutor, regard_for(tutor, pupil));
    note_deed(pupil, tutor, TEACHING_DEED, 0.5, SkillDeed);  // half a teaching's goodwill
    deed_seen(tutor, 0.5 * TEACHING_DEED, &pupil, SkillDeed);
}

double Simulation::hit_chance(const Bitzkey& archer, int away) {
    const double steady = (archer.feeling(Patience) + archer.feeling(Intellect) + 1 - archer.feeling(Fear)) / 3;
    const double aimed = ARCHERY_LEAST + (1 - ARCHERY_LEAST) * (0.4 * steady + 0.6 * archer.archery);
    return aimed * (1 - 0.5 * std::min(1.0, static_cast<double>(away) / std::max(1, archer.sight)));  // half as likely at the edge of sight
}

void Simulation::shoot(Bitzkey& archer, Bitzkey& target, bool practice) {
    // An arrow flies, and is seen, further than a tile reaches: loosed once all have acted, if its archer still lives.
    if (later([this, &archer, &target, practice] {
            if (archer.alive()) shoot(archer, target, practice);
        })) {
        archer.last_action = "lost sight of its mark";  // unless it looses
        return;
    }
    const int away = distance(target.x, target.y, archer.x, archer.y);
    if (archer.bow_uses <= 0 || !target.alive() || away > archer.sight) {
        archer.last_action = "lost sight of its mark";
        return;
    }
    --archer.bow_uses;  // an arrow, and the bow the worse for it
    gear_seen(archer, BowDesire);  // a bow drawn, seen
    const bool hit = (practice || !safe_inside(target)) && rng().random() < hit_chance(archer, away);
    archer.archery += ARCHERY_LEARNING * (1 - archer.archery);  // every shot teaches
    if (!hit) {
        archer.last_action = practice ? "missed in practice" : "shot and missed";
        return;
    }
    archer.reward += ARCHERY_JOY * (0.5 + archer.archery);
    deed_seen(archer, ARCHERY_REGARD, nullptr, SkillDeed);  // all who see it think it the more skilled, and the better of it
    for (Bitzkey* other : around(archer, archer.sight)) {  // and those of its kind who see it learn a little of how
        if (other == &archer || !other->alive() || !same_kind(*other, archer) || is_foe(*other, archer)) continue;
        if (distance(other->x, other->y, archer.x, archer.y) > other->sight) continue;
        other->archery += WATCH_LEARNING * ARCHERY_LEARNING * (1 - other->archery);
    }
    if (practice) {
        archer.last_action = "hit the mark in practice";
        note_first("hit_in_practice", archer.species, archer.identifier);
        return;
    }
    // As hard as a carried stone strikes, whatever it wields.
    const double blow = damage(archer, target) / gear_force(archer) * STONE_FORCE * land_guard(target, archer);
    wear_armour(target);
    if (target.wearing()) gear_seen(target, ArmourDesire);
    target.health -= blow;
    archer.reward += harm_felt(archer, regard_for(archer, target));
    tally_attack(archer, target);
    archer.last_action = "shot and hit";
    note_first("shot_with_a_bow", archer.species, archer.identifier);
    experience(archer, Hit);
    const bool killed = !target.alive();
    archer.reward -= EMPATHY_PAIN * (killed ? 2 : 1) * archer.feeling(Empathy) * (same_kind(archer, target) ? 1.0 : OTHER_KIND);
    if (killed) {
        experience(archer, Kill);
        die(target, "killed", &archer, "shooting");
    } else {
        target.last_action = "wounded";
        struck(target, archer);
        experience(target, Wounded);
    }
}

bool Simulation::leader_in_sight(const Bitzkey& agent) const {
    if (agent.follows < 0) return false;
    const Bitzkey* leader = find_agent(agent.follows);
    if (leader && !in_reach(*leader)) {  // too far to look at while others act: as it stood, and was, when acting began
        return leader->was_alive && leader->leader && distance(leader->was_x, leader->was_y, agent.x, agent.y) <= agent.sight;
    }
    return leader && leader->alive() && leader->leader && distance(leader->x, leader->y, agent.x, agent.y) <= agent.sight;
}

void Simulation::recognise_leaders() {
    // Each counted as the standout of so many, now: recognised at LEADER_FOLLOWERS, kept until under half as many.
    std::unordered_map<int, int> held;
    for (const auto& agent : agents_) {
        if (agent->alive() && agent->standout >= 0 && !agent->emperor) ++held[agent->standout];  // an emperor follows none
    }
    leaders_ = 0;
    for (const auto& agent : agents_) {
        if (!agent->alive()) continue;
        const auto found = held.find(agent->identifier);
        agent->followers = found == held.end() ? 0 : found->second;
        const bool was = agent->leader;
        agent->leader = agent->emperor || (LEADER_FOLLOWERS > 0 && agent->species != Species::Plant && !agent->infant() &&
                                           agent->followers >= (was ? (LEADER_FOLLOWERS + 1) / 2 : LEADER_FOLLOWERS));  // an emperor for life
        if (agent->leader && !was) note_first("recognised_a_leader", agent->species, agent->identifier);
        leaders_ += agent->leader;
    }
    for (const auto& agent : agents_) {
        const Bitzkey* standout = agent->standout >= 0 ? find_agent(agent->standout) : nullptr;
        agent->follows = !agent->emperor && standout && standout->alive() && standout->leader ? standout->identifier : -1;
    }
    // Leaders who follow one another round a loop hold no rank over each other: none of them follows another.
    for (const auto& agent : agents_) {
        if (!agent->leader || agent->follows < 0) continue;
        std::vector<Bitzkey*> loop{agent.get()};
        for (Bitzkey* step = find_agent(agent->follows); step && step->leader && loop.size() <= 64; step = step->follows >= 0 ? find_agent(step->follows) : nullptr) {
            if (step == agent.get()) {
                for (Bitzkey* one : loop) one->follows = -1;
                break;
            }
            loop.push_back(step);
        }
    }
    // Ranks, afresh: a chief each leader, and one rank above the highest leader that follows it, by the longest chain
    // beneath it, up to king.
    std::unordered_map<int, std::vector<Bitzkey*>> under;
    for (const auto& agent : agents_) {
        agent->rank = 0;
        if (agent->alive() && agent->leader && agent->follows >= 0) under[agent->follows].push_back(agent.get());
    }
    std::unordered_map<int, int> ranked;
    const std::function<int(Bitzkey&)> rank_of = [&](Bitzkey& leader) {
        if (const auto known = ranked.find(leader.identifier); known != ranked.end()) return known->second;
        int rank = 1;
        if (const auto found = under.find(leader.identifier); found != under.end()) {
            for (Bitzkey* below : found->second) rank = std::max(rank, std::min(KING_RANK, rank_of(*below) + 1));
        }
        ranked[leader.identifier] = rank;
        return rank;
    };
    std::set<std::pair<int, int>> reigning;  // the colour groups (by species and group) with an emperor living
    for (const auto& agent : agents_) {
        if (!agent->alive() || !agent->leader) continue;
        agent->rank = agent->emperor ? EMPEROR_RANK : rank_of(*agent);
        if (agent->emperor) reigning.insert({static_cast<int>(agent->species), agent->realm});
    }
    for (const auto& agent : agents_) {  // the first king of a group with no emperor is crowned, and follows none
        if (!agent->alive() || agent->rank != KING_RANK || !reigning.insert({static_cast<int>(agent->species), agent->realm}).second) continue;
        agent->emperor = true;
        agent->rank = EMPEROR_RANK;
        agent->follows = -1;
    }
    for (const auto& agent : agents_) {
        if (agent->rank >= 2) note_first(std::string("first_") + std::string(TITLES[static_cast<std::size_t>(agent->rank)]), agent->species, agent->identifier);
    }
}

void Simulation::count_lands() {
    if (LAND_SIZE <= 0 || LAND_PATCH <= 0) {  // no lands: none claimed, no groups, no wars
        if (lands_.empty() && realms_.empty()) return;
        lands_.clear();
        realms_.clear();
        wars_.clear();
        for (const auto& agent : agents_) agent->realm = -1;
        return;
    }
    if (land_patch_ != LAND_PATCH || lands_.empty()) {  // a new size of square: all claims begin again
        land_patch_ = LAND_PATCH;
        land_columns_ = (width_ + land_patch_ - 1) / land_patch_;
        lands_.assign(static_cast<std::size_t>(land_columns_ * ((height_ + land_patch_ - 1) / land_patch_)), LandClaims{});
        wars_.clear();
    }
    // Each animal to its colour group: the one it was in while its colour stays within reach of it, else the nearest
    // of its species within reach, else a new one of its own colour.
    std::map<int, std::array<long long, 4>> sums;  // each group's members' colours, byte by byte, to take the mean of
    std::map<int, int> members;
    for (const auto& held : agents_) {
        Bitzkey& agent = *held;
        if (agent.species == Species::Plant || !agent.alive()) continue;
        const std::uint32_t ring = body_word(agent.dna);
        const auto fits = [&](const Realm& realm) { return realm.species == agent.species && colour_difference(realm.ring, ring) <= FACTION_WIDTH; };
        if (const auto found = realms_.find(agent.realm); found == realms_.end() || !fits(found->second)) {
            agent.realm = -1;
            double best = 2.0;
            for (const auto& [identifier, realm] : realms_) {
                const double apart = colour_difference(realm.ring, ring);
                if (fits(realm) && apart < best) {
                    best = apart;
                    agent.realm = identifier;
                }
            }
            if (agent.realm < 0) {
                agent.realm = next_realm_++;
                realms_[agent.realm] = Realm{agent.realm, agent.species, ring};
            }
        }
        members[agent.realm] += 1;
        auto& sum = sums[agent.realm];
        for (int byte = 0; byte < 4; ++byte) sum[static_cast<std::size_t>(byte)] += (ring >> (24 - 8 * byte)) & 0xFF;
    }
    for (auto at = realms_.begin(); at != realms_.end();) {  // a group with none left is gone; the rest take their mean colour
        const int count = members[at->first];
        if (count == 0) {
            at = realms_.erase(at);
            continue;
        }
        std::uint32_t ring = 0;
        for (int byte = 0; byte < 4; ++byte) ring |= static_cast<std::uint32_t>(sums[at->first][static_cast<std::size_t>(byte)] / count) << (24 - 8 * byte);
        at->second.ring = ring;
        at->second.members = count;
        ++at;
    }
    // Who stands in each square, by group.
    std::vector<std::map<int, int>> present(lands_.size());
    for (const auto& held : agents_) {
        const Bitzkey& agent = *held;
        if (agent.realm < 0 || !agent.alive() || agent.species == Species::Plant || !in_bounds(agent.x, agent.y)) continue;
        present[static_cast<std::size_t>(agent.y / land_patch_ * land_columns_ + agent.x / land_patch_)][agent.realm] += 1;
    }
    const auto large = [&](int realm) {
        const auto found = realms_.find(realm);
        return found != realms_.end() && found->second.members >= LAND_SIZE;
    };
    const double fading = 1.0 / std::max(1, LAND_MEMORY);
    for (std::size_t patch = 0; patch < lands_.size(); ++patch) {
        LandClaims& land = lands_[patch];
        const std::map<int, int>& here = present[patch];
        for (std::size_t slot = 0; slot < land.size(); ++slot) {  // held while any of it stand there, unless clearly losing the war for it
            Claim& claim = land[slot];
            if (claim.realm < 0) continue;
            const Claim& other = land[1 - slot];
            const auto there = here.find(claim.realm);
            const bool losing = (other.realm >= 0 && war_standing(claim.realm, other.realm) < 0) ||
                                (slot == 1 && welcomed(other.realm, claim.realm));  // or a guest there, which contests nothing
            if (there != here.end() && large(claim.realm) && !losing) claim.hold = 1.0;
            else claim.hold -= fading;
            if (claim.hold <= 1e-9 || !realms_.contains(claim.realm)) claim = Claim{};
        }
        if (land[0].realm < 0 && land[1].realm >= 0) std::swap(land[0], land[1]);
        if (land[1].realm >= 0) continue;
        // A new claim, by the group standing there in the most strength, enough of it and large enough.
        int best = -1, most = std::max(1, LAND_HOLD) - 1;
        for (const auto& [realm, count] : here) {
            if (count > most && realm != land[0].realm && large(realm) && (land[0].realm < 0 || war_standing(realm, land[0].realm) >= 0) &&
                !welcomed(land[0].realm, realm)) {  // not the beaten, nor a guest
                best = realm;
                most = count;
            }
        }
        if (best >= 0) {
            land[land[0].realm < 0 ? 0 : 1] = Claim{best, 1.0};
            if (land[0].realm != best) note_first("land_contested", realms_.at(best).species, -1);
            else note_first("land_claimed", realms_.at(best).species, -1);
        }
    }
    index_realm_patches();
    // Wars: every pair of groups with a square both claim. Their kills fade; one no longer contested is forgotten once
    // they have faded, or either group is gone.
    std::set<std::pair<int, int>> fronts;
    for (const LandClaims& land : lands_) {
        if (land[0].realm >= 0 && land[1].realm >= 0) fronts.insert(std::minmax(land[0].realm, land[1].realm));
    }
    for (War& war : wars_) {
        war.first_kills = static_cast<int>(war.first_kills * (1 - WAR_FADE));
        war.second_kills = static_cast<int>(war.second_kills * (1 - WAR_FADE));
    }
    std::erase_if(wars_, [&](const War& war) {
        if (!realms_.contains(war.first) || !realms_.contains(war.second)) return true;
        return !fronts.contains({war.first, war.second}) && war.first_kills + war.second_kills == 0;
    });
    for (const auto& [first, second] : fronts) {
        if (std::none_of(wars_.begin(), wars_.end(), [&](const War& war) { return war.first == first && war.second == second; })) {
            wars_.push_back(War{first, second, 0, 0, turn_});
            note_first("war", realms_.at(first).species, -1);
        }
    }
    if (WAR_ENMITY <= 0 || wars_.empty()) return;
    // Each member of a group at war thinks the worse of its enemy's colour.
    std::map<int, const Bitzkey*> face;  // a living member of each group, standing for its colour
    for (const auto& held : agents_) {
        if (held->realm >= 0 && held->alive() && !face.contains(held->realm)) face[held->realm] = held.get();
    }
    for (const auto& held : agents_) {
        Bitzkey& agent = *held;
        if (agent.realm < 0 || !agent.alive() || !agent.brain) continue;
        for (const War& war : wars_) {
            const int enemy = war.first == agent.realm ? war.second : war.second == agent.realm ? war.first : -1;
            if (enemy >= 0 && face.contains(enemy)) note_faction(agent, *face.at(enemy), -1.0, WAR_ENMITY, PlainDeed, true);
        }
    }
}

const Simulation::Fight* Simulation::fight_of(int identifier) const {
    for (const Fight& fight : fights_) {
        if (fight.thief == identifier || fight.victim == identifier) return &fight;
    }
    return nullptr;
}

int Simulation::value_of(const Bitzkey& agent, int possession) {
    if (possession == HidePossession) return agent.hide;
    if (possession == WeaponPossession) return agent.weapon == StoneAxe ? 2 : agent.weapon ? 1 : 0;
    if (possession == BowPossession) return agent.bow ? 1 : 0;
    if (possession == WagonGood) return agent.wagon >= 0 ? 1 : 0;
    return agent.armour ? 1 : 0;
}

int Simulation::best_possession(const Bitzkey& owner) {
    int best = -1, most = 0;
    for (const int possession : {static_cast<int>(HidePossession), static_cast<int>(WeaponPossession), static_cast<int>(ArmourPossession),
                                 static_cast<int>(BowPossession), WagonGood}) {
        if (const int worth = value_of(owner, possession); worth > most) {
            most = worth;
            best = possession;
        }
    }
    return best;
}

void Simulation::count_gear(const Bitzkey& agent, const Bitzkey& other, int deed) {
    GearTally& tally = gear_tally_[static_cast<std::size_t>(agent.species)];
    const auto standing = static_cast<std::size_t>(weapon_standing(agent, other));
    std::lock_guard lock(*gear_writing_);
    (deed < 0 ? tally.might : deed == Demand ? tally.demanded : tally.stole)[standing] += 1;
}

int Simulation::better_possession(const Bitzkey& taker, const Bitzkey& owner) {
    int best = -1, most = 0;
    for (const int possession : {static_cast<int>(HidePossession), static_cast<int>(WeaponPossession), static_cast<int>(ArmourPossession),
                                 static_cast<int>(BowPossession), WagonGood}) {
        const int more = value_of(owner, possession) - value_of(taker, possession);
        if (more > most) {
            most = more;
            best = possession;
        }
    }
    return best;
}

void Simulation::hand_over(Bitzkey& from, Bitzkey& to, int possession) {
    const auto drop_armour = [&](Bitzkey& one) {
        if (one.armour) drop_gear(one.x, one.y, static_cast<PileKind>(BoneArmourPile + one.armour - BoneArmour), one.armour_uses);
        one.armour = NoArmour;
        one.armour_uses = 0;
    };
    const bool had_weapon = to.wielding(), had_armour = to.wearing();
    if (possession == BowPossession) {
        if (to.bow) drop_gear(to.x, to.y, BowPile, BOW_USES - to.bow_uses);
        to.bow = true;
        to.bow_uses = from.bow_uses;
        from.bow = false;
        from.bow_uses = 0;
    } else if (possession == HidePossession) {  // the one worn, to the taker's pack: each wears its best (see arrange)
        to.spare_hides.push_back({from.hide, from.hide_armour});
        from.hide = 0;
        from.hide_armour = 0.0;
    } else if (possession == WeaponPossession) {  // the one in hand, likewise
        to.spare_tools.push_back({from.weapon, from.weapon_uses});
        from.weapon = NoWeapon;
        from.weapon_uses = 0;
    } else if (possession == WagonGood) {  // the wagon, and what it holds beyond the giver's own load
        const int wagon = from.wagon;
        unhitch(from);
        unhitch(to);
        hitch(to, wagon);
    } else {
        drop_armour(to);
        to.armour = from.armour;
        to.armour_uses = from.armour_uses;
        from.armour = NoArmour;
        from.armour_uses = 0;
    }
    arrange(to);
    arrange(from);
    donned(to, had_weapon, had_armour);
}

void Simulation::demand(Bitzkey& agent, Bitzkey& owner, int possession) {
    agent.last_action = "demanded";
    if (value_of(owner, possession) <= value_of(agent, possession)) return;
    // The owner fights for it at a chance of its aggression or dominance, unless it follows the one asking; else it yields it.
    if (!follows(owner, agent) && rng().random() < std::max(owner.feeling(Aggression), owner.feeling(Dominance))) {
        begin_fight({agent.identifier, owner.identifier, possession, false});
        agent.last_action = "began a fight";
        note_first("fought_over", agent.species, agent.identifier);
        return;
    }
    hand_over(owner, agent, possession);
    agent.last_action = "was yielded";
}

void Simulation::steal(Bitzkey& agent, Bitzkey& owner, int possession) {
    agent.last_action = "stole";
    if (value_of(owner, possession) <= value_of(agent, possession)) return;
    hand_over(owner, agent, possession);
    ++agent.thefts;
    deed_seen(agent, 0.0, &owner, TheftDeed);
    note_deed(owner, agent, -1.0, 2 * THEFT_DISREGARD, PlainDeed, true);  // twice the wrong, to its victim
    note_first("stole", agent.species, agent.identifier);
    if (rng().random() < std::max(owner.feeling(Aggression), owner.feeling(Dominance))) begin_fight({agent.identifier, owner.identifier, possession, true});
}

void Simulation::give(Bitzkey& agent, Bitzkey& friend_, int possession) {
    agent.last_action = "gave";
    const int worth = value_of(agent, possession);
    if (worth <= value_of(friend_, possession)) return;
    hand_over(agent, friend_, possession);
    {
        const bool kin = agent.mother == friend_.identifier || agent.father == friend_.identifier ||
                         friend_.mother == agent.identifier || friend_.father == agent.identifier ||
                         (agent.mother >= 0 && (agent.mother == friend_.mother || agent.father == friend_.father));
        const auto logged = [this, gift = Gift{turn_, agent.identifier, friend_.identifier, possession, worth, agent.species, kin, agent.realm, friend_.realm}] {
            const std::lock_guard lock(*gifts_writing_);
            gifts_.push_back(gift);
            if (gifts_.size() > GIFT_LOG) gifts_.pop_front();
        };
        if (!later(logged)) logged();
    }
    note_deed(friend_, agent, 1.0, 1.0, PlainDeed, true);  // a gift, a kindness
    agent.reward += GIVE_JOY * (0.5 + std::max(agent.feeling(Empathy), agent.feeling(Sociability))) * agent.value(GiftValue);
    note_first("gave", agent.species, agent.identifier);
}

bool Simulation::holds(const Bitzkey& holder, int good) {
    if (good == MeatGood) return holder.carried_meat + holder.cooked_meat > 0;
    if (good == FruitGood) return holder.carried_fruit + holder.cooked_fruit > 0;
    return value_of(holder, good) > 0;
}

double Simulation::good_worth(const Bitzkey& judge, const Bitzkey& holder, int good) const {
    if (!holds(holder, good)) return 0.0;
    if (good == MeatGood || good == FruitGood) {  // a portion, the cooked first, by the hunger it would ease the judge
        const bool meat = good == MeatGood;
        const bool cooked = meat ? holder.cooked_meat > 0 : holder.cooked_fruit > 0;
        const double food = (meat ? MEAT_PORTION * judge.digestion : FRUIT_PORTION * judge.browsing) * (cooked ? COOKED_FOOD : 1.0);
        return std::min(1.0, food / judge.stomach / 100) * (0.5 + judge.hunger / 100);
    }
    if (good == HidePossession) {  // warmth, the more the colder than home, and the prestige of the body it came from
        const double cold = std::clamp(temperature_at(judge.y, height_, turn_) - judge.climate.temperature, 0.0, 1.0);
        return 0.5 * (0.5 + cold) + 0.5 * garb_of(holder.hide);
    }
    if (good == WeaponPossession) {
        const double quality = holder.weapon == StoneAxe ? 1.0 : 0.5 * (1.0 - static_cast<double>(holder.weapon_uses) / GEAR_USES);
        return quality * (0.5 + judge.feeling(Aggression));
    }
    if (good == WagonGood) return 1.0;  // a mobile shelter and store
    if (good == BowPossession) return (BOW_USES > 0 ? static_cast<double>(holder.bow_uses) / BOW_USES : 0.0) * (0.5 + judge.archery);  // shots left, to one who can use them
    return 1.0 - static_cast<double>(holder.armour_uses) / GEAR_USES;
}

double Simulation::trade_gain(const Bitzkey& judge, const Bitzkey& from, int good) const {
    if (!holds(from, good)) return 0.0;
    if (good == MeatGood || good == FruitGood) return judge.load() < judge.capacity() ? good_worth(judge, from, good) : 0.0;
    return good_worth(judge, from, good) - good_worth(judge, judge, good);  // what it has of it falls
}

void Simulation::pass_good(Bitzkey& from, Bitzkey& to, int good) {
    if (good < MeatGood || good == WagonGood) {
        hand_over(from, to, good);
        return;
    }
    const bool meat = good == MeatGood;
    int& cooked_from = meat ? from.cooked_meat : from.cooked_fruit;
    int& raw_from = meat ? from.carried_meat : from.carried_fruit;
    if (cooked_from > 0) {
        --cooked_from;
        ++(meat ? to.cooked_meat : to.cooked_fruit);
    } else if (raw_from > 0) {
        --raw_from;
        ++(meat ? to.carried_meat : to.carried_fruit);
    }
}

void Simulation::offer(Bitzkey& agent, Bitzkey& owner, int wanted, int offered) {
    agent.last_action = "offered";
    if (!holds(owner, wanted) || !holds(agent, offered)) return;
    const auto judged = [&](const Bitzkey& judge, double worth) {
        return worth + TRADE_MISJUDGE * (1.0 - judge.intelligence()) * rng().uniform(-1.0, 1.0);
    };
    const double agent_gain = trade_gain(agent, owner, wanted) - good_worth(agent, agent, offered);
    const double owner_gain = trade_gain(owner, agent, offered) - good_worth(owner, owner, wanted);
    Trade trade{turn_, agent.identifier, owner.identifier, wanted, offered, agent.species, false, false, agent_gain, owner_gain,
                agent.intelligence(), owner.intelligence()};
    if (judged(agent, trade_gain(agent, owner, wanted)) <= judged(agent, good_worth(agent, agent, offered))) {
        trade.withdrawn = true;
        agent.last_action = "thought better of an offer";
    } else if (judged(owner, trade_gain(owner, agent, offered)) + (follows(owner, agent) ? LEADER_DEFERENCE * agent.rank_factor() : 0.0) +
                   TRADE_WARINESS * std::min(0.0, regard_for(owner, agent)) <=  // warier of one it thinks ill of
               judged(owner, good_worth(owner, owner, wanted))) {
        agent.last_action = "was refused";
    } else {
        trade.accepted = true;
        pass_good(agent, owner, offered);
        pass_good(owner, agent, wanted);
        // A kindness to each that truly gained, and trade joy; a wrong to one that truly lost, which it holds against the other.
        note_deed(owner, agent, owner_gain > 0 ? 1.0 : -1.0, TRADE_REGARD, PlainDeed, true);
        note_deed(agent, owner, agent_gain > 0 ? 1.0 : -1.0, TRADE_REGARD, PlainDeed, true);
        if (agent_gain > 0) agent.reward += TRADE_JOY * agent.value(TradeValue);
        if (owner_gain > 0) owner.reward += TRADE_JOY * owner.value(TradeValue);
        // Hawked (see HAWK_JOY): the owner called holding goods, and this one heard it from afar and came.
        if (HAWK_JOY > 0 && owner.hawk_call_turn >= 0 && turn_ - owner.hawk_call_turn <= HAWK_WINDOW && agent.hawk_to == owner.identifier &&
            agent.hawk_move_turn >= owner.hawk_call_turn && turn_ - agent.hawk_move_turn <= HAWK_WINDOW) {
            trade.hawked = true;
            trade.hawk_far = agent.hawk_far;
            owner.sold_turn = turn_;
            owner.sold_gain = owner_gain;
            owner.sold_said = owner.voiced_turn == owner.hawk_call_turn && !owner.habits.empty();
            if (owner.sold_said) {
                owner.sold_senses = owner.habits.back().senses;
                owner.sold_sounds = owner.habits.back().said;
                trade.hawk_call = owner.sold_sounds[0];
            }
            ++owner.hawked_sales;
            agent.bought_turn = turn_;
            agent.bought_gain = agent_gain;
            ++agent.hawked_buys;
            agent.hawk_to = -1;
            note_first("hawked", owner.species, owner.identifier);
        }
        agent.last_action = "traded";
        note_first("traded", agent.species, agent.identifier);
    }
    const auto logged = [this, trade] {
        const std::lock_guard lock(*gifts_writing_);
        trades_.push_back(trade);
        if (trades_.size() > GIFT_LOG) trades_.pop_front();
    };
    if (!later(logged)) logged();
}

void Simulation::begin_fight(const Fight& fight) {
    if (acting_) acting_->fights_begun.push_back(fight);
    else fights_.push_back(fight);
}

void Simulation::brawl(Bitzkey& agent, Bitzkey& opponent) {
    const Cell at = spot(opponent);  // where it stood when acting began, if too far to look at now
    if (distance(at.x, at.y, agent.x, agent.y) > 1 || !in_reach(opponent)) {
        move_toward(agent, at.x, at.y);
        agent.last_action = "closed in";
        return;
    }
    attack(agent, opponent, "fighting");
    agent.last_action = "fought";
}

void Simulation::settle_help() {
    // Help tried this turn: for one that called while stuck, within HELP_WINDOW turns, and still stuck, beside it now:
    // held to be judged. Help held from last turn: the caller's stuck goal come free, useful; else nothing.
    if (HELPED_JOY <= 0 && HELPING_JOY <= 0) return;
    for (const std::unique_ptr<Bitzkey>& pointer : agents_) {
        Bitzkey& helper = *pointer;
        if (helper.help_to < 0) continue;
        Bitzkey* caller = find_agent(helper.help_to);
        const bool fresh = helper.help_turn == turn_ && !helper.help_pending;
        if (!helper.alive() || !caller || caller == &helper || !caller->alive() || caller->species != helper.species) {
            helper.help_to = -1;
            continue;
        }
        if (fresh) {
            if (caller->stuck && caller->goal_kind != NoGoal && caller->help_call_turn >= 0 && helper.help_turn - caller->help_call_turn <= HELP_WINDOW + 1 &&
                distance(caller->x, caller->y, helper.x, helper.y) <= 1) {
                helper.help_pending = true;
                helper.help_goal_turn = caller->goal_turn;
            } else {
                helper.help_to = -1;
            }
            continue;
        }
        if (helper.help_pending && helper.help_turn == turn_ - 1) {
            if (!caller->stuck && caller->goal_kind != NoGoal && caller->goal_turn == helper.help_goal_turn) {  // useful
                ++caller->helped;
                caller->helped_turn = turn_;
                caller->reward += HELPED_JOY * caller->feeling(Sociability) * caller->value(HelpValue);
                ++helper.helping;
                ++helper.help_given[static_cast<std::size_t>(helper.help_kind)];
                const double joy = HELPING_JOY * helper.feeling(Sociability) * helper.value(HelpValue);
                helper.reward += joy;
                const double rate = learning_rate(helper);
                if (joy > 0 && rate > 0 && helper.brain) {  // the deed it did, taught against what it sensed as it chose
                    if (gpu_) queue_lesson(helper, helper.help_senses, helper.help_deed, limited_value(joy), rate, false, 0.0);
                    else learning_brain(helper).learn(helper.help_senses, helper.help_deed, limited_value(joy), rate);
                }
                deed_seen(helper, 1.0, caller, HelpDeed);
                note_first("helped_usefully", helper.species, helper.identifier);
            }
            helper.help_to = -1;
            helper.help_pending = false;
        } else if (helper.help_turn < turn_ - 1) {
            helper.help_to = -1;
        }
    }
}

void Simulation::settle_fights() {
    std::vector<Fight> going;
    std::vector<std::pair<Bitzkey*, Bitzkey*>> won;  // judged once the fight is over, so none sees a fight in it
    struct Settled { Bitzkey *winner, *loser, *challenger, *leader; };
    std::vector<Settled> challenges;
    for (const Fight& fight : fights_) {
        Bitzkey* thief = find_agent(fight.thief);
        Bitzkey* victim = find_agent(fight.victim);
        if (!thief || !victim || !thief->alive() || !victim->alive()) continue;  // a death ends it, the killer's victory seen then
        const auto busy = [&](int identifier) {  // one fight at a time: any other it is in is dropped
            return std::any_of(going.begin(), going.end(), [&](const Fight& kept) {
                return kept.thief == identifier || kept.victim == identifier;
            });
        };
        if (busy(fight.thief) || busy(fight.victim)) continue;
        const auto beaten = [](const Bitzkey& one) { return one.health <= one.max_health / 2 || one.last_action == "fled" || one.last_action == "panicked"; };
        Bitzkey* loser = beaten(*victim) ? victim : beaten(*thief) ? thief : nullptr;
        if (!loser) {
            if (distance(thief->x, thief->y, victim->x, victim->y) <= std::max(thief->sight, victim->sight)) going.push_back(fight);
            continue;  // else they've lost each other: it peters out
        }
        Bitzkey& winner = loser == victim ? *thief : *victim;
        winner.fights_won += FIGHTS_WON_RATE * (1.0 - winner.fights_won);  // its record of winning (see FIGHT_DEFEAT)
        loser->fights_won -= FIGHTS_WON_RATE * loser->fights_won;
        if (loser == thief) loser->reward -= FIGHT_DEFEAT;  // it began this, and misjudged it
        if (fight.possession == CHALLENGE_FIGHT) {  // a challenge for leadership: nothing handed over
            challenges.push_back({&winner, loser, thief, victim});
            won.emplace_back(&winner, loser);
            continue;
        }
        if (loser == victim && !fight.taken) hand_over(*victim, *thief, fight.possession);
        if (loser == thief && fight.taken && value_of(*thief, fight.possession) > value_of(*victim, fight.possession)) hand_over(*thief, *victim, fight.possession);
        won.emplace_back(&winner, loser);
    }
    fights_ = std::move(going);
    for (const Settled& challenge : challenges) {  // glory and shame (see CHALLENGE_GLORY)
        Bitzkey& winner = *challenge.winner;
        Bitzkey& loser = *challenge.loser;
        winner.reward += CHALLENGE_GLORY * (0.5 + winner.feeling(Dominance)) * winner.value(GloryValue);
        loser.reward -= CHALLENGE_LOSS;
        loser.humbled_until = turn_ + std::max(0, CHALLENGE_HUMBLED);
        ++challenge.leader->challenges_faced;
        if (&winner == challenge.challenger) ++challenge.challenger->challenges_won;
        else ++challenge.leader->challenges_held;
        for (Bitzkey* other : around(loser, MAX_SIGHT)) {
            if (other == &winner || other == &loser || !other->alive() || !other->brain || other->realm != loser.realm ||
                distance(other->x, other->y, loser.x, loser.y) > other->sight) continue;
            if (CHALLENGE_ESTEEM > 0) note_deed(*other, winner, 1.0, CHALLENGE_ESTEEM, PlainDeed, true);
            if (CHALLENGE_SHAME > 0) note_deed(*other, loser, -1.0, CHALLENGE_SHAME, PlainDeed, true);
        }
        note_first("won_a_challenge", winner.species, winner.identifier);
    }
    for (auto [winner, loser] : won) {
        deed_seen(*winner, 0.0, loser, VictoryDeed);
        earn_mark(*winner, *loser);
        winner->last_action = "won a fight";
        note_first("won_a_fight", winner->species, winner->identifier);
    }
}

namespace {
double tool_worth(int kind) { return kind == StoneAxe ? 1.0 : kind ? 0.5 : 0.0; }
double tools_worth(const Bitzkey& agent) {  // in hand and carried
    double worth = tool_worth(agent.weapon);
    for (const Bitzkey::SpareTool& tool : agent.spare_tools) worth += tool_worth(tool.kind);
    return worth;
}
double hides_worth(const Bitzkey& agent) {  // worn and carried
    double worth = agent.hide / 3.0;
    for (const Bitzkey::SpareHide& hide : agent.spare_hides) worth += hide.kind / 3.0;
    return worth;
}
}  // namespace

double Simulation::possessions(const Bitzkey& agent) {
    return hides_worth(agent) + tools_worth(agent) + (agent.armour ? 0.5 : 0.0) + (agent.bow ? 0.5 : 0.0) + (agent.wagon >= 0 ? 1.0 : 0.0);
}

double Simulation::possessions(const Bitzkey& agent, const Bitzkey& judge) {
    return hides_worth(agent) + (1 + judge.desire[WeaponDesire]) * tools_worth(agent) +
           (1 + judge.desire[ArmourDesire]) * (agent.armour ? 0.5 : 0.0) + (1 + judge.desire[BowDesire]) * (agent.bow ? 0.5 : 0.0) +
           (agent.wagon >= 0 ? 1.0 : 0.0);
}

void Simulation::gear_seen(const Bitzkey& user, int kind) {
    if (GEAR_DESIRE <= 0) return;
    if (later([this, &user, kind] { gear_seen(user, kind); })) return;  // as far as it is seen, further than its tile
    for (Bitzkey* other : around(user, user.sight)) {  // friend or foe, any kind, that has it in sight
        if (!other->alive() || other->species == Species::Plant || distance(other->x, other->y, user.x, user.y) > other->sight) continue;
        double& desire = other->desire[static_cast<std::size_t>(kind)];
        desire = std::min(1.0, desire + GEAR_DESIRE);
    }
}

void Simulation::gear_witnessed(const Bitzkey& striker, const Bitzkey& struck) {
    if (striker.species == Species::Plant || struck.species == Species::Plant) return;
    if (gear_force(striker) > 1) gear_seen(striker, WeaponDesire);
    if (struck.wearing()) gear_seen(struck, ArmourDesire);
}

int Simulation::ready_sets(const Bitzkey& agent) {
    // Each recipe it knows whose materials it holds, as in discover(); a shelter's worth of stone or wood with a tool, and a
    // road section's stones with a stone axe, once it knows shelters or roads.
    const std::array<bool, CRAFT_COUNT> holds{agent.carried_bone > 0, agent.carried_bone > 0, agent.carried_wood > 0, agent.carried_wood > 0,
                                              agent.carried_stone > 0 && agent.carried_bone + agent.carried_wood > 0,
                                              agent.has_tool(StoneAxe) && agent.carried_wood >= BOW_WOOD && agent.any_hide(),
                                              agent.carried_stone >= WAGON_STONE && agent.carried_wood >= WAGON_WOOD && (agent.has_tool(BoneAxe) || agent.has_tool(StoneAxe))};
    int sets = 0;
    for (int craft = 0; craft < CRAFT_COUNT; ++craft) {
        if ((agent.crafts >> craft & 1) && holds[static_cast<std::size_t>(craft)]) sets |= 1 << craft;
    }
    if (agent.shelter_known > 0 && agent.any_tool() && agent.carried_stone + agent.carried_wood >= SHELTER_UNITS) sets |= 1 << CRAFT_COUNT;
    if (agent.road_known > 0 && agent.has_tool(StoneAxe) && agent.carried_stone >= ROAD_STONES) sets |= 1 << (CRAFT_COUNT + 1);
    return sets;
}

double Simulation::ready_worth(const Bitzkey& agent, int sets) {
    static constexpr std::array<int, CRAFT_COUNT> PARTS{1, 1, 1, 1, 2, 4, 6};  // a bow: a kept stone axe, two wood and a hide; a wagon, an axe and five
    double parts = 0;
    for (int craft = 0; craft < CRAFT_COUNT; ++craft) {
        if (sets >> craft & 1) parts += PARTS[static_cast<std::size_t>(craft)];
    }
    if (sets >> CRAFT_COUNT & 1) parts += SHELTER_UNITS;
    if (sets >> (CRAFT_COUNT + 1) & 1) parts += 1 + ROAD_STONES;
    return READY_JOY * parts * (0.5 + 0.75 * agent.feeling(Patience) + 0.25 * agent.intelligence());
}

void Simulation::answered(Bitzkey& listener, Bitzkey& caller, double mine, double theirs) {
    // What it did touched the caller it heard: the call is answered, well or ill; and if well for both, each is glad of it,
    // whatever the call meant, as only they know.
    if (theirs == 0) return;
    listener.answer_to = -1;
    if (mine <= 0 || theirs <= 0 || COMMUNICATION_JOY <= 0) return;
    listener.reward += COMMUNICATION_JOY * mine;
    caller.reward += COMMUNICATION_JOY * theirs;
    caller.call_pleasure += COMMUNICATION_JOY * theirs;  // its call's own
    if (listener.answer_call >= FirstCall && caller.species != Species::Plant) {
        const auto count = [this, kind = static_cast<std::size_t>(caller.species), call = static_cast<std::size_t>(listener.answer_call - FirstCall)] {
            ++call_payoffs_[kind][call][2];
        };
        if (!later(count)) count();
    }
    note_first("call_understood", caller.species, caller.identifier);
}

void Simulation::donned(Bitzkey& agent, bool had_weapon, bool had_armour) {
    if (!had_weapon && agent.wielding()) agent.reward += DON_JOY * TOOL_JOY;
    if (!had_armour && agent.wearing()) agent.reward += DON_JOY * ARMOUR_JOY;
}

double Simulation::envy_of(const Bitzkey& agent) const {
    if (agent.species == Species::Plant || ENVY_LEVEL >= 1) return 0.0;
    const double drive = envy_drive(agent), cut = envy_cut_[static_cast<std::size_t>(agent.species)];
    return drive > cut ? (drive - cut) / std::max(1e-9, 1 - cut) : 0.0;
}

void Simulation::skin(Bitzkey& agent, Bitzkey& corpse) {
    move_toward(agent, corpse.x, corpse.y);
    if (distance(corpse.x, corpse.y, agent.x, agent.y) > 1 || corpse.skinned || corpse.alive()) {
        agent.last_action = "sought a body";
        return;
    }
    corpse.skinned = true;
    wear_weapon(agent);
    agent.last_action = "skinned a body";
    const int hide = hide_from(corpse);
    // Its own hide's armour, or, if it wore a finer one, that one's: worn if better than its own, else carried.
    agent.spare_hides.push_back({hide, corpse.hide > static_cast<int>(corpse.species) ? corpse.hide_armour : HIDE_ARMOUR_SHARE * corpse.physique(Armour)});
    arrange(agent);
    agent.reward += SKINNING_JOY * (0.5 + agent.feeling(Curiosity)) * hide / 3.0;
    deed_seen(agent, CRAFT_DEED, nullptr, SkillDeed);
    note_first("skinned", agent.species, agent.identifier);
}

double Simulation::skill_held(const Bitzkey& agent, const Bitzkey& other) const {
    for (const Acquaintance& known : agent.known) {
        if (known.identifier == other.identifier) return known.skill;
    }
    if (const auto held = inherited(agent, other)) return held->skill;
    const Faction* faction = faction_of(agent, other);
    return faction ? faction->skill : 0.0;
}

void echo_odds(std::vector<std::pair<int, double>>& odds, int favoured, int first, int last) {
    double mass = 0.0, total = 0.0;  // the sounds' share of the odds, kept; within it, the favoured one readier
    const double boost = std::exp(std::min(50.0, ECHO / CALL_TEMPERATURE));
    for (auto& [output, chance] : odds) {
        if (output < first || output > last) continue;
        mass += chance;
        if (output == favoured) chance *= boost;
        total += chance;
    }
    if (total <= 0) return;
    for (auto& [output, chance] : odds)
        if (output >= first && output <= last) chance *= mass / total;
}

CallTag call_tag(const Bitzkey& caller, const Bitzkey& hearer) {
    CallTag tag{};
    const std::array<std::uint32_t, 3> words = {body_word(caller.dna), mind_word(caller.dna), social_word(caller.dna)};
    const std::array<std::uint32_t, 3> own = {body_word(hearer.dna), mind_word(hearer.dna), social_word(hearer.dna)};
    for (std::size_t part = 0; part < 3; ++part) {
        tag[VoiceRingLikeness + part] = 1 - colour_difference(words[part], own[part]);
        const Rgb rgb = color_from_word(words[part]);
        tag[VoiceRingRed + 3 * part] = rgb.r / 255.0;
        tag[VoiceRingGreen + 3 * part] = rgb.g / 255.0;
        tag[VoiceRingBlue + 3 * part] = rgb.b / 255.0;
    }
    // Pitch: mostly its size, the larger the lower, shaded by its voice gene; harshness: half its aggression, half its
    // condition (hunger and hurt); urgency: how stirred it was as it called.
    tag[VoicePitch] = 0.75 * (1 - caller.physique(Size)) + 0.25 * decode_voice(caller.dna) / static_cast<double>(VOICE_MAX);
    const double condition = 0.5 * std::min(100.0, caller.hunger) / 100 + 0.5 * (1 - std::max(0.0, caller.health) / caller.max_health);
    tag[VoiceHarshness] = std::clamp(0.5 * caller.feeling(Aggression) + 0.5 * condition, 0.0, 1.0);
    tag[VoiceUrgency] = caller.call_urgency;
    return tag;
}

double Simulation::wellbeing(const Bitzkey& agent) const {
    const double appetite = 0.5 + agent.feeling(Appetite);
    const double spent = std::clamp(1 - agent.stamina / FULL_STAMINA, 0.0, 1.0);
    const double tired = FATIGUE_UNEASE * (1.5 - agent.feeling(Resilience)) * spent * spent * spent;
    return -appetite * std::min(100.0, agent.hunger) / 100 - (1 - std::max(0.0, agent.health) / agent.max_health) - tired;
}

double Simulation::comfort(const Bitzkey& agent, const Situation& s) const {
    const double tolerance = agent.feeling(Tolerance);
    const double instinct = agent.herd_instinct();
    const double herd_near = std::min(3, s.herd_near) / 3.0;
    const double company_around = std::min(3.0, s.kin + tolerance * s.others);
    const double company = COMPANY_JOY * agent.feeling(Sociability) * company_around / 3;
    const double home_herd = s.land > 0 ? 1 + LAND_HERD : 1.0;  // its herd counts the more in its own land
    double dread = FEAR_DREAD * agent.fearfulness() * (1 - 0.5 * tolerance) * std::min(2, s.threats) / 2 *
                         std::max(0.0, 1 - HERD_SAFETY * instinct * herd_near * home_herd);
    const double unease = UNEASE * (1 - tolerance) * std::min(3, s.others) / 3;
    const double crowded = RIVAL_UNEASE * (1 - 0.5 * tolerance) * s.rivalry *
                           (1 + DOMINANCE_EASE * (1 - 2 * agent.feeling(Dominance)));  // the submissive feel it most
    double herding = HERD_JOY * instinct * herd_near;
    if (!s.herd && !solitary(agent.species)) herding -= HERD_LONELINESS * instinct;  // a loner misses no herd
    herding *= 0.5 + agent.fearfulness();  // the fearful feel their herd, and its absence, most
    // Out of its home temperature, it is uneasy, the more so the further, and less if hardy to it.
    // and more the further home lies, so every step toward it is felt, not only the last.
    const double exposed = CLIMATE_UNEASE * s.exposure + HOMEWARD_UNEASE * s.home_distance;
    // A parent is glad of its own young close by, the more so the more empathetic.
    const double parental = PARENT_JOY * (0.5 + agent.feeling(Empathy)) * std::min(3, s.young_near) / 3;
    // A fire of its own or its herd's is a comfort to see; one it doesn't know frightens it (see FIRE_PANIC).
    const double hearth = s.fire && fire_friendly(agent, *s.fire) ? FIRE_COMFORT : 0.0;
    double regard = 0.0;
    if (s.regard_near >= REGARD_STRONG) regard = REGARD_COMFORT * s.regard_near * (0.5 + agent.feeling(Trust));
    else if (s.regard_near <= -REGARD_STRONG) regard = REGARD_COMFORT * s.regard_near * (0.5 + agent.fearfulness());
    // Kept from the weather, it is glad of what keeps it; and a shelter is a comfort to rest in, whatever the weather.
    double relief = PROTECTION_JOY * s.spared + SHELTER_COMFORT * s.inside / 2;
    // Leadership: one it holds skilled close by, the elder who taught it, and, with danger in sight, one to follow.
    const bool near = s.known_steps >= 0 && s.known_steps <= FOLLOW_REACH;
    const double skilled = s.skill_near >= SKILL_HELD ? SKILL_COMFORT * s.skill_near * (0.5 + agent.feeling(Curiosity)) : 0.0;
    const double taught = s.teacher_steps >= 0 && s.teacher_steps <= ELDER_REACH ? ELDER_COMFORT * (0.5 + agent.feeling(Trust)) : 0.0;
    if (near && (s.regard_near >= REGARD_STRONG || s.skill_near >= SKILL_HELD)) {
        const double spared = FOLLOW_SAFETY * dread;
        dread -= spared;
        relief += PROTECTION_JOY * spared;
    }
    const double envious = ENVY_UNEASE * envy_of(agent) * s.envy;
    const double armed_ease = GEAR_EASE * agent.gear_held();  // at ease with a weapon in hand and armour on, while it keeps them
    // At ease in its own land and uneasy away from it; glad of a war clearly being won, and troubled by one being lost.
    const double belonging = LAND_COMFORT * s.land + WAR_MORALE * s.war + LAND_AMBITION * s.ambition +  // drawn to a disliked group's land
                             // Glad to be held a friend by those about it, and at ease near the one it esteems most
                             STANDING_JOY * (0.5 + agent.feeling(Dominance)) * s.admired +
                             FOLLOW_COMFORT * (0.5 + 0.5 * (agent.feeling(Trust) + agent.feeling(Sociability))) * s.standout +
                             LEADER_JOY * agent.rank_factor() * s.followed;  // a leader glad of its followers about it, the more the higher its rank
    return skilled + taught + company - dread - unease - crowded + herding - exposed + parental + hearth + regard + relief - envious + belonging +
           armed_ease - s.goal_unease + s.goal_relief + s.word_reward;
}

std::vector<Simulation::Gift> Simulation::gifts_so_far() const {
    const std::lock_guard lock(*gifts_writing_);
    return {gifts_.begin(), gifts_.end()};
}

std::vector<Simulation::Trade> Simulation::trades_so_far() const {
    const std::lock_guard lock(*gifts_writing_);
    return {trades_.begin(), trades_.end()};
}

std::vector<Death> Simulation::deaths_so_far() const {
    std::vector<Death> deaths;
    for (const auto& [identifier, death] : death_records_) {
        if (death.turn <= turn_) deaths.push_back(death);
    }
    return deaths;
}

void Simulation::record_death(Bitzkey& agent, std::string_view cause, int killer, Species killer_species, std::string_view activity) {
    const Death& death = death_records_[agent.identifier] = {std::string(cause), agent.species, turn_, killer, killer >= 0 ? killer_species : Species::Plant,
                                                             std::string(activity), agent.age / DAY_LENGTH};
    death_tally_.add(death);
    death_order_.emplace_back(turn_, agent.identifier);
    if (agent.species != Species::Plant) {  // its mind's size, against how long it lived and the young it had (see MindsTally)
        auto& mind = minds_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
        ++mind.died;
        mind.days += agent.age / DAY_LENGTH;
        mind.young += agent.children;
        auto& grown_up = childhood_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
        ++grown_up.died;
        if (agent.infant()) ++grown_up.died_infant;
        if (agent.brain && agent.brain->skips) {
            auto& skipping = skips_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
            ++skipping.died;
            skipping.days += agent.age / DAY_LENGTH;
            skipping.young += agent.children;
        }
    }
    if (agent.infant()) {  // its parents grieve, wherever they are, and learn from it what came before
        for (const int identifier : {agent.mother, agent.father}) {
            Bitzkey* parent = identifier >= 0 ? find_agent(identifier) : nullptr;
            if (parent && parent->alive() && parent->brain) parent->reward -= PARENT_GRIEF * (0.5 + parent->feeling(Empathy));
        }
    }
    if (killer >= 0 && killer_species != Species::Plant && agent.species != Species::Plant) {  // a victory: its mark, and a war's tally
        if (Bitzkey* victor = find_agent(killer)) {
            earn_mark(*victor, agent);
            tally_war(*victor, agent);
        }
    }
    deaths_ += 1;
    death_causes_[static_cast<std::size_t>(agent.species)][std::string(cause)] += 1;
    if (agent.species == Species::Plant) {
        plants_ -= 1;
    } else {
        population_ -= 1;
    }
}

void Simulation::die(Bitzkey& agent, std::string_view cause, const Bitzkey* killer, std::string_view activity) {
    if (killer && killer->species != Species::Plant && agent.species != Species::Plant) deed_seen(*killer, 0.0, &agent, VictoryDeed);
    ActingTile* tile = acting_;
    if (tile) {
        tile->deaths.push_back({&agent, std::string(cause), killer ? killer->identifier : -1, killer ? killer->species : Species::Plant,
                                std::string(activity)});
    } else {
        record_death(agent, cause, killer ? killer->identifier : -1, killer ? killer->species : Species::Plant, activity);
    }
    if (killer && !agent.womb.empty() && (killer->species == Species::Predator || killer->species == Species::Omnivore)) {
        // A hunter that killed a mother carrying young feels remorse for it.
        Bitzkey* hunter = find_agent(killer->identifier);
        if (hunter && hunter->alive() && hunter->brain) hunter->reward -= PREGNANT_REMORSE * (0.5 + hunter->feeling(Empathy));
    }
    if (killer && HUNTER_RESTRAINT > 0 && agent.species != Species::Plant && is_prey(*killer, agent)) {
        // A hunter that kills where few others of its prey are left in its sight is uneasy for it.
        Bitzkey* hunter = find_agent(killer->identifier);
        if (hunter && hunter->alive() && hunter->brain) {
            const auto restraint = [this, hunter, &agent] {
                int left = 0;
                for (const Bitzkey* other : around(*hunter, hunter->sight)) left += other != &agent && other->alive() && is_prey(*hunter, *other);
                hunter->reward -= HUNTER_RESTRAINT * std::max(0.0, 1.0 - static_cast<double>(left) / PREY_PLENTY);
            };
            if (!later(restraint)) restraint();
        }
    }
    // Its herd sees a sudden death fail; a slow one (old age, starving or the cold or heat) is not its last choice's
    // doing. Its own brain learns nothing from it, as it goes with it.
    if (agent.brain && agent.has_last_senses && !slow_death(cause)) witness(agent, -DEATH_PENALTY);
    else if (agent.brain && agent.has_last_senses && cause == "starved" && FAMINE_LESSON > 0) witness(agent, -DEATH_PENALTY * FAMINE_LESSON);  // a famine's lesson
    std::vector<std::shared_ptr<Brain>>& dead_brains = tile ? tile->dead_brains : dead_brains_;
    if (agent.brain) dead_brains.push_back(std::move(agent.brain));
    agent.memories.clear();
    agent.diary.clear();
    if (gpu_ && agent.gpu >= 0) {
        if (tile) tile->detached.push_back(agent.gpu);  // the GPUs are told once all have acted
        else gpu_->detach(agent.gpu);
        agent.gpu = -1;
    }
    for (Bitzkey::Young& young : agent.womb) {  // the young it carried die with it
        if (young.brain) dead_brains.push_back(std::move(young.brain));
    }
    agent.womb.clear();
    agent.due_turn.reset();
    agent.health = std::min(agent.health, 0.0);  // whatever the cause, a recorded death leaves it dead
    agent.died_turn = turn_;
    agent.last_action = cause;
    const double nourished = agent.species == Species::Plant ? 0.0 : std::max(0.0, 1 - agent.hunger / 100);
    agent.meat = (CARRION_MEAT + CARRION_MEAT_FOR_SIZE * agent.physique(Size)) * nourished * (cause == "killed" ? 0.5 : 1);
    agent.rot = agent.meat / std::max(1, CORPSE_TURNS - FRESH_KILL_TURNS);  // it rots once no longer fresh
    agent.portions = agent.species == Species::Plant ? 0 : 1 + agent.trait(Size);
    if (in_bounds(agent.x, agent.y)) {  // what it carried falls where it died
        add_to_pile(agent.x, agent.y, true, agent.carried_meat);
        add_to_pile(agent.x, agent.y, false, agent.carried_fruit);
        add_to_pile(agent.x, agent.y, CookedMeatPile, agent.cooked_meat);
        add_to_pile(agent.x, agent.y, CookedFruitPile, agent.cooked_fruit);
        add_to_pile(agent.x, agent.y, StonePile, agent.carried_stone);
        add_to_pile(agent.x, agent.y, BonePile, agent.carried_bone);
        add_to_pile(agent.x, agent.y, WoodPile, agent.carried_wood + (agent.species == Species::Plant ? 1 + agent.trait(Size) : 0));  // a dead plant is wood
    }
    if (in_bounds(agent.x, agent.y)) {  // and what it wielded and wore
        if (agent.weapon) drop_gear(agent.x, agent.y, static_cast<PileKind>(BoneAxePile + agent.weapon - BoneAxe), agent.weapon_uses);
        if (agent.armour) drop_gear(agent.x, agent.y, static_cast<PileKind>(BoneArmourPile + agent.armour - BoneArmour), agent.armour_uses);
        if (agent.bow) drop_gear(agent.x, agent.y, BowPile, BOW_USES - agent.bow_uses);  // as worn as it was, empty or not
        for (const Bitzkey::SpareTool& tool : agent.spare_tools) drop_gear(agent.x, agent.y, static_cast<PileKind>(BoneAxePile + tool.kind - BoneAxe), tool.uses);
    }
    agent.spare_tools.clear();
    agent.spare_hides.clear();  // the body keeps the one worn
    if (agent.wagon >= 0) {  // its wagon stands where it fell
        Wagon& wagon = wagons_[static_cast<std::size_t>(agent.wagon)];
        wagon.hitched_to = -1;
        if (in_bounds(agent.x, agent.y)) {
            wagon.x = agent.x;
            wagon.y = agent.y;
        }
        const auto park = [this, cell = cell_index(wagon.x, wagon.y), which = agent.wagon] { parked_.emplace(cell, which); };
        if (!later(park)) park();
        agent.wagon = -1;
    }
    agent.weapon = NoWeapon;
    agent.armour = NoArmour;
    agent.bow = false;
    agent.bow_uses = 0;
    agent.carried_meat = agent.carried_fruit = agent.cooked_meat = agent.cooked_fruit = agent.carried_stone = agent.carried_bone = agent.carried_wood = 0;
    if (agent.species != Species::Plant && in_bounds(agent.x, agent.y)) {
        kills_[static_cast<std::size_t>(agent.y) * width_ + agent.x].push_back(&agent);
        if (tile) ++tile->kills;
        else ++kill_count_;
    }
}

// ---------------------------------------------------------------------------------------------
// Actions

void Simulation::act(Bitzkey& agent, int action, Situation& s) {
    agent.chatter *= CHATTER_FADE;
    if (s.annoyed_by >= 0) {  // said again what it said before: held the less well (see ANNOYANCE)
        if (const Bitzkey* chatterer = find_agent(s.annoyed_by)) note_deed(agent, *chatterer, -1.0, ANNOYANCE, PlainDeed, true);
        s.annoyed_by = -1;
    }
    InitiativeTally& initiative = initiative_tally_[static_cast<std::size_t>(agent.species)];
    initiative.calls += agent.call >= FirstCall && agent.call_turn == turn_;
    initiative.babbled += s.babbled;
    initiative.babble_addressed += s.babble_addressed;
    s.babbled = s.babble_addressed = false;
    const auto feel_answered = [this](Bitzkey& agent, Bitzkey& caller, std::size_t kind) {
        if (caller.answered_turn != turn_) {
            caller.answered_turn = turn_;
            caller.answered_count = 0;
        }
        // An exchange (see CONVERSE_JOY): it answers one that answered it lately.
        const bool exchange = CONVERSE_JOY > 0 && agent.replied_to != caller.identifier && caller.replied_to == agent.identifier &&
                              caller.replied_turn >= 0 && turn_ - caller.replied_turn <= CONVERSE_WINDOW;
        agent.replied_to = caller.identifier;
        agent.replied_turn = turn_;
        if (exchange) {
            ++agent.exchanges;
            ++caller.exchanges;
            agent.reward += CONVERSE_JOY * agent.feeling(Sociability) * agent.value(TalkValue);
            caller.reward += CONVERSE_JOY * caller.feeling(Sociability) * caller.value(TalkValue);
        }
        if (caller.answered_count >= ANSWERS_A_TURN) return;
        ++caller.answered_count;
        caller.reward += ANSWERED_JOY * caller.feeling(Sociability) * caller.value(TalkValue);
        ++(kind == 0 ? initiative_tally_[static_cast<std::size_t>(caller.species)].answered_heeded
                     : initiative_tally_[static_cast<std::size_t>(caller.species)].answered_back);
    };
    for (std::size_t kind = 0; kind < s.answers.size(); ++kind) {  // those it answered feel it (see ANSWERED_JOY)
        const int from = s.answers[kind];
        s.answers[kind] = -1;
        Bitzkey* caller = from >= 0 && ANSWERED_JOY > 0 ? find_agent(from) : nullptr;
        if (!caller || caller == &agent || !caller->alive()) continue;
        // One heard from further than its tile reaches (a shout carries far) feels it once all have acted.
        if (!in_reach(*caller) && later([this, feel_answered, &agent, caller, kind] {
                if (caller->alive()) feel_answered(agent, *caller, kind);
            })) {
            continue;
        }
        feel_answered(agent, *caller, kind);
    }
    // Help tried (see HELPED_JOY): a helping deed by one that heard a caller of its kind; looked at once all have acted.
    {
        const int kind = action == Give || action == Offer || action == Tutor || action == FeedYoung ? HelpGave
                       : action == DropMeat || action == DropFruit || action == DropStone || action == DropBone || action == DropWood ? HelpDropped
                       : action == Attack || action == Defend || action == Hunt || action == Shoot ? HelpDefended
                       : action == GoNorth || action == GoSouth || action == GoEast || action == GoWest || action == WalkNorth || action == WalkSouth ||
                                 action == WalkEast || action == WalkWest || action == Revisit ? HelpLed
                                                                                               : -1;
        // Hawking (see HAWK_JOY): a move made on hearing a caller from beyond beside it.
        if (kind == HelpLed && HAWK_JOY > 0 && agent.heard_from >= 0 && agent.has_last_senses) {
            if (const Bitzkey* caller = find_agent(agent.heard_from); caller && caller != &agent) {
                const Cell at = spot(*caller);
                const int far = distance(at.x, at.y, agent.x, agent.y);
                if (far > 1) {
                    agent.hawk_to = caller->identifier;
                    agent.hawk_deed = action;
                    agent.hawk_move_turn = turn_;
                    agent.hawk_far = far;
                    agent.hawk_senses = agent.last_senses;
                }
            }
        }
        // Wooing (see WOO_JOY): a move made, ready to breed, on hearing a caller from beyond beside it.
        if (kind == HelpLed && WOO_JOY > 0 && agent.heard_from >= 0 && agent.has_last_senses && agent.can_breed()) {
            if (const Bitzkey* caller = find_agent(agent.heard_from); caller && caller != &agent) {
                const Cell at = spot(*caller);
                const int far = distance(at.x, at.y, agent.x, agent.y);
                if (far > 1) {
                    agent.woo_to = caller->identifier;
                    agent.woo_deed = action;
                    agent.woo_move_turn = turn_;
                    agent.woo_far = far;
                    agent.woo_senses = agent.last_senses;
                }
            }
        }
        if (kind >= 0 && agent.heard_from >= 0 && agent.has_last_senses && (HELPED_JOY > 0 || HELPING_JOY > 0)) {
            agent.help_to = agent.heard_from;
            agent.help_deed = action;
            agent.help_kind = kind;
            agent.help_turn = turn_;
            agent.help_pending = false;
            agent.help_senses = agent.last_senses;
        }
    }
    // Its project's step done in sight is shown to those who follow it (see INSTRUCTED_PULL); its plan open to tell.
    agent.plan_open = agent.project_aim >= 0;
    if (agent.plan_open && (agent.goal_project || agent.goal_instructed) && agent.goal_kind == GoalForDeed && action == agent.goal_target) {
        agent.shown_step = action;
        agent.shown_turn = turn_;
    }
    if (agent.call != Silent && agent.call_turn == turn_) {  // its call, as it sets about its action
        if (WOO_JOY > 0 && agent.can_breed()) agent.woo_call_turn = turn_;  // called ready to breed (see WOO_JOY)
        if (agent.call >= FirstCall) {  // whether it called ready to breed, and what it wished, for the probe (see BLIND_BREEDING)
            const std::size_t ready = agent.can_breed() ? 1 : 0;
            ++agent.calls_by_readiness[ready][static_cast<std::size_t>(agent.call - FirstCall)];
            agent.breed_wishes[ready] += agent.intent == WishBreed;
            if (WISH_WORDS > 0 && agent.intent >= 0) {  // see WISH_WORDS, WISH_HABIT_KEEP
                const int key = word_key(agent.call, agent.sounds);
                const int held = agent.wish_word[static_cast<std::size_t>(agent.intent)];
                if (WISH_HABIT_KEEP <= 0 || held == key) learn_wish_word(agent, agent.intent, key, WISH_HABIT);
            }
        }
        if (agent.call >= FirstCall) {  // its talk, for the probe (see CONVERSE_JOY)
            ++agent.talk_calls;
            agent.idle_calls += agent.hunger < 50 && agent.health > 75 && !agent.stuck && agent.struck_turn < turn_ - 1;  // no need, no danger
            agent.said_things += agent.lexicon_spoke_turn == turn_;
            agent.said_deeds += agent.deed_spoke_turn == turn_;
            agent.said_names += agent.name_spoke_turn == turn_;
            agent.said_concepts += agent.concept_spoke_turn == turn_;
        }
        if (HAWK_JOY > 0) {  // called holding a good it might offer (see HAWK_JOY)
            for (int good = 0; good < GOODS; ++good) {
                if (holds(agent, good)) {
                    agent.hawk_call_turn = turn_;
                    break;
                }
            }
        }
        if (agent.stuck) {  // called while its goal was stuck (see HELPED_JOY)
            ++agent.stuck_calls;
            agent.project_stuck_calls += agent.goal_project;
            agent.help_call_turn = turn_;
        } else if (agent.goal_kind != NoGoal) {
            ++agent.free_calls;
        }
        // each sound costs, in hunger and in stamina, the dearer the more it has called of late (see HOARSE)
        const double sounds = std::max(1, sounds_made(agent)) * (1.0 + HOARSE * agent.chatter);
        agent.hunger = std::min(100.0, agent.hunger + CALL_COST * sounds);
        agent.stamina = std::max(0.0, agent.stamina - fatigue(agent, CALL_FATIGUE * sounds));
        agent.chatter += 1.0;
        if (agent.call == AlertCall && s.alert_to) alert(agent, *s.alert_to);
    }
    const std::size_t passed = agent.trail.size();
    for (double& desire : agent.desire) desire *= DESIRE_FADE;
    const double had = possessions(agent, agent);
    const int ready_before = ready_sets(agent);
    const double hunger_before = agent.hunger;
    const Fight* fight = action != Flee ? fight_of(agent.identifier) : nullptr;
    Bitzkey* opponent = fight ? find_agent(fight->thief == agent.identifier ? fight->victim : fight->thief) : nullptr;
    if (opponent && (!in_reach(*opponent) || opponent->alive())) brawl(agent, *opponent);  // in a fight, it fights, unless it flees
    else {
        Bitzkey* caller = agent.answer_to >= 0 && turn_ - agent.answer_turn <= DAY_LENGTH ? find_agent(agent.answer_to) : nullptr;
        // A caller too far off to look at while others act is judged once all have, by what this one's far deeds did.
        ActingTile* const tile = acting_;
        const bool far = caller && !in_reach(*caller);
        if (caller && !far && !caller->alive()) caller = nullptr;
        const double caller_had = caller && !far ? caller->reward : 0.0, had_reward = agent.reward;
        if (far) {
            tile->answering = static_cast<int>(tile->answers.size());
            tile->answers.push_back({&agent, caller, 0.0, 0.0});
        }
        perform(agent, action, s);
        if (far) {
            tile->answers[static_cast<std::size_t>(tile->answering)].mine = agent.reward - had_reward;
            tile->answering = -1;
        } else if (caller) {
            answered(agent, *caller, agent.reward - had_reward, caller->reward - caller_had);
        }
    }
    const std::string_view did = agent.last_action;
    if (did == "ate" || did == "browsed" || did == "uprooted" || did == "feasted" || did == "scavenged" || did == "ate from a pile" || did == "ate what it carried") {
        agent.food_memory = Place{agent.x, agent.y, turn_};
    }
    if (did == "ate" || did == "browsed" || did == "uprooted" || did == "feasted" || did == "scavenged" || did == "ate from a pile" || did == "ate what it carried" ||
        did == "ate a seed" || did == "ate marrow") {
        agent.reward -= gluttony_unease(agent, hunger_before);  // a meal it had no need of, felt as the less gluttonous feel it
    }
    if (!agent.alive()) return;
    if (READY_JOY > 0) {  // glad to hold all that a thing it knows needs, and as sorry to break the set, but by using or giving it
        const int ready_now = ready_sets(agent);
        agent.reward += ready_worth(agent, ready_now & ~ready_before);
        const bool spent = (action >= MakeBoneAxe && action <= MakeWagon) || action == CraftArrows || action == Construct || action == BuildRoad || action == Give || action == Offer;
        if (!spent) agent.reward -= ready_worth(agent, ready_before & ~ready_now);
    }
    if (const double gained = possessions(agent, agent) - had; gained > 0) agent.reward += ENVY_JOY * envy_of(agent) * gained;  // the envious, glad of better
    if (garb_of(agent.hide) > 0) deed_seen(agent, garb_of(agent.hide), nullptr, GarbDeed);  // its garb, seen
    if (agent.rank > 0 && TITLE_REGARD > 0) deed_seen(agent, TITLE_REGARD * agent.rank, nullptr, TitleDeed);  // its title, seen
    if (agent.mark != NoMark && MARK_REGARD > 0) deed_seen(agent, mark_worth(agent.mark), nullptr, MarkDeed);  // and its mark
    if (did == "rested") {
        agent.stamina = std::min(FULL_STAMINA, agent.stamina + rest_recovery());
        return;
    }
    // Tired by what it did: each square it went (flying, the more so), each blow struck, and keeping aloft over the sea.
    // A step from a road square costs ROAD_EASE of one, and is remembered and enjoyed the more, the more it is known.
    double cells = 0.0;
    int by_road = 0;
    for (std::size_t step = passed; step < agent.trail.size(); ++step) {
        const bool road = road_at(agent.trail[step].first, agent.trail[step].second);
        cells += road ? ROAD_EASE : 1.0;
        by_road += road;
    }
    if (by_road) {
        agent.road_known = std::min(1.0, agent.road_known + static_cast<double>(by_road) / DAY_LENGTH);
        agent.reward += ROAD_JOY * agent.road_known;
    }
    if (agent.wagon >= 0) {  // its wagon follows, and each step drags it
        cells *= 1 + WAGON_DRAG;
        wagons_[static_cast<std::size_t>(agent.wagon)].x = agent.x;
        wagons_[static_cast<std::size_t>(agent.wagon)].y = agent.y;
    }
    double cost = ACTION_FATIGUE + cells * STEP_FATIGUE * (agent.terrain == Terrain::Avian ? FLIGHT_FATIGUE : 1.0);
    if (did == "attacked" || did == "pounced" || did == "defended") cost += STRIKE_FATIGUE;
    if (did == "laid road" || did == "finished a road" || did == "joined shelters by road") cost += ROAD_FATIGUE;
    if (agent.aloft_at_sea()) cost += HOVER_FATIGUE;
    agent.stamina = std::max(0.0, agent.stamina - fatigue(agent, cost));
    if (agent.aloft_at_sea() && agent.exhausted()) {
        agent.health = 0;
        die(agent, "drowned");  // too tired to stay aloft, with nowhere to land
    }
}

double Simulation::remembered(const Bitzkey& agent, const std::optional<Place>& memory) const {
    const double span = MEMORY_TURNS * agent.feeling(Memory);
    if (!memory || span <= 0) return 0.0;
    return std::max(0.0, 1 - static_cast<double>(turn_ - memory->turn) / span);
}

void Simulation::perform(Bitzkey& agent, int action, Situation& s) {
    if (agent.species != Species::Plant) discover(agent);
    {  // whom this deed is done to, for its callers' wishes (see deeds_of)
        const Bitzkey* on = action == Hunt ? s.quarry : action == Attack ? s.prey : action == Defend ? s.defend_target
                          : action == Shoot ? s.shoot_at : action == Breed ? s.mate : action == Give ? s.gift_to
                          : action == Offer ? s.trade_with : nullptr;
        agent.acted_on = on ? on->identifier : -1;
    }
    switch (action) {
        case Eat:
            if (grass_cell(agent.x, agent.y) <= 0) {  // another got here first
                agent.last_action = "found it eaten";
                break;
            }
            grass_cell(agent.x, agent.y) -= 1;
            agent.nourish(GRASS_MEAL * agent.grazing);
            if (agent.last_action == "foraged") experience(agent, ForagedMeal);
            agent.last_action = "ate";
            last_bite(agent);
            break;
        case Forage:
            move_toward(agent, s.grass->x, s.grass->y);
            agent.last_action = "foraged";
            break;
        case Browse:
            browse(agent, *s.flora);
            if (s.herd_middle && agent.last_action == "browsed") agent.reward -= SELFISH_JOY * generosity(agent);  // kept from its herd
            break;
        case Uproot:
            uproot(agent, *s.uprootable);
            break;
        case Scavenge:
            scavenge(agent, *s.carrion);
            break;
        case Feast:
            feast(agent, *s.kill);
            if (s.herd_middle && agent.last_action == "feasted") agent.reward -= SELFISH_JOY * generosity(agent);
            break;
        case Rest:
            if (s.frozen) {
                agent.last_action = "froze";  // paralysed by fear: nothing done, nothing gained
                break;
            }
            agent.hunger = std::max(0.0, agent.hunger - agent.burn / 2);  // burns less, but eases no hunger
            agent.heal(0.015);
            agent.last_action = "rested";
            if (shelter_at(agent.x, agent.y)) {  // a turn inside, remembered: it learns what a shelter is for
                agent.shelter_known = std::min(1.0, agent.shelter_known + 1.0 / DAY_LENGTH);
                note_first("rested_in_shelter", agent.species, agent.identifier);
            }
            break;
        case Court: {
            // Toward where it saw its suitor; the suitor itself is looked at only if it was seen within sight (the
            // mating call reaches further), as one further off can't come within reach this turn.
            Bitzkey& suitor = *s.suitor;
            const Cell seen = s.suitor_at.value_or(Cell{suitor.x, suitor.y});
            const bool near = distance(seen.x, seen.y, agent.x, agent.y) <= MAX_SIGHT;
            move_toward(agent, seen.x, seen.y);
            agent.last_action = "courted";
            if (near && in_reach(suitor) && suitor.alive() && distance(suitor.x, suitor.y, agent.x, agent.y) <= MATE_REACH && may_breed(agent, suitor)) {
                agent.reward += mating_joy(agent, COURT_JOY);  // courted into reach, to breed
            }
            break;
        }
        case Breed: {
            Bitzkey& mate = *s.mate;
            const std::size_t prompted = agent.heard_from == mate.identifier && turn_ - agent.heard_turn <= MATING_PROMPT ? 1 : 0;
            ++agent.breed_tries[prompted];
            if (!(mate.alive() && mate.can_breed() && agent.can_breed() && distance(mate.x, mate.y, agent.x, agent.y) <= MATE_REACH)) {
                agent.last_action = "was spurned";  // its mate died, moved off or bred with another first
                if (BLIND_BREEDING > 0 && mate.alive()) {  // asked when not ready: refused, and thought less of
                    if (REFUSED_REGARD > 0) note_deed(mate, agent, -1.0, REFUSED_REGARD, PlainDeed, true, false);
                }
                break;
            }
            ++agent.breed_bred[prompted];
            agent.last_action = "mated";  // before breeding, so a parent that dies of it says so
            breed(agent, mate);
            break;
        }
        case Hunt: {
            Bitzkey& quarry = *s.quarry;
            const Cell at = spot(quarry);  // where it stood when acting began, if too far to look at now
            move_toward(agent, at.x, at.y, agent.pace() + (agent.species == Species::Predator ? HUNT_STEPS : 0));  // predators chase further
            agent.last_action = "hunted";
            if (in_reach(quarry) && quarry.alive() && distance(quarry.x, quarry.y, agent.x, agent.y) <= 1) {
                attack(agent, quarry, "hunting");
                if (agent.alive()) agent.last_action = "pounced";
            }
            break;
        }
        case Attack:
            if (!(in_reach(*s.prey) && s.prey->alive() && distance(s.prey->x, s.prey->y, agent.x, agent.y) <= 1)) {
                agent.last_action = "missed";  // it fell or got away first
                break;
            }
            attack(agent, *s.prey);
            break;
        case Defend:
            if (!in_reach(*s.defend_target)) {  // too far to look at while others act: shot at once all have, or charged where it stood
                if (agent.bow_uses > 0) {
                    shoot(agent, *s.defend_target, false);
                } else {
                    move_toward(agent, s.defend_target->was_x, s.defend_target->was_y);
                    agent.last_action = "charged";
                }
                break;
            }
            if (!s.defend_target->alive()) {
                agent.last_action = "missed";
                break;
            }
            {
                const bool strikes = agent.species != Species::Grazer || agent.trait(Strength) > GRAZER_DEFENCE_STRENGTH;
                if (agent.bow_uses > 0 && (!strikes || distance(s.defend_target->x, s.defend_target->y, agent.x, agent.y) > 1)) {  // shot at: out of reach, or too weak to strike
                    shoot(agent, *s.defend_target, false);
                    break;
                }
            }
            if (distance(s.defend_target->x, s.defend_target->y, agent.x, agent.y) > 1) {  // out of reach, with no arrows: charged
                move_toward(agent, s.defend_target->x, s.defend_target->y);
                agent.last_action = "charged";
                if (distance(s.defend_target->x, s.defend_target->y, agent.x, agent.y) > 1) break;  // and struck, once there
            }
            defend(agent, *s.defend_target, s.for_herd);
            break;
        case Herd:
            move_toward(agent, s.herd_middle->x, s.herd_middle->y);
            agent.last_action = "herded";
            break;
        case StoreFood:
            provision(agent, *s.store);
            break;
        case Cache:
            cache_food(agent);
            break;
        case CraftArrows:
            craft_arrows(agent, *s.fletch_for);
            break;
        case Revisit:
            move_toward(agent, s.revisit->x, s.revisit->y);
            agent.last_action = "revisited";
            break;
        case FeedYoung:
            feed_young(agent, s.young);
            break;
        case Teach:
            teach(agent, *s.student);
            break;
        case Tutor:
            tutor(agent, *s.pupil, s.lesson);
            break;
        case Address:
            agent.last_action = speak_beside(agent, *s.addressee) ? "spoke to one" : "went to speak to one";
            break;
        case Learn:
            agent.last_action = speak_beside(agent, *s.learn_by) ? "said a word back" : "went to say a word back";
            break;
        case Challenge: {  // a leader of its own group challenged, beside it (see CHALLENGE_GLORY)
            Bitzkey* leader = s.challenge_to;
            if (!leader || agent.humbled_until > turn_) {
                agent.last_action = "had none to challenge";
                break;
            }
            const Cell at = spot(*leader);
            const int away = distance(at.x, at.y, agent.x, agent.y);
            if (away > 1) move_toward(agent, at.x, at.y, std::min(agent.pace(), away - 1));
            if (distance(at.x, at.y, agent.x, agent.y) <= 1 && in_reach(*leader) && leader->alive() && !fight_of(leader->identifier)) {
                begin_fight({agent.identifier, leader->identifier, CHALLENGE_FIGHT, false});
                ++agent.challenges_made;
                agent.last_action = "challenged a leader";
                note_first("challenged_a_leader", agent.species, agent.identifier);
            } else {
                agent.last_action = "went to challenge";
            }
            break;
        }
        case Confide: {  // its plan shared with one beside it (see CONFIDE_SHARE)
            if (!s.addressee || agent.project_aim < 0) {
                agent.last_action = "had no plan to share";
                break;
            }
            const bool beside = speak_beside(agent, *s.addressee);
            agent.last_action = beside ? "shared its plan" : "went to share its plan";
            if (!beside) break;
            ++agent.confided;
            const int from = agent.identifier, to = s.addressee->identifier, aim = agent.project_aim, dir = agent.project_dir;
            const int x = agent.project_x, y = agent.project_y, group = agent.project_group, idea = agent.project_concept;
            const double worth = agent.aim_value[static_cast<std::size_t>(aim)];
            std::vector<LexiconWord> deed_words, thing_words;  // the words its plan and goal need (see CONFIDE_WORDS)
            if (CONFIDE_WORDS) {
                for (const LexiconWord& word : agent.deeds) {
                    if (word.thing >= 0 && word.thing < ACTION_COUNT &&
                        (agent.project_deeds[static_cast<std::size_t>(word.thing)] > 0 || (agent.goal_kind == GoalForDeed && agent.goal_target == word.thing)))
                        deed_words.push_back(word);
                }
                for (const LexiconWord& word : agent.lexicon) {
                    if (word.thing >= 0 && word.thing < OUTSIDE_SEEN &&
                        (agent.project_things[static_cast<std::size_t>(word.thing)] > 0 || (agent.goal_kind == GoalForThing && agent.goal_target == word.thing)))
                        thing_words.push_back(word);
                }
            }
            const auto steps = CONFIDE_STEPS ? agent.project_deeds : std::array<double, ACTION_COUNT>{};  // what moves its aim (see CONFIDE_STEPS)
            const auto step_things = CONFIDE_STEPS ? agent.project_things : std::array<double, OUTSIDE_SEEN>{};
            const auto shown = shown_values(agent);  // see VALUE_TEACH
            std::vector<LexiconWord> idea_words;  // its words for its aim and the value it feels most (see CONCEPTS_SIZE)
            if (const auto word = concept_word(agent, aim)) idea_words.push_back(*word);
            if (const auto word = concept_word(agent, top_value_concept(agent))) idea_words.push_back(*word);
            const auto share = [this, from, to, aim, dir, x, y, group, idea, worth, deed_words, thing_words, steps, step_things, shown, idea_words] {
                Bitzkey* other = find_agent(to);
                const Bitzkey* teller = find_agent(from);
                if (!other || !other->alive() || !teller) return;
                const double regard = std::clamp(regard_for(*other, *teller), 0.0, 1.0);
                other->aim_value[static_cast<std::size_t>(aim)] += std::clamp(CONFIDE_SHARE, 0.0, 1.0) * worth * regard;
                ++other->confided_to;
                teach_values(*other, shown, family(*other, *teller) ? 1.0 : regard);
                if (family(*other, *teller) || regard_for(*other, *teller) > 0) {
                    for (const LexiconWord& word : idea_words) take_concept(*other, word, family(*other, *teller) ? LEXICON_FAMILY : regard, heard_voice(*other, *teller));
                }
                for (const bool deed : {true, false}) {  // its words, taken up as words settled are, and counted when they are
                    LexiconTally& tally = (deed ? deed_tally_ : lexicon_tally_)[static_cast<std::size_t>(other->species)];
                    for (const LexiconWord& word : deed ? deed_words : thing_words) {
                        const long long before = tally.agreed + tally.overridden;
                        accord(*other, *teller, word.call, word.sounds, deed ? PointSelf : word.thing, false, deed ? word.thing : -1);
                        tally.confided += tally.agreed + tally.overridden - before;
                    }
                }
                if (other->project_aim >= 0 && !other->project_confided) return;  // its own project kept
                other->project_aim = aim;
                other->project_dir = dir;
                other->project_x = x;
                other->project_y = y;
                other->project_group = group;
                other->project_concept = idea;
                other->project_turn = other->project_progress_turn = turn_;
                other->project_last = aim_measure(*other, aim, x, y, group, idea, sight_now(*other));
                other->project_confided = true;
                other->project_from = from;
                other->project_deeds = steps;
                other->project_things = step_things;
            };
            if (!later(share)) share();
            break;
        }
        case TakeMeat:
            take_meat(agent, s);
            break;
        case TakeFruit:
            take_fruit(agent, s);
            break;
        case DropMeat:
            if (agent.carried_meat > 0) {
                --agent.carried_meat;
                add_to_pile(agent.x, agent.y, true);
            } else if (agent.cooked_meat > 0) {
                --agent.cooked_meat;
                add_to_pile(agent.x, agent.y, CookedMeatPile);
            } else {  // gone since it chose: spoilt, eaten or passed on
                agent.last_action = "had nothing to drop";
                break;
            }
            ++carrying[MeatDropped];
            agent.last_action = "dropped meat";
            break;
        case DropFruit:
            if (agent.carried_fruit > 0) {
                --agent.carried_fruit;
                add_to_pile(agent.x, agent.y, false);
            } else if (agent.cooked_fruit > 0) {
                --agent.cooked_fruit;
                add_to_pile(agent.x, agent.y, CookedFruitPile);
            } else {
                agent.last_action = "had nothing to drop";
                break;
            }
            ++carrying[FruitDropped];
            agent.last_action = "dropped fruit";
            break;
        case TakeStone:
            take_material(agent, *s.stone_pile, StonePile, agent.carried_stone);
            break;
        case TakeBone:
            take_material(agent, *s.bone_pile, BonePile, agent.carried_bone);
            break;
        case TakeWood:
            take_material(agent, *s.wood_pile, WoodPile, agent.carried_wood);
            break;
        // A friend crafting beside it may have used what it carried since it chose: then it has nothing to drop.
        case DropStone:
            if (agent.carried_stone <= 0) {
                agent.last_action = "had nothing to drop";
                break;
            }
            --agent.carried_stone;
            add_to_pile(agent.x, agent.y, StonePile);
            agent.last_action = "dropped stone";
            break;
        case DropBone:
            if (agent.carried_bone <= 0) {
                agent.last_action = "had nothing to drop";
                break;
            }
            --agent.carried_bone;
            add_to_pile(agent.x, agent.y, BonePile);
            agent.last_action = "dropped bone";
            break;
        case DropWood:
            if (agent.carried_wood <= 0) {
                agent.last_action = "had nothing to drop";
                break;
            }
            --agent.carried_wood;
            add_to_pile(agent.x, agent.y, WoodPile);
            agent.last_action = "dropped wood";
            break;
        case Dress:
            dress(agent, *s.dressable);
            break;
        case MakeBoneAxe:
        case MakeClub:
        case MakeStoneAxe:
        case MakeBoneArmour:
        case MakeWoodArmour:
        case MakeBow:
        case MakeWagon:
            make_gear(agent, action);
            break;
        case Shoot:
            shoot(agent, *s.shoot_at, false);
            break;
        case Practise:
            shoot(agent, *s.practise_on, true);
            break;
        case Cut:
            cut(agent, *s.timber);
            break;
        case Dig:
            dig(agent);
            break;
        case EatSeed:
            eat_seed(agent);
            break;
        case PlantSeed:
            plant_seed(agent);
            break;
        case Construct:
            construct(agent);
            break;
        case BuildRoad:
            build_road(agent);
            break;
        case EatMarrow:
            eat_marrow(agent);
            break;
        case Skin:
            skin(agent, *s.dressable);
            break;
        case Demand:
            count_gear(agent, *s.claim_from, Demand);
            demand(agent, *s.claim_from, s.claim);
            break;
        case Steal:
            count_gear(agent, *s.claim_from, Steal);
            steal(agent, *s.claim_from, s.claim);
            break;
        case Give:
            give(agent, *s.gift_to, s.gift);
            break;
        case Offer:
            offer(agent, *s.trade_with, s.wanted, s.offered);
            break;
        case Fertilize:
            fertilize(agent);
            break;
        case LightFire:
            light_fire(agent);
            break;
        case FeedFire:
            feed_fire(agent, *s.fire);
            break;
        case Cook:
            cook(agent, s);
            break;
        case Hitch:
            hitch(agent, s.wagon_near);
            break;
        case Unhitch:
            unhitch(agent);
            break;
        case TakeGear:
            take_gear(agent, s);
            break;
        case DropWeapon:
            drop_gear(agent.x, agent.y, static_cast<PileKind>(BoneAxePile + agent.weapon - BoneAxe), agent.weapon_uses);
            agent.weapon = NoWeapon;
            agent.weapon_uses = 0;
            arrange(agent);  // another it carries to hand
            if (!agent.wielding()) agent.reward -= DON_JOY * TOOL_JOY;  // as glum as gaining it was glad, unless a bow is still in hand
            agent.last_action = "dropped gear";
            break;
        case DropArmour:
            drop_gear(agent.x, agent.y, static_cast<PileKind>(BoneArmourPile + agent.armour - BoneArmour), agent.armour_uses);
            agent.armour = NoArmour;
            agent.armour_uses = 0;
            agent.reward -= DON_JOY * ARMOUR_JOY;  // as glum as gaining it was glad
            agent.last_action = "dropped gear";
            break;
        case EatPile:
            eat_pile(agent, s);
            break;
        case EatCarried:
            eat_carried(agent);
            if (s.herd_middle && agent.last_action == "ate what it carried") agent.reward -= SELFISH_JOY * generosity(agent);
            break;
        case GoNorth:
        case GoSouth:
        case GoEast:
        case GoWest:
        case WalkNorth:
        case WalkSouth:
        case WalkEast:
        case WalkWest: {
            const Heading& heading = HEADINGS[static_cast<std::size_t>(action - GoNorth)];
            const int cells = heading.walk ? 1 : agent.pace();
            int moved = 0, spent = 0;  // as far as it goes before the map's edge (north and south) or a full square
            for (int step = 1; step <= cells; ++step) {
                const int x = py_mod(agent.x + heading.dx * step, width_), y = agent.y + heading.dy * step;
                if (y < 0 || y >= height_ || !can_enter(agent, Cell{x, y}) || room_in(Cell{x, y}, &agent) < agent.space()) break;
                moved = step;
                spent += slowness(x, y);  // a thicket or a river takes longer (see THICKET_SLOW, RIVER_SLOW)
                if (spent >= cells) break;
            }
            if (moved) move(agent, py_mod(agent.x + heading.dx * moved, width_), agent.y + heading.dy * moved);
            if (heading.walk) {
                agent.hunger = std::max(0.0, agent.hunger - agent.burn * WALK_REST);  // burns less, but eases no hunger
            } else {
                effort(agent, moved);
                exhausted(agent);
            }
            if (moved) agent.reward += CURIOSITY_JOY * agent.feeling(Curiosity);  // setting off pleases the curious; walking into a wall doesn't
            agent.last_action = heading.went;
            break;
        }
        case Flee:
            if (s.hunter && garb_of(agent.hide) > 0) deed_seen(agent, 0.0, nullptr, LieDeed);  // a warrior's garb, running from a fight
            // Cowardice: fleeing a fight it is in, or the blows of one of its own kind, not a hunter's.
            if (fight_of(agent.identifier) || (s.assailant && same_kind(agent, *s.assailant))) deed_seen(agent, 0.0, nullptr, CowardDeed);
            if (s.hunter) move_away(agent, spot(*s.hunter));
            else move_toward(agent, std::clamp(2 * agent.x - s.fire->x, 0, width_ - 1), std::clamp(2 * agent.y - s.fire->y, 0, height_ - 1));
            agent.last_action = s.panic ? "panicked" : "fled";
            break;
    }
}

void Simulation::browse(Bitzkey& agent, Bitzkey& plant) {
    move_toward(agent, plant.x, plant.y);
    if (distance(plant.x, plant.y, agent.x, agent.y) > 1 || !plant.alive() || fruit_left(plant) <= 0) {
        agent.last_action = "sought plants";
        return;
    }
    agent.nourish((PLANT_MEAL + PLANT_MEAL_FOR_SIZE * plant.physique(Size)) * agent.browsing * plant_yield(plant));
    plant.fruit = fruit_left(plant) - 1;  // a fruit picked, the plant unhurt
    plant.picked_by = agent.identifier;
    tend(plant.x, plant.y);
    agent.reward += HARVEST_JOY;
    agent.last_action = "browsed";
    deed_seen(agent, 0.0, nullptr, CultureDeed, -1, SowingCulture);  // fruit picked without uprooting
    if (plant.physique(Weapons) > 0) defend(plant, agent);  // a plant can't flee, but an armed one strikes back
    last_bite(agent);
}

void Simulation::add_scruples(const Bitzkey& agent, Values& valued, const Situation& s) const {
    const double empathy = EMPATHY_SCRUPLE * agent.feeling(Empathy), tolerance = TOLERANCE_SCRUPLE * agent.feeling(Tolerance);
    valued[Uproot] -= empathy;
    if (s.timber && arable_at(s.timber->x, s.timber->y)) valued[Cut] -= empathy;  // a farmed plant; a wild one is fair game
    const auto tender = [](const Bitzkey* one) { return one && (one->infant() || !one->womb.empty()); };
    if (agent.species == Species::Predator) {
        if (tender(s.quarry)) valued[Hunt] -= empathy;
        if (tender(s.prey)) valued[Attack] -= empathy;
        if (tender(s.kill)) valued[Feast] -= empathy;
    }
    if (s.quarry && !is_prey(agent, *s.quarry)) valued[Hunt] -= tolerance;  // a foe, not food
    if (s.prey && !is_prey(agent, *s.prey)) valued[Attack] -= tolerance;
}

double Simulation::duty(const Bitzkey& agent) {
    const double bond = (agent.feeling(Loyalty) + agent.feeling(Kinship) + agent.feeling(Sociability)) / 3.0;
    return std::clamp(TRAIT_MAX * bond * (1.0 - agent.feeling(Dominance)), 0.0, static_cast<double>(TRAIT_MAX));
}

double Simulation::gluttony(const Bitzkey& agent) {
    return std::clamp(0.5 + 0.5 * agent.feeling(Appetite) - 0.5 * agent.feeling(Kinship), 0.0, 1.0);
}

double Simulation::gluttony_unease(const Bitzkey& agent, double hunger_before) {
    const double sated = std::clamp(1.0 - hunger_before / GLUTTONY_HUNGER, 0.0, 1.0);  // 1 not hungry at all, 0 at GLUTTONY_HUNGER
    return GLUTTONY_UNEASE * (1.0 - gluttony(agent)) * sated;
}

double Simulation::generosity(const Bitzkey& agent) {
    return std::max({agent.feeling(Patience), agent.feeling(Sociability), agent.feeling(Empathy)}) -
           std::max({agent.feeling(Dominance), agent.feeling(Aggression), agent.feeling(Appetite)});
}

std::optional<Cell> Simulation::herd_store(const Bitzkey& agent, Cell middle, int sight) const {
    std::optional<Cell> best;
    int best_far = 0;
    const Side side = tie_side(agent);
    for (const Offset& offset : SEEN_WITHIN[static_cast<std::size_t>(sight)]) {
        const int x = agent.x + side.x * offset.dx, y = agent.y + side.y * offset.dy;
        if (!in_bounds(x, y)) continue;
        if (pile_at(x, y, MeatPile) <= 0 && pile_at(x, y, FruitPile) <= 0 && pile_at(x, y, CookedMeatPile) <= 0 &&
            pile_at(x, y, CookedFruitPile) <= 0 && fire_at(x, y) <= turn_ && !shelter_at(x, y)) {
            continue;
        }
        const int far = distance(x, y, middle.x, middle.y);
        if (!best || far < best_far) {
            best = Cell{x, y};
            best_far = far;
        }
    }
    return best ? best : std::optional<Cell>(middle);
}

void Simulation::provision(Bitzkey& agent, Cell store) {
    const int reach = fire_at(store.x, store.y) > turn_ ? 1 : 0;  // beside a fire, else on the store itself
    if (distance(store.x, store.y, agent.x, agent.y) > reach) move_toward(agent, store.x, store.y);
    if (distance(store.x, store.y, agent.x, agent.y) > reach) {
        agent.last_action = "carried food to its herd";
        return;
    }
    if (agent.carried_meat + agent.carried_fruit + agent.cooked_meat + agent.cooked_fruit <= 0) {  // gone since it chose
        agent.last_action = "had nothing to store";
        return;
    }
    add_to_pile(agent.x, agent.y, true, agent.carried_meat);
    add_to_pile(agent.x, agent.y, false, agent.carried_fruit);
    add_to_pile(agent.x, agent.y, CookedMeatPile, agent.cooked_meat);
    add_to_pile(agent.x, agent.y, CookedFruitPile, agent.cooked_fruit);
    carrying[MeatDropped] += agent.carried_meat + agent.cooked_meat;
    carrying[FruitDropped] += agent.carried_fruit + agent.cooked_fruit;
    agent.carried_meat = agent.carried_fruit = agent.cooked_meat = agent.cooked_fruit = 0;
    agent.reward += SHARE_JOY * generosity(agent);  // glad to share, or, the greedy, uneasy
    const auto shared = [this, &agent] {  // a friend there to share with: glad by its kinship, greedy or not
        for (const Bitzkey* other : around(agent, agent.sight)) {
            if (other != &agent && other->alive() && is_friend(agent, *other)) {
                agent.reward += KIN_SHARE_JOY * agent.feeling(Kinship);
                break;
            }
        }
    };
    if (!later(shared)) shared();
    if (STASH_MEMORY > 0 && agent.told_from < 0) {  // its own store remembered (see STASH_MEMORY), not over a place it was told and is following
        const int meat = pile_at(agent.x, agent.y, MeatPile), fruit = pile_at(agent.x, agent.y, FruitPile);
        if (meat + fruit > 0) {
            agent.told_kind = meat >= fruit ? MeatPile : FruitPile;
            agent.told_x = agent.x;
            agent.told_y = agent.y;
            agent.told_until = turn_ + STASH_MEMORY;
        }
    }
    agent.last_action = "stored food for its herd";
    note_first("stored_food", agent.species, agent.identifier);
}

void Simulation::uproot(Bitzkey& agent, Bitzkey& plant) {
    if (!plant.alive()) {  // another got to it first
        agent.last_action = "sought plants";
        return;
    }
    const double feast = FRESH_KILL_MEALS * (KILL_MEAL + KILL_MEAL_FOR_SIZE * plant.physique(Size));  // on a body of its size
    agent.nourish(UPROOT_MEALS * feast * plant_yield(plant));
    plant.health -= UPROOT_BITE;
    plant.cooldown = PLANT_RECOVERY;
    agent.reward -= UPROOT_SORROW * (0.5 + agent.feeling(Empathy));  // sorry to have torn into it
    agent.last_action = "uprooted";
    if (!plant.alive()) {
        die(plant, "uprooted", &agent, "uprooting");
    } else if (plant.physique(Weapons) > 0) {
        defend(plant, agent);
    }
    last_bite(agent);
}

void hope_for_untried(const Bitzkey& agent, Values& valued, std::span<const int> options) {
    if (UNTRIED_HOPE <= 0) return;
    double total = 0.0;
    int tried = 0;
    for (const int option : options) {
        if (!agent.last_tried[static_cast<std::size_t>(option)]) continue;
        total += valued[option];
        ++tried;
    }
    if (!tried) return;  // nothing to hope by: all is new to it
    const double hoped = UNTRIED_HOPE * total / tried;
    for (const int option : options) {
        if (!agent.last_tried[static_cast<std::size_t>(option)]) valued[option] = std::max(valued[option], hoped);
    }
}

void add_instincts(const Bitzkey& agent, Values& valued, std::span<const int> options, double hunger, double hungriest_young) {
    if (agent.species == Species::Predator) {  // the instinct to hunt, on top of what its brain has learnt
        const double urge = HUNTING_INSTINCT * std::min(1.0, hunger / 100);
        valued[Hunt] += urge;
        valued[Attack] += urge;
        valued[Feast] += BLOODLUST;  // bloodlust: a fresh kill in sight is hard to pass by
    }
    double call = agent.species == Species::Predator  ? MATING_CALL
                  : agent.species == Species::Omnivore ? OMNIVORE_MATING_CALL
                                                       : 0.0;
    if (agent.generation == 0) call += FIRST_BREEDING_INSTINCT;  // the first of a world, their brains untrained, have an instinct to breed besides
    if (call > 0 && agent.can_breed()) {
        // The mating call: to breed if it can, else to court a mate it seeks.
        const bool can = std::find(options.begin(), options.end(), Breed) != options.end();
        if (can || BLIND_BREEDING <= 0) valued[can ? Breed : Court] += call;  // blind: no seeking a mate it cannot see is ready
    }
    const double scavenger = agent.scavenger();
    valued[Scavenge] += CARRION_CRAVING * scavenger;  // a carrion-eater's craving
    valued[Hunt] -= CARRION_AVERSION * scavenger;      // and its aversion to killing for itself
    valued[Attack] -= CARRION_AVERSION * scavenger;
    valued[Herd] += LOYALTY_PULL * agent.feeling(Loyalty);  // loyalty: keeping to its herd
    valued[Offer] += SOCIABLE_TRADE * agent.feeling(Sociability);  // sociability: trading
    if (agent.infant()) valued[Herd] += INFANT_HERDING;      // an infant keeps close to its kind
    if (std::find(options.begin(), options.end(), FeedYoung) != options.end()) {
        // The instinct to feed its hungry young: closing on the best of its other options, however much those are worth.
        double best = -1e300;
        for (const int option : options) {
            if (option != FeedYoung) best = std::max(best, valued[option]);
        }
        const double gap = options.size() > 1 ? std::max(0.0, best - valued[FeedYoung]) : 0.0;
        valued[FeedYoung] += PARENTAL_INSTINCT * (0.5 + agent.feeling(Empathy)) * hungriest_young / 100 * gap;
    }
}

void Simulation::feed_young(Bitzkey& parent, const std::vector<Bitzkey*>& young) {
    // Its infants within its sight are fed full, at no cost to it, and it is glad of it, the more the hungrier they
    // were. Its young may lie in other tiles, so a parent feeds them once every tile has acted.
    parent.last_action = "fed its young";
    if (acting_) {
        acting_->feeding.emplace_back(&parent, young);
        return;
    }
    for (Bitzkey* child : young) {
        if (!child->alive()) continue;
        parent.reward += FEEDING_JOY * (0.5 + parent.feeling(Empathy)) * std::min(100.0, child->hunger) / 100;
        child->hunger = 0;
        note_deed(*child, parent, FEEDING_DEED);
        deed_seen(parent, FEEDING_DEED, child);
        parent.reward += help_felt(parent, regard_for(parent, *child));
    }
}

bool Simulation::first_chance(const Bitzkey& elder, const Bitzkey& student) const {
    return student.infant() && !student.infant_taught && (student.mother == elder.identifier || student.father == elder.identifier);
}

bool Simulation::willing_student(const Bitzkey& elder, const Bitzkey& student) const {
    // An infant, once, from a parent beside it, whatever their years: its first chance at tutelage.
    if (elder.brain && student.brain && first_chance(elder, student)) return !resting_time(student);
    // Its elder feeble with age; and it bright enough, awake, trusting enough, never taught, young enough for this elder,
    // and with nothing against it.
    if (!elder.brain || !student.brain || elder.age <= AGEING * elder.lifespan || student.inborn[Intellect] < STUDENT_INTELLECT ||
        student.age > STUDENT_AGE * elder.age || student.taught_by >= 0 ||
        student.feeling(Trust) < STUDENT_TRUST || resting_time(student)) {
        return false;
    }
    return std::none_of(student.known.begin(), student.known.end(), [&](const Acquaintance& known) {
        return known.identifier == elder.identifier && known.regard < 0;
    });
}

void Simulation::teach(Bitzkey& elder, Bitzkey& student) {
    elder.last_action = "taught";
    (acting_ ? acting_->teaching : teachings_).emplace_back(&elder, &student);
}

void Simulation::teach_all() {
    // Last in the turn: a student's brain leaves the GPUs only once the lessons queued for it are learnt.
    // Every elder's brain comes back from the GPUs in one fetch, as each has learnt since any earlier look this turn.
    std::vector<Bitzkey*> elders;
    for (const auto& [elder, student] : teachings_) {
        if (elder->alive() && student->alive() && elder->synced != -1) {
            elder->synced = -1;
            elders.push_back(elder);
        }
    }
    sync(elders);
    for (const auto& [elder, student] : teachings_) {
        const bool first = first_chance(*elder, *student);
        if (!elder->alive() || !student->alive() || (!first && student->taught_by >= 0)) continue;  // a student is the first teacher's
        Bitzkey* const taught[] = {elder};
        if (elder->synced != turn_) sync(taught);  // taught itself this turn, it has a brain not yet fetched
        // Its elder's brain, cut to the student's own, as its inborn intellect makes it; what it knew is gone.
        student->brain = std::make_shared<Brain>(elder->brain->resized(student->brain->depth(), student->brain->width()));
        if (first) student->infant_taught = true;
        else student->taught_by = elder->identifier;
        for (std::size_t craft = 0; craft < student->craft_source.size(); ++craft) {  // each recipe it had not, from its teacher
            if (!(elder->crafts >> craft & 1) || (student->crafts >> craft & 1)) continue;
            student->craft_source[craft] = first ? 2 : 3;
            // A teacher taught before chains were kept still counts as one link.
            const int chain = std::max(elder->craft_chain[craft], elder->craft_source[craft] >= 2 ? 1 : 0) + 1;
            student->craft_chain[craft] = chain;
            const std::string_view name = ACTIONS[MakeBoneAxe + craft];
            note_first(first ? "taught_by_parent" : "taught_by_elder", student->species, student->identifier, name);
            for (const int noted : {2, 3, 5, 10, 20, 50, 100}) {
                if (chain == noted) note_first("chain_" + std::to_string(noted), student->species, student->identifier, name);
            }
        }
        student->crafts |= elder->crafts;  // and what it can make, as far as it has got at each
        for (std::size_t craft = 0; craft < elder->craft_tries.size(); ++craft) {
            student->craft_tries[craft] = std::max(student->craft_tries[craft], elder->craft_tries[craft]);
        }
        if (gpu_ && student->gpu >= 0) {
            gpu_->detach(student->gpu);
            student->gpu = -1;
            attach(*student);
        }
        student->synced = -1;
        elder->reward += TEACHING_JOY * (0.5 + elder->feeling(Empathy));
        note_deed(*student, *elder, TEACHING_DEED, 1.0, SkillDeed);
        deed_seen(*elder, TEACHING_DEED, student, SkillDeed);
        elder->reward += help_felt(*elder, regard_for(*elder, *student));
    }
    teachings_.clear();
}

void Simulation::alert(Bitzkey& agent, const Bitzkey& about) {
    // Its herd within its sight: a grazer alerts them to the hunter it sees, so they may flee it from further
    // than they would; a hunter to the fresh kill it sees, so they may come to feast on it. A herd-mate heeds
    // it only from TRUST_REACH times its trust times its own sight away, or nearer.
    if (acting_) {
        acting_->alerts.emplace_back(&agent, &about);
        return;
    }
    bool heeded = false;
    for (Bitzkey* other : around(agent, agent.sight)) {
        if (!herd_mate(agent, *other)) continue;
        const double regard = regard_for(*other, agent);
        if (regard <= -REGARD_STRONG) {  // no word of an enemy's is believed
            ++regard_counts[AlertsRefused];
            continue;
        }
        const double trust = other->feeling(Trust);
        const double belief = regard >= REGARD_STRONG ? trust + regard * (0.5 + trust) : trust;  // a friend's carries further
        if (distance(other->x, other->y, agent.x, agent.y) > TRUST_REACH * belief * other->sight) continue;
        ++regard_counts[regard >= REGARD_STRONG ? AlertsFromFriends : AlertsFromOthers];
        heeded = true;
        note_deed(*other, agent, ALERT_DEED);
        if (agent.species == Species::Grazer) {
            if (!other->alarm) other->alarm = about.identifier;
        } else {
            other->kill_alert = Cell{about.x, about.y};
        }
    }
    if (heeded) {  // a pleasure only when a herd-mate took it in, and its call's own
        agent.reward += ALERT_JOY;
        agent.call_pleasure += ALERT_JOY;
    }
}

void Simulation::scavenge(Bitzkey& agent, Bitzkey& corpse) {
    // Go to the carrion and, once alongside, eat a portion, its share of the meat left; a carrion-eater's
    // gut gets the most from it. The last portion eaten, the body is gone.
    move_toward(agent, corpse.x, corpse.y);
    if (distance(corpse.x, corpse.y, agent.x, agent.y) > 1 || corpse.portions <= 0) {
        agent.last_action = "sought carrion";
        return;
    }
    const double bite = corpse.meat / corpse.portions;
    corpse.meat -= bite;
    agent.nourish(bite * agent.digestion, true);
    agent.last_action = "scavenged";
    eat_portion(corpse);
}

void Simulation::feast(Bitzkey& agent, Bitzkey& corpse) {
    // Go to the fresh kill and, once alongside, eat a portion of it: a whole feast, FRESH_KILL_MEALS times
    // the meal of making the kill, so a large body is many feasts. It isn't scavenging; the carrion left
    // shrinks by the portion's share. The last portion eaten, the body is gone.
    move_toward(agent, corpse.x, corpse.y);
    if (distance(corpse.x, corpse.y, agent.x, agent.y) > 1 || !fresh(corpse) || corpse.meat <= 0 || corpse.portions <= 0) {
        agent.last_action = "sought a kill";  // out of reach, or already eaten
        return;
    }
    agent.nourish(FRESH_KILL_MEALS * (KILL_MEAL + KILL_MEAL_FOR_SIZE * corpse.physique(Size)), true);
    if (agent.species == Species::Predator) agent.reward += FEAST_JOY;
    corpse.meat -= corpse.meat / corpse.portions;
    agent.last_action = "feasted";
    eat_portion(corpse);
}

void Simulation::go_fallow() {
    if (FALLOW_YEARS <= 0) return;
    const double untended = FALLOW_YEARS * YEAR_LENGTH;
    for (std::size_t cell = 0; cell < arable_.size(); ++cell) {
        if (arable_[cell] && turn_ - tended_[cell] >= untended) arable_[cell] = fertilized_[cell] = 0;
    }
}

void Simulation::spoil_piles() {
    const double life = PILE_LASTS * CORPSE_TURNS;
    for (const PileKind kind : {MeatPile, FruitPile}) {
        std::vector<int>& piles = piles_[kind];
        const std::vector<int>& turns = pile_turns_[kind];
        for (std::size_t cell = 0; cell < piles.size(); ++cell) {
            if (piles[cell] > 0 && !shelters_[cell] && turn_ - turns[cell] >= life) {
                carrying[Spoiled] += piles[cell];
                piles[cell] = 0;
            }
        }
    }
    for (std::size_t cell = 0; cell < sites_.size(); ++cell) {
        if (!sites_[cell] || turn_ - site_turns_[cell] < SITE_TURNS) continue;
        const int x = static_cast<int>(cell % width_), y = static_cast<int>(cell / width_);
        const int stone = site_stone_[cell], wood = sites_[cell] - stone;
        sites_[cell] = site_stone_[cell] = 0;  // fallen in, its stone and wood lie where it stood
        add_to_pile(x, y, StonePile, stone);
        add_to_pile(x, y, WoodPile, wood);
    }
    for (const PileKind kind : {BonePile, WoodPile}) {
        std::vector<int>& piles = piles_[kind];
        for (std::size_t cell = 0; cell < piles.size(); ++cell) {
            if (piles[cell] > 0 && !shelters_[cell] && turn_ - pile_turns_[kind][cell] >= life * WOOD_LASTS) piles[cell] = 0;  // rotted away
        }
    }
}

bool Simulation::take_cooked(Bitzkey& agent, Cell pile, bool meat) {
    const PileKind kind = meat ? CookedMeatPile : CookedFruitPile;
    move_toward(agent, pile.x, pile.y);
    if (distance(pile.x, pile.y, agent.x, agent.y) > 1 || pile_at(pile.x, pile.y, kind) <= 0) {
        agent.last_action = "sought a pile";
        return true;
    }
    add_to_pile(pile.x, pile.y, kind, -1);
    ++(meat ? agent.cooked_meat : agent.cooked_fruit);
    agent.last_action = "took cooked food";
    return true;
}

void Simulation::take_meat(Bitzkey& agent, Situation& s) {
    if (!s.meat_pile && !s.kill) {
        take_cooked(agent, *s.eat_meat, true);
        return;
    }
    const auto far = [&](int x, int y) { return distance(x, y, agent.x, agent.y); };
    if (s.meat_pile && (!s.kill || far(s.meat_pile->x, s.meat_pile->y) <= far(s.kill->x, s.kill->y))) {
        move_toward(agent, s.meat_pile->x, s.meat_pile->y);
        if (far(s.meat_pile->x, s.meat_pile->y) > 1 || meat_pile_at(s.meat_pile->x, s.meat_pile->y) <= 0) {
            agent.last_action = "sought a pile";
            return;
        }
        add_to_pile(s.meat_pile->x, s.meat_pile->y, true, -1);
        windfall_eaten(agent, s.meat_pile->x, s.meat_pile->y);
        ++carrying[MeatFromPile];
    } else {
        Bitzkey& corpse = *s.kill;
        move_toward(agent, corpse.x, corpse.y);
        if (far(corpse.x, corpse.y) > 1 || !fresh(corpse) || corpse.meat <= 0 || corpse.portions <= 0) {
            agent.last_action = "sought a kill";
            return;
        }
        corpse.meat -= corpse.meat / corpse.portions;
        eat_portion(corpse);
        ++carrying[MeatFromKill];
    }
    ++agent.carried_meat;
    agent.last_action = "took meat";
}

void Simulation::take_fruit(Bitzkey& agent, Situation& s) {
    if (!s.fruit_pile && !s.flora && !s.tears) {
        take_cooked(agent, *s.eat_fruit, false);
        return;
    }
    const auto far = [&](int x, int y) { return distance(x, y, agent.x, agent.y); };
    Bitzkey* const plant = s.tears ? s.uprootable : s.flora;
    if (s.fruit_pile && (!plant || far(s.fruit_pile->x, s.fruit_pile->y) <= far(plant->x, plant->y))) {
        move_toward(agent, s.fruit_pile->x, s.fruit_pile->y);
        if (far(s.fruit_pile->x, s.fruit_pile->y) > 1 || fruit_pile_at(s.fruit_pile->x, s.fruit_pile->y) <= 0) {
            agent.last_action = "sought a pile";
            return;
        }
        add_to_pile(s.fruit_pile->x, s.fruit_pile->y, false, -1);
        windfall_eaten(agent, s.fruit_pile->x, s.fruit_pile->y);
        ++carrying[FruitFromPile];
        ++agent.carried_fruit;
        agent.last_action = "took fruit";
        return;
    }
    if (!s.tears) move_toward(agent, plant->x, plant->y);
    // As browsing or uprooting wound a plant, its fruit carried off rather than eaten.
    if (far(plant->x, plant->y) > 1 || !plant->alive() || (!s.tears && fruit_left(*plant) <= 0)) {
        agent.last_action = "sought plants";
        return;
    }
    if (s.tears) {
        plant->health -= UPROOT_BITE;
        plant->cooldown = PLANT_RECOVERY;
        agent.reward -= UPROOT_SORROW * (0.5 + agent.feeling(Empathy));
    } else {
        plant->fruit = fruit_left(*plant) - 1;  // a fruit picked, the plant unhurt
        plant->picked_by = agent.identifier;
        tend(plant->x, plant->y);
        agent.reward += HARVEST_JOY;
        deed_seen(agent, 0.0, nullptr, CultureDeed, -1, SowingCulture);
    }
    ++agent.carried_fruit;
    ++carrying[s.tears ? FruitTorn : FruitFromPlant];
    agent.last_action = "took fruit";
    if (!plant->alive()) {
        die(*plant, "uprooted", &agent, "uprooting");
    } else if (plant->physique(Weapons) > 0) {
        defend(*plant, agent);
    }
}

void Simulation::take_material(Bitzkey& agent, Cell pile, PileKind kind, int& carried) {
    move_toward(agent, pile.x, pile.y);
    if (distance(pile.x, pile.y, agent.x, agent.y) > 1 || pile_at(pile.x, pile.y, kind) <= 0) {
        agent.last_action = "sought a pile";
        return;
    }
    add_to_pile(pile.x, pile.y, kind, -1);
    ++carried;
    agent.last_action = "took a material";
}

void Simulation::dress(Bitzkey& agent, Bitzkey& corpse) {
    move_toward(agent, corpse.x, corpse.y);
    if (distance(corpse.x, corpse.y, agent.x, agent.y) > 1 || corpse.portions <= 0) {
        agent.last_action = "sought a body";
        return;
    }
    add_to_pile(corpse.x, corpse.y, BonePile, 1 + corpse.trait(Size));
    corpse.meat = 0;
    corpse.portions = 0;
    agent.last_action = "dressed a body";
}

void Simulation::scatter_stones() {
    if (stones_scattered_) return;
    stones_scattered_ = true;
    // Python's version draws the same: an LCG of the map's size, so that the world's own random draws are untouched.
    std::uint64_t state = static_cast<std::uint64_t>(width_) * 1000003u + height_;
    const auto draw = [&](int below) {
        state = (state * 6364136223846793005ull + 1442695040888963407ull);
        return static_cast<int>((state >> 33) % static_cast<std::uint64_t>(below));
    };
    const int stones = width_ * height_ / STONE_SCATTER_PER;
    for (int stone = 0; stone < stones; ++stone) {
        const int x = draw(width_), y = draw(height_);
        if (!sea(x, y)) add_to_pile(x, y, StonePile);
    }
}

void Simulation::eat_pile(Bitzkey& agent, Situation& s) {
    const double meat = s.eat_meat ? MEAT_PORTION * agent.digestion : 0.0, fruit = s.eat_fruit ? FRUIT_PORTION * fruit_share(agent, true) : 0.0;
    const bool eats_meat = meat >= fruit;
    const Cell pile = eats_meat ? *s.eat_meat : *s.eat_fruit;
    const PileKind raw = eats_meat ? MeatPile : FruitPile;
    const PileKind cooked = eats_meat ? CookedMeatPile : CookedFruitPile;
    const PileKind kind = pile_at(pile.x, pile.y, cooked) > 0 ? cooked : raw;  // the cooked first
    move_toward(agent, pile.x, pile.y);
    if (distance(pile.x, pile.y, agent.x, agent.y) > 1 || pile_at(pile.x, pile.y, kind) <= 0 || (kind == FruitPile && fruit_share(agent, false) <= 0)) {
        agent.last_action = "sought a pile";
        return;
    }
    add_to_pile(pile.x, pile.y, kind, -1);
    windfall_eaten(agent, pile.x, pile.y);
    ++carrying[PileEaten];
    if (kind == FruitPile) keep_seed(agent);
    agent.nourish((eats_meat ? meat : fruit) * (kind == raw ? 1.0 : COOKED_FOOD), eats_meat);
    taste(agent, kind != raw);
    if (kind == (agent.species == Species::Predator ? CookedFruitPile : CookedMeatPile)) lean_to_meat(agent, MARROW_LEAN * std::max(0.0, COOKED_LEAN));  // see COOKED_LEAN
    agent.last_action = "ate from a pile";
}

void Simulation::eat_carried(Bitzkey& agent) {
    const bool has_meat = agent.carried_meat + agent.cooked_meat > 0;
    const bool has_fruit = fruit_share(agent, false) > 0 ? agent.carried_fruit + agent.cooked_fruit > 0 : agent.cooked_fruit > 0 && fruit_share(agent, true) > 0;
    if (!has_meat && !has_fruit) {  // gone since it chose: spoilt, or passed on
        agent.last_action = "found nothing carried";
        return;
    }
    const double meat = has_meat ? MEAT_PORTION * agent.digestion * (agent.cooked_meat > 0 ? COOKED_FOOD : 1.0) : 0.0;
    const double fruit = has_fruit ? FRUIT_PORTION * fruit_share(agent, agent.cooked_fruit > 0) * (agent.cooked_fruit > 0 ? COOKED_FOOD : 1.0) : 0.0;
    const bool eats_meat = has_meat && (!has_fruit || meat >= fruit);
    int& cooked = eats_meat ? agent.cooked_meat : agent.cooked_fruit;  // the cooked first
    taste(agent, cooked > 0);
    if (cooked > 0 && eats_meat == (agent.species == Species::Grazer)) lean_to_meat(agent, MARROW_LEAN * std::max(0.0, COOKED_LEAN));  // see COOKED_LEAN
    if (cooked > 0) --cooked;
    else {
        --(eats_meat ? agent.carried_meat : agent.carried_fruit);
        if (!eats_meat) keep_seed(agent);
    }
    ++carrying[CarriedEaten];
    agent.nourish(eats_meat ? meat : fruit, eats_meat);
    agent.last_action = "ate what it carried";
}

void Simulation::taste(Bitzkey& agent, bool cooked) {
    const double tasty = TASTE_JOY * agent.feeling(Appetite);  // its sense of taste, the keener the hungrier its nature
    if (!cooked) {
        agent.reward -= tasty + RAW_DISTASTE * agent.cooked_known;
        return;
    }
    agent.reward += tasty;
    agent.cooked_known = std::min(1.0, agent.cooked_known + COOKED_TASTE);
    agent.reward += COOKED_JOY * (0.5 + agent.cooked_known);
    if (agent.cooked_known >= 1.0) note_first("loved_cooked", agent.species, agent.identifier);
}

int Simulation::pack_beside(const Bitzkey& agent, const Bitzkey& prey) const {
    int mates = 0;
    for (const Bitzkey* other : around(prey, 1)) mates += other != &agent && herd_mate(agent, *other);
    return mates;
}

double Simulation::food_about(const Bitzkey& agent) const {
    const bool hunts = agent.species == Species::Predator || agent.species == Species::Omnivore;
    const bool grazes = agent.species != Species::Predator;
    double food = 0.0;
    for (const Bitzkey* other : around(agent, FORAGE_RADIUS)) {
        food += (hunts && is_prey(agent, *other)) || (grazes && other->species == Species::Plant);
    }
    if (grazes) {
        for (int dx = -FORAGE_RADIUS; dx <= FORAGE_RADIUS; ++dx) {
            const int reach = FORAGE_RADIUS - std::abs(dx);
            for (int dy = -reach; dy <= reach; ++dy) food += grass_at(agent.x + dx, agent.y + dy) > 0;
        }
    }
    return food;
}

bool Simulation::food_in_sight(const Bitzkey& agent) const {
    if (nearest_grass(agent, agent.sight) || grass_at(agent.x, agent.y) > 0) return true;
    for (const Bitzkey* other : around(agent, agent.sight)) {
        if (other->species == Species::Plant && other->alive()) return true;
    }
    return false;
}

void Simulation::last_bite(Bitzkey& agent) {
    if (LAST_BITE <= 0) return;
    const auto look = [this, &agent] {
        if (!food_in_sight(agent)) agent.reward -= LAST_BITE;
    };
    if (!later(look)) look();
}

double Simulation::cooking_smell(const Bitzkey& agent, int sight) const {
    if (!any_piles_ && !any_fires_) return 0.0;
    const int reach = std::min(MAX_SIGHT, std::max(sight, static_cast<int>(py_round(sight * SMELL_REACH))));
    const auto smells = [&](int x, int y) {
        if (!in_bounds(x, y)) return false;
        const std::size_t cell = static_cast<std::size_t>(y) * width_ + x;
        return pile_at(x, y, CookedMeatPile) > 0 || pile_at(x, y, CookedFruitPile) > 0 || (fires_[cell] > turn_ && cooked_on_[cell] + DAY_LENGTH > turn_);
    };
    if (smells(agent.x, agent.y)) return 1.0;
    const Side side = tie_side(agent);
    for (const Offset& offset : SEEN_WITHIN[static_cast<std::size_t>(reach)]) {
        const int x = agent.x + side.x * offset.dx, y = agent.y + side.y * offset.dy;
        if (smells(x, y)) return closeness(agent, Cell{x, y}, reach);
    }
    return 0.0;
}

void Simulation::eat_portion(Bitzkey& corpse) {
    if (--corpse.portions > 0) return;
    corpse.meat = 0.0;
    corpse.died_turn = turn_ - CORPSE_TURNS;
    if (!in_bounds(corpse.x, corpse.y)) return;
    const std::size_t cell = static_cast<std::size_t>(corpse.y) * width_ + corpse.x;
    for (auto [bodies, count] : {std::pair{&kills_[cell], &kill_count_}, std::pair{&carrion_[cell], &carrion_count_}}) {
        const auto found = std::find(bodies->begin(), bodies->end(), &corpse);
        if (found != bodies->end()) {
            bodies->erase(found);
            if (!acting_) --*count;
            else if (count == &kill_count_) ++acting_->kills_gone;
            else ++acting_->carrion_gone;
        }
    }
}

bool Simulation::fresh(const Bitzkey& corpse) const {
    return corpse.died_turn && turn_ - *corpse.died_turn <= FRESH_KILL_TURNS;
}

double Simulation::defence_share(const Bitzkey& animal) {
    return animal.species == Species::Grazer    ? GRAZER_DEFENCE_WEAPONS
           : animal.species == Species::Omnivore ? OMNIVORE_DEFENCE_WEAPONS
                                                 : 1.0;
}

double Simulation::damage(const Bitzkey& attacker, const Bitzkey& defender, bool defending) {
    if (attacker.species == Species::Plant) {
        const double thorns = THORN_SIZE_SHARE * attacker.physique(Size) + (1 - THORN_SIZE_SHARE) * attacker.physique(Weapons);
        return THORN_FORCE * thorns * (1 - 0.6 * defender.toughness) * (defender.infant() ? INFANT_THORNS : 1.0);
    }
    const double weak = attacker.species == Species::Grazer && !defending ? GRAZER_FORCE : 1.0;  // no natural weapons to attack with
    const double force = STRIKE_FORCE * (2 + 9 * attacker.might) * weak;
    const double weapons = armed(attacker) * (defending ? defence_share(attacker) : 1.0);
    return force * (1 + 0.75 * weapons) * (1 - 0.6 * gear_toughness(defender)) * gear_force(attacker);
}

void Simulation::gear_pays(Bitzkey& striker, Bitzkey& struck, double blow) {
    if (striker.species == Species::Plant || struck.max_health <= 0) return;
    const double force = gear_force(striker);
    if (force > 1) striker.reward += TOOL_JOY * std::min(1.0, blow * (1 - 1 / force) / struck.max_health);
    if (struck.armour != NoArmour && struck.species != Species::Plant) {
        const double worn = gear_toughness(struck);
        const double taken = blow * 0.6 * (worn - struck.toughness) / (1 - 0.6 * worn);  // the blow without it, less the blow
        struck.reward += ARMOUR_JOY * std::min(1.0, taken / struck.max_health);
    }
}

double Simulation::gear_toughness(const Bitzkey& agent) {
    const double clothed = agent.toughness + (1 - SIZE_IN_MIGHT) * agent.hide_armour;  // a hide, on top of all else
    if (!agent.armour) return std::min(1.0, clothed);
    const double natural = agent.physique(Armour);
    return std::min(1.0, clothed + (1 - SIZE_IN_MIGHT) * (ARMOUR_FORCE * std::max(natural, static_cast<double>(ARMOUR_LEAST) / TRAIT_MAX) - natural));
}

double Simulation::gear_force(const Bitzkey& agent) {
    return agent.weapon ? WEAPON_FORCE : agent.carried_stone > 0 ? STONE_FORCE : 1.0;
}

bool Simulation::warmed_by_fire(const Bitzkey& agent, int here) const {
    if (!any_fires_ || here <= agent.climate.temperature) return false;  // only against the cold
    for (int dy = -FIRE_REACH; dy <= FIRE_REACH; ++dy) {
        for (int dx = std::abs(dy) - FIRE_REACH; dx <= FIRE_REACH - std::abs(dy); ++dx) {
            if (fire_at(agent.x + dx, agent.y + dy) > turn_) return true;
        }
    }
    return false;
}

bool Simulation::fire_friendly(const Bitzkey& agent, Cell fire) const {
    const int lighter = fire_lighters_[static_cast<std::size_t>(fire.y) * width_ + fire.x];
    if (lighter == agent.identifier) return true;
    const Bitzkey* other = find_agent(lighter);
    return other && (herd_mate(agent, *other) || regard_for(agent, *other) >= REGARD_STRONG);  // a friend's welcomes too, so loners may share one
}

void Simulation::construct(Bitzkey& agent) {
    if (agent.carried_stone <= 0 && agent.carried_wood <= 0) {  // a friend crafting beside it used them since it chose
        agent.last_action = "had nothing to build with";
        return;
    }
    deed_seen(agent, 0.0, nullptr, CultureDeed, -1, CraftCulture);
    const std::size_t cell = static_cast<std::size_t>(agent.y) * width_ + agent.x;
    if (agent.carried_stone > 0) site_stone_[cell] += 1;
    --(agent.carried_stone > 0 ? agent.carried_stone : agent.carried_wood);
    wear_weapon(agent);
    site_turns_[cell] = turn_;
    agent.last_action = "built";
    // Each stage thrills more than the last, the curious most; finishing the shelter, twice the thrill of a whole one.
    // One who has rested in a shelter knows what it builds, and longs for it whatever its curiosity.
    const double inspiration = BUILD_THRILL * (agent.feeling(Curiosity) + SHELTER_LONGING * agent.shelter_known);
    if (++sites_[cell] >= SHELTER_UNITS) {
        sites_[cell] = 0;
        site_stone_[cell] = 0;
        shelters_[cell] = 1;
        note_first("shelter_finished", agent.species, agent.identifier);
        agent.reward += 2 * inspiration;
        agent.last_action = "finished a shelter";
    } else {
        agent.reward += inspiration * sites_[cell] / SHELTER_UNITS;
    }
}

void Simulation::build_road(Bitzkey& agent) {
    if (agent.carried_stone < ROAD_STONES) {  // a friend crafting beside it used them since it chose
        agent.last_action = "had nothing to build with";
        return;
    }
    const std::size_t cell = static_cast<std::size_t>(agent.y) * width_ + agent.x;
    wear_weapon(agent);
    deed_seen(agent, 0.0, nullptr, CultureDeed, -1, CraftCulture);
    agent.last_action = "laid road";
    // As building a shelter: each turn thrills more than the last, the curious and those who know roads most.
    const double inspiration = ROAD_THRILL * (agent.feeling(Curiosity) + ROAD_LONGING * agent.road_known);
    if (++road_work_[cell] < ROAD_TURNS) {
        agent.reward += inspiration * road_work_[cell] / ROAD_TURNS;
        return;
    }
    // Finished, clear of grass, worked land and plants. Did it join shelters no road joined before? So it did if
    // the shelters beside the whole road now outnumber those beside any one road it joined, or beside it alone.
    std::vector<char> seen(roads_.size(), 0);
    std::size_t before = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int x = py_mod(agent.x + dx, width_), y = agent.y + dy;
            if (road_at(x, y) && !seen[static_cast<std::size_t>(y) * width_ + x]) before = std::max(before, road_shelters(x, y, seen).size());
        }
    }
    road_work_[cell] = 0;
    roads_[cell] = 1;
    agent.carried_stone -= ROAD_STONES;
    grass_[cell] = 0;
    arable_[cell] = 0;
    fertilized_[cell] = 0;
    const std::vector<Bitzkey*> here = cell_at(agent.x, agent.y);
    for (Bitzkey* plant : here) {
        if (plant->species != Species::Plant || !plant->alive()) continue;
        plant->health = 0;
        die(*plant, "cleared for a road", &agent, "laying road");
    }
    std::fill(seen.begin(), seen.end(), 0);
    const std::size_t joined = road_shelters(agent.x, agent.y, seen).size();
    std::size_t alone = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) alone += shelter_at(py_mod(agent.x + dx, width_), agent.y + dy);
    }
    note_first("road_finished", agent.species, agent.identifier);
    agent.reward += 2 * inspiration;
    agent.last_action = "finished a road";
    if (joined >= 2 && joined > std::max(before, alone)) {
        agent.reward += ROAD_LINK_JOY * (0.5 + agent.feeling(Curiosity));
        note_first("shelters_joined", agent.species, agent.identifier);
        agent.last_action = "joined shelters by road";
    }
}

std::vector<std::size_t> Simulation::road_shelters(int x, int y, std::vector<char>& seen) const {
    std::vector<std::size_t> shelters, open{static_cast<std::size_t>(y) * width_ + x};
    std::vector<char> counted(shelters_.size(), 0);
    seen[open.back()] = 1;
    while (!open.empty()) {
        const std::size_t cell = open.back();
        open.pop_back();
        const int cx = static_cast<int>(cell % width_), cy = static_cast<int>(cell / width_);
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                const int nx = py_mod(cx + dx, width_), ny = cy + dy;
                if (!in_bounds(nx, ny)) continue;
                const std::size_t next = static_cast<std::size_t>(ny) * width_ + nx;
                if (shelters_[next] && !counted[next]) {
                    counted[next] = 1;
                    shelters.push_back(next);
                }
                if (roads_[next] && !seen[next]) {
                    seen[next] = 1;
                    open.push_back(next);
                }
            }
        }
    }
    return shelters;
}

void Simulation::cut(Bitzkey& agent, Bitzkey& plant) {
    move_toward(agent, plant.x, plant.y);
    if (distance(plant.x, plant.y, agent.x, agent.y) > 1 || !plant.alive()) {
        agent.last_action = "sought plants";
        return;
    }
    if (arable_at(plant.x, plant.y)) agent.reward -= UPROOT_SORROW * (0.5 + agent.feeling(Empathy));  // sorry to fell a farmed one
    for (int seed = fruit_capacity(plant); seed > 0; --seed) keep_seed(agent);  // its seeds, a seed for each fruit it would bear, as many as it can carry
    plant.health = 0;
    wear_weapon(agent);
    agent.last_action = "cut down a plant";
    die(plant, "cut down", &agent, "cutting");
}

void Simulation::dig(Bitzkey& agent) {
    wear_weapon(agent);
    agent.last_action = "dug";
    if (zone_temperature(agent.y, height_) == Medium || watered(agent.x, agent.y)) {  // only temperate land, or hot land near water, can be worked
        arable_[static_cast<std::size_t>(agent.y) * width_ + agent.x] = 1;
        tend(agent.x, agent.y);
        note_first("tilled", agent.species, agent.identifier);
    }
    if (rng().random() >= DIG_CHANCE) return;
    if (agent.load() < agent.capacity()) ++agent.carried_stone;
    else add_to_pile(agent.x, agent.y, StonePile);
    agent.last_action = "dug up a stone";
}

void Simulation::keep_seed(Bitzkey& agent) {
    if (agent.carried_seed < agent.capacity()) ++agent.carried_seed;
}

void Simulation::eat_seed(Bitzkey& agent) {
    --agent.carried_seed;
    agent.nourish(FRUIT_PORTION * SEED_FOOD * agent.browsing, false);
    agent.last_action = "ate a seed";
}

void Simulation::plant_seed(Bitzkey& agent) {
    // A plant at home where it is sown, sprouting as any seed does: from a seed it carries, else a whole fruit, whose
    // flesh feeds the ground as crushed bone does.
    const bool fruit = agent.carried_seed <= 0;
    if (fruit && agent.carried_fruit <= 0) {  // eaten or dropped since it chose
        agent.last_action = "had nothing to plant";
        return;
    }
    if (fruit) {
        --agent.carried_fruit;
        fertilized_[cell_index(agent.x, agent.y)] = 1;
    } else {
        --agent.carried_seed;
    }
    tend(agent.x, agent.y);
    Dna dna = make_dna(rng(), static_cast<int>(Species::Plant));
    dna.bits = (dna.bits & ~(std::uint64_t{0x3} << TEMPERATURE_SHIFT)) | static_cast<std::uint64_t>(zone_temperature(agent.y, height_)) << TEMPERATURE_SHIFT;
    dna = with_terrain(dna, Terrain::Terrestrial);
    (acting_ ? acting_->sown : seeds_).push_back({agent.x, agent.y, dna, 0, turn_, agent.identifier});
    agent.reward += PLANTING_JOY * (0.5 + agent.feeling(Curiosity));
    agent.last_action = fruit ? "planted a fruit" : "planted a seed";
    deed_seen(agent, CRAFT_DEED, nullptr, SkillDeed, -1, SowingCulture);
    note_first("planted", agent.species, agent.identifier);
}

bool Simulation::crush_bone(Bitzkey& agent) {
    if (agent.carried_bone > 0) --agent.carried_bone;
    else if (pile_at(agent.x, agent.y, BonePile) > 0) add_to_pile(agent.x, agent.y, BonePile, -1);
    else {  // another took the last first
        agent.last_action = "found no bone";
        return false;
    }
    return true;
}

void Simulation::eat_marrow(Bitzkey& agent) {
    if (!crush_bone(agent)) return;
    agent.nourish(MEAT_PORTION * agent.digestion, true);
    agent.last_action = "ate marrow";
    note_first("ate_marrow", agent.species, agent.identifier);
    lean_to_meat(agent, MARROW_LEAN);
}

double Simulation::fruit_share(const Bitzkey& agent, bool cooked) {
    if (agent.browsing > 0) return agent.browsing;
    if (!cooked || agent.species != Species::Predator) return 0.0;
    return BROWSING[static_cast<std::size_t>(Species::Omnivore)] * std::max(0.0, PREDATOR_COOKED_FRUIT);
}

void Simulation::lean_to_meat(Bitzkey& agent, double lean) {
    if ((agent.species != Species::Grazer && agent.species != Species::Predator) || lean <= 0) return;
    agent.meat_lean = std::min(1.0, agent.meat_lean + lean);
    if (agent.meat_lean < 1.0 - 1e-9) return;
    const auto turned = [this, &agent] {  // what it is, others far off may be looking at: changed once all have acted
        constexpr int shift = 32;  // the species trait is the ring's first; the species is it mod 4
        agent.dna.bits = (agent.dna.bits & ~(std::uint64_t{0x3} << shift)) | (static_cast<std::uint64_t>(Species::Omnivore) << shift);
        agent.body[SpeciesTrait] = static_cast<int>(Species::Omnivore);
        agent.species = Species::Omnivore;
        agent.meat_lean = 0.0;
        agent.derive();
        note_first(agent.species == Species::Predator ? "gave_in_to_fruit" : "gave_in_to_meat", agent.species, agent.identifier);
    };
    if (!later(turned)) turned();
}

void Simulation::fertilize(Bitzkey& agent) {
    if (!crush_bone(agent)) return;
    fertilized_[static_cast<std::size_t>(agent.y) * width_ + agent.x] = 1;
    tend(agent.x, agent.y);
    agent.reward += FERTILIZING_JOY * (0.5 + agent.feeling(Curiosity));
    agent.last_action = "fertilized the land";
    deed_seen(agent, CRAFT_DEED, nullptr, SkillDeed);
    note_first("fertilized", agent.species, agent.identifier);
}

void Simulation::light_fire(Bitzkey& agent) {
    if (agent.carried_stone < FIRE_STONES) {  // else two sticks rubbed together: a club, kept, and a wood, spent
        if (!agent.has_tool(Club) || agent.carried_wood <= 0) {  // what it had to light it with gone since it chose
            agent.last_action = "had nothing to light a fire with";
            return;
        }
        --agent.carried_wood;
    }
    const std::size_t cell = static_cast<std::size_t>(agent.y) * width_ + agent.x;
    fires_[cell] = turn_ + FIRE_TURNS;
    fire_lighters_[cell] = agent.identifier;
    if (ActingTile* tile = acting_) tile->fire_lit = true;
    else any_fires_ = true;
    agent.last_action = "lit a fire";
    agent.reward += FIRE_JOY;
    deed_seen(agent, FIRE_DEED, nullptr, SkillDeed);
    note_first("fire_lit", agent.species, agent.identifier);
}

void Simulation::feed_fire(Bitzkey& agent, Cell fire) {
    if (agent.carried_wood <= 0) {  // a friend crafting beside it used it since it chose
        agent.last_action = "had nothing to feed the fire with";
        return;
    }
    --agent.carried_wood;
    fires_[static_cast<std::size_t>(fire.y) * width_ + fire.x] += FIRE_TURNS;
    agent.last_action = "fed a fire";
    agent.reward += FIRE_FEED_JOY;
    deed_seen(agent, FIRE_DEED, nullptr, SkillDeed);  // keeping a fire is thought well of, as lighting one is
}

Simulation::HandFood Simulation::food_to_cook(const Bitzkey& agent, const Situation& s) const {
    if (agent.carried_meat > 0 || agent.carried_fruit > 0) return HandFood::Carried;
    if (agent.load() >= agent.capacity()) return HandFood::None;  // no room for what it would cook
    const auto beside = [&](int x, int y) { return distance(x, y, agent.x, agent.y) <= 1; };
    if (MEAT_PORTION * agent.digestion > 0) {
        if (s.kill && beside(s.kill->x, s.kill->y) && fresh(*s.kill) && s.kill->meat > 0 && s.kill->portions > 0) return HandFood::Kill;
        if (s.meat_pile && beside(s.meat_pile->x, s.meat_pile->y) && meat_pile_at(s.meat_pile->x, s.meat_pile->y) > 0) return HandFood::MeatPile;
    }
    if (FRUIT_PORTION * agent.browsing > 0) {
        if (s.flora && s.flora->alive() && beside(s.flora->x, s.flora->y) && fruit_left(*s.flora) > 0) return HandFood::Plant;
        if (s.fruit_pile && beside(s.fruit_pile->x, s.fruit_pile->y) && fruit_pile_at(s.fruit_pile->x, s.fruit_pile->y) > 0) return HandFood::FruitPile;
    }
    return HandFood::None;
}

void Simulation::cook(Bitzkey& agent, Situation& s) {
    switch (food_to_cook(agent, s)) {
        case HandFood::None:  // gone since it chose
            agent.last_action = "had nothing to cook";
            return;
        case HandFood::Carried:
            break;
        case HandFood::Kill:
            s.kill->meat -= s.kill->meat / s.kill->portions;
            eat_portion(*s.kill);
            ++carrying[MeatFromKill];
            ++agent.carried_meat;
            break;
        case HandFood::MeatPile:
            add_to_pile(s.meat_pile->x, s.meat_pile->y, true, -1);
        windfall_eaten(agent, s.meat_pile->x, s.meat_pile->y);
            ++carrying[MeatFromPile];
            ++agent.carried_meat;
            break;
        case HandFood::Plant:  // picked, the plant unhurt
            s.flora->fruit = fruit_left(*s.flora) - 1;
            s.flora->picked_by = agent.identifier;
            tend(s.flora->x, s.flora->y);
            agent.reward += HARVEST_JOY;
            ++carrying[FruitFromPlant];
            ++agent.carried_fruit;
            break;
        case HandFood::FruitPile:
            add_to_pile(s.fruit_pile->x, s.fruit_pile->y, false, -1);
        windfall_eaten(agent, s.fruit_pile->x, s.fruit_pile->y);
            ++carrying[FruitFromPile];
            ++agent.carried_fruit;
            break;
    }
    cook(agent, *s.fire);
}

void Simulation::cook(Bitzkey& agent, Cell fire) {
    if (agent.carried_meat <= 0 && agent.carried_fruit <= 0) {
        agent.last_action = "had nothing to cook";
        return;
    }
    const bool meat = agent.carried_meat > 0;
    --(meat ? agent.carried_meat : agent.carried_fruit);
    ++(meat ? agent.cooked_meat : agent.cooked_fruit);
    cooked_on_[static_cast<std::size_t>(fire.y) * width_ + fire.x] = turn_;
    agent.reward += COOK_JOY * (0.5 + agent.cooked_known);
    agent.last_action = "cooked";
    note_first("cooked", agent.species, agent.identifier);
}

void Simulation::drop_gear(int x, int y, PileKind kind, int uses) {
    add_to_pile(x, y, kind);
    pile_turns_[kind][static_cast<std::size_t>(y) * width_ + x] += uses;
}

void Simulation::wear_weapon(Bitzkey& agent) {
    if (agent.weapon != BoneAxe && agent.weapon != Club) return;
    if (++agent.weapon_uses >= GEAR_USES) {
        agent.weapon = NoWeapon;
        agent.weapon_uses = 0;
        wield_best(agent);  // another it carries to hand
    }
}

void Simulation::wield_best(Bitzkey& agent) {
    // A stone axe first, then a bone axe, then a club, the least worn of each; a bone axe or club only with no armour on.
    if (agent.weapon) agent.spare_tools.push_back({agent.weapon, agent.weapon_uses});
    agent.weapon = NoWeapon;
    agent.weapon_uses = 0;
    const auto rank = [](const Bitzkey::SpareTool& tool) { return (tool.kind == StoneAxe ? 3 : tool.kind == BoneAxe ? 2 : 1) * 10000 - tool.uses; };
    auto best = agent.spare_tools.end();
    for (auto tool = agent.spare_tools.begin(); tool != agent.spare_tools.end(); ++tool) {
        if ((tool->kind == StoneAxe || !agent.armour) && (best == agent.spare_tools.end() || rank(*tool) > rank(*best))) best = tool;
    }
    if (best == agent.spare_tools.end()) return;
    agent.weapon = best->kind;
    agent.weapon_uses = best->uses;
    agent.spare_tools.erase(best);
}

void Simulation::wear_best(Bitzkey& agent) {
    // The finest hide, by the kind it came from, then its armour.
    if (agent.hide) agent.spare_hides.push_back({agent.hide, agent.hide_armour});
    agent.hide = 0;
    agent.hide_armour = 0.0;
    const auto best = std::max_element(agent.spare_hides.begin(), agent.spare_hides.end(), [](const Bitzkey::SpareHide& a, const Bitzkey::SpareHide& b) {
        return a.kind != b.kind ? a.kind < b.kind : a.armour < b.armour;
    });
    if (best == agent.spare_hides.end()) return;
    agent.hide = best->kind;
    agent.hide_armour = best->armour;
    agent.spare_hides.erase(best);
}

void Simulation::arrange(Bitzkey& agent) {
    wield_best(agent);
    wear_best(agent);
    // What it cannot carry falls, the least worth first: a tool to the pile on its square, a hide lost.
    while (agent.load() > agent.capacity() && (!agent.spare_tools.empty() || !agent.spare_hides.empty())) {
        const auto tool = std::min_element(agent.spare_tools.begin(), agent.spare_tools.end(),
                                           [](const auto& a, const auto& b) { return tool_worth(a.kind) < tool_worth(b.kind); });
        const auto hide = std::min_element(agent.spare_hides.begin(), agent.spare_hides.end(), [](const auto& a, const auto& b) { return a.kind < b.kind; });
        if (hide == agent.spare_hides.end() || (tool != agent.spare_tools.end() && tool_worth(tool->kind) <= hide->kind / 3.0)) {
            drop_gear(agent.x, agent.y, static_cast<PileKind>(BoneAxePile + tool->kind - BoneAxe), tool->uses);
            agent.spare_tools.erase(tool);
        } else {
            agent.spare_hides.erase(hide);
        }
    }
}

namespace {
std::array<int*, 7> wagon_load(Bitzkey& agent) {  // as a wagon's goods: stone, wood, bone, meat, fruit, cooked meat and fruit
    return {&agent.carried_stone, &agent.carried_wood, &agent.carried_bone, &agent.carried_meat, &agent.carried_fruit, &agent.cooked_meat, &agent.cooked_fruit};
}
}  // namespace

void Simulation::hitch(Bitzkey& agent, int wagon) {
    if (wagon < 0 || agent.wagon >= 0) return;
    Wagon& it = wagons_[static_cast<std::size_t>(wagon)];
    if (it.hitched_to >= 0) return;  // another beside it hitched it first: a wagon has one to drag it
    const auto taken = [this, wagon] {
        for (auto parked = parked_.begin(); parked != parked_.end(); ++parked) {
            if (parked->second == wagon) {
                parked_.erase(parked);
                break;
            }
        }
    };
    if (!later(taken)) taken();
    it.hitched_to = agent.identifier;
    it.x = agent.x;
    it.y = agent.y;
    agent.wagon = wagon;
    const std::array<int*, 7> load = wagon_load(agent);
    for (std::size_t good = 0; good < load.size(); ++good) {
        for (; it.goods[good] > 0 && agent.load() < agent.capacity(); --it.goods[good]) ++*load[good];
    }
    agent.last_action = "hitched a wagon";
    note_first("hitched_a_wagon", agent.species, agent.identifier);
}

void Simulation::unhitch(Bitzkey& agent) {
    if (agent.wagon < 0) return;
    Wagon& it = wagons_[static_cast<std::size_t>(agent.wagon)];
    it.hitched_to = -1;
    it.x = agent.x;
    it.y = agent.y;
    const auto park = [this, cell = cell_index(agent.x, agent.y), which = agent.wagon] { parked_.emplace(cell, which); };
    if (!later(park)) park();
    agent.wagon = -1;
    const std::array<int*, 7> load = wagon_load(agent);
    for (std::size_t good = 0; good < load.size(); ++good) {
        for (; agent.load() > agent.capacity() && *load[good] > 0; --*load[good]) ++it.goods[good];
    }
    arrange(agent);  // and spare tools or hides it cannot carry fall
    agent.last_action = "unhitched its wagon";
}

void Simulation::spend_tool(Bitzkey& agent, int kind) {
    if (agent.weapon == kind) {
        agent.weapon = NoWeapon;
        agent.weapon_uses = 0;
    } else if (const auto tool = std::find_if(agent.spare_tools.begin(), agent.spare_tools.end(), [&](const auto& one) { return one.kind == kind; });
               tool != agent.spare_tools.end()) {
        agent.spare_tools.erase(tool);
    }
    arrange(agent);
}

void Simulation::wear_armour(Bitzkey& agent) {
    if (agent.armour && ++agent.armour_uses >= GEAR_USES) {
        agent.armour = NoArmour;
        agent.armour_uses = 0;
    }
}

void Simulation::discover(Bitzkey& agent) {
    if (agent.crafts == (1 << CRAFT_COUNT) - 1) return;  // nothing left to find
    const std::vector<Bitzkey*> near = nearby(agent, 1);
    const bool axe = agent.has_tool(BoneAxe) || agent.has_tool(StoneAxe);
    // What is at hand, counted once: it differs between crafts only by work begun on its square for that craft. Only
    // crafts it does not know can be found, so the rest are not counted (the draws below are the same either way).
    const Parts about = at_hand(agent, -2, near);  // -2: no craft's work, begun or none
    const Work& work = works_[cell_index(agent.x, agent.y)];
    std::array<bool, CRAFT_COUNT> holds{};  // all a craft needs at hand, as the crafts' actions run
    for (int craft = 0; craft < CRAFT_COUNT; ++craft) {
        if (agent.crafts >> craft & 1) continue;
        Parts parts = about;
        if (work.craft == craft) {
            parts.stone += work.stone;
            parts.bone += work.bone;
            parts.wood += work.wood;
            parts.hide += work.hide;
        }
        holds[craft] = enough(parts, craft);
    }
    holds[MakeBow - MakeBoneAxe] = holds[MakeBow - MakeBoneAxe] && agent.has_tool(StoneAxe);
    holds[MakeWagon - MakeBoneAxe] = holds[MakeWagon - MakeBoneAxe] && axe;
    for (int craft = 0; craft < CRAFT_COUNT; ++craft) {
        if (holds[craft] && !(agent.crafts >> craft & 1) && rng().random() < DISCOVERY_CHANCE * agent.intelligence() * (agent.species == Species::Omnivore ? 2 : 1)) {
            agent.crafts |= 1 << craft;
            agent.craft_source[static_cast<std::size_t>(craft)] = 1;
            note_first("discovered", agent.species, agent.identifier, ACTIONS[static_cast<std::size_t>(MakeBoneAxe + craft)]);
            agent.reward += DISCOVERY_JOY * (0.5 + agent.feeling(Curiosity));
            experience(agent, Discovery);
        }
    }
}

void Simulation::make_gear(Bitzkey& agent, int action) {
    if ((action == MakeBow || action == MakeWagon) && !can_finish(agent, action)) {
        add_to_work(agent, action);
        return;
    }
    int& tries = agent.craft_tries[action - MakeBoneAxe];
    if (++tries < CRAFT_TRIES && rng().random() >= static_cast<double>(tries) / CRAFT_TRIES * (0.25 + 0.75 * agent.intelligence())) {
        agent.reward += CRAFT_THRILL * agent.feeling(Curiosity);
        agent.last_action = "tried to craft";
        return;
    }
    tries = CRAFT_TRIES;  // it has it now
    const bool had_weapon = agent.wielding(), had_armour = agent.wearing();
    if (agent.craft_source[static_cast<std::size_t>(action - MakeBoneAxe)] >= 2) note_first("made_taught", agent.species, agent.identifier, ACTIONS[static_cast<std::size_t>(action)]);
    use_parts(agent, action - MakeBoneAxe);
    switch (action) {
        case MakeBoneAxe: agent.spare_tools.push_back({BoneAxe, 0}); break;  // to hand if the best (see arrange)
        case MakeClub: agent.spare_tools.push_back({Club, 0}); break;
        case MakeBoneArmour: agent.armour = BoneArmour; agent.armour_uses = 0; break;
        case MakeWoodArmour: agent.armour = WoodArmour; agent.armour_uses = 0; break;
        case MakeBow:  // two wood and a hide, with the stone axe it keeps
            agent.bow = true;
            agent.bow_uses = BOW_USES;
            note_first("made_a_bow", agent.species, agent.identifier);
            break;
        case MakeWagon:  // two stones and three wood, with an axe it keeps; left where it stands, for any to hitch
        {
            const auto made = [this, x = agent.x, y = agent.y] {
                wagons_.push_back({x, y});
                parked_.emplace(cell_index(x, y), static_cast<int>(wagons_.size()) - 1);
            };
            if (!later(made)) made();  // the list of wagons grows only when all have acted
            note_first("made_a_wagon", agent.species, agent.identifier);
            break;
        }
        default:  // a stone axe, of a stone and a bone, or wood if there is no bone at hand
            agent.spare_tools.push_back({StoneAxe, 0});
    }
    arrange(agent);
    agent.reward += CRAFT_JOY * (action == MakeBoneArmour || action == MakeWoodArmour ? 0.5 : 1.0) * (0.5 + agent.feeling(Curiosity));
    donned(agent, had_weapon, had_armour);
    agent.last_action = "made gear";
    deed_seen(agent, CRAFT_DEED, nullptr, SkillDeed, action - MakeBoneAxe, CraftCulture);
}

namespace {
// What each craft needs, as the crafts' actions run; a stone axe, a stone and a bone or wood.
constexpr std::array<Parts, CRAFT_COUNT> NEEDS{{{0, 1, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 1, 0}, {1, 0, 0, 0},
                                               {0, 0, BOW_WOOD, 1}, {WAGON_STONE, 0, WAGON_WOOD, 0}}};
constexpr int STONE_AXE_CRAFT = MakeStoneAxe - MakeBoneAxe;
constexpr std::array<std::pair<int, int>, 5> AT_HAND{{{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}}};  // its square, then those beside it
}  // namespace

Parts Simulation::at_hand(const Bitzkey& agent, int craft, const std::vector<Bitzkey*>& near) const {
    Parts parts{agent.carried_stone, agent.carried_bone, agent.carried_wood, agent.any_hide() ? 1 : 0};
    if (const Work& work = works_[cell_index(agent.x, agent.y)]; work.craft == craft) {
        parts.stone += work.stone;
        parts.bone += work.bone;
        parts.wood += work.wood;
        parts.hide += work.hide;
    }
    for (const auto [dx, dy] : AT_HAND) {
        const int x = py_mod(agent.x + dx, width_), y = agent.y + dy;
        parts.stone += pile_at(x, y, StonePile);
        parts.bone += pile_at(x, y, BonePile);
        parts.wood += pile_at(x, y, WoodPile);
    }
    for (const Bitzkey* other : near) {
        if ((other->carried_stone != 0 || other->carried_bone != 0 || other->carried_wood != 0) && other != &agent && other->alive() &&
            other->species != Species::Plant && is_friend(agent, *other)) {  // empty packs first: weighing a friend costs most
            parts.stone += other->carried_stone;
            parts.bone += other->carried_bone;
            parts.wood += other->carried_wood;
        }
    }
    return parts;
}

bool Simulation::enough(const Parts& parts, int craft) {
    const Parts need = NEEDS[static_cast<std::size_t>(craft)];
    if (craft == STONE_AXE_CRAFT && parts.bone + parts.wood < 1) return false;
    return parts.stone >= need.stone && parts.bone >= need.bone && parts.wood >= need.wood && parts.hide >= need.hide;
}

bool Simulation::has_set(const Bitzkey& agent, int craft, const std::vector<Bitzkey*>& near) const {
    return enough(at_hand(agent, craft, near), craft);
}

bool Simulation::can_finish(const Bitzkey& agent, int action) const {
    if (action == MakeBow ? !agent.has_tool(StoneAxe) || agent.bow
                          : !(agent.has_tool(BoneAxe) || agent.has_tool(StoneAxe)) || agent.wagon >= 0 || sea(agent.x, agent.y)) {
        return false;
    }
    return has_set(agent, action - MakeBoneAxe, nearby(agent, 1));
}

bool Simulation::can_add(const Bitzkey& agent, int craft) const {
    if (sea(agent.x, agent.y)) return false;
    const Work& work = works_[cell_index(agent.x, agent.y)];
    if (work.craft >= 0 && work.craft != craft) return false;  // another thing begun here
    const Parts need = NEEDS[static_cast<std::size_t>(craft)];
    const bool begun = work.craft == craft;
    return (agent.carried_stone > 0 && need.stone > (begun ? work.stone : 0)) || (agent.carried_wood > 0 && need.wood > (begun ? work.wood : 0)) ||
           (!agent.spare_hides.empty() && need.hide > (begun ? work.hide : 0));
}

void Simulation::add_to_work(Bitzkey& agent, int action) {
    const int craft = action - MakeBoneAxe;
    Work& work = works_[cell_index(agent.x, agent.y)];
    if (work.craft != craft) {
        work = Work{craft};
        note_first("began_work", agent.species, agent.identifier, ACTIONS[static_cast<std::size_t>(action)]);
    }
    work.turn = turn_;
    const Parts need = NEEDS[static_cast<std::size_t>(craft)];
    const int stone = std::clamp(need.stone - work.stone, 0, agent.carried_stone), wood = std::clamp(need.wood - work.wood, 0, agent.carried_wood);
    agent.carried_stone -= stone;
    work.stone += stone;
    agent.carried_wood -= wood;
    work.wood += wood;
    int added = stone + wood;
    if (work.hide < need.hide && !agent.spare_hides.empty()) {  // the poorest it carries, never the one it wears
        agent.spare_hides.erase(std::min_element(agent.spare_hides.begin(), agent.spare_hides.end(), [](const auto& a, const auto& b) {
            return a.kind != b.kind ? a.kind < b.kind : a.armour < b.armour;
        }));
        ++work.hide;
        ++added;
    }
    agent.reward += BUILD_THRILL * agent.feeling(Curiosity) * added / (need.stone + need.bone + need.wood + need.hide);
    agent.last_action = "worked on a craft";
}

void Simulation::use_parts(Bitzkey& agent, int craft, const Parts* exactly) {
    const std::vector<Bitzkey*> near = nearby(agent, 1);
    Parts need = exactly ? *exactly : NEEDS[static_cast<std::size_t>(craft)];
    if (craft == STONE_AXE_CRAFT && !exactly) (at_hand(agent, craft, near).bone > 0 ? need.bone : need.wood) = 1;
    const int total = need.stone + need.bone + need.wood + need.hide;
    Work& work = works_[cell_index(agent.x, agent.y)];
    std::vector<std::pair<Bitzkey*, int>> helpers;  // friends who gave, and how much
    for (Bitzkey* other : near) {
        if (other != &agent && other->alive() && other->species != Species::Plant && is_friend(agent, *other)) helpers.emplace_back(other, 0);
    }
    const auto spend = [&](int wanted, int Bitzkey::*carried, int Work::*held, PileKind kind) {
        int taken = std::min(wanted, agent.*carried);
        agent.*carried -= taken;
        wanted -= taken;
        if (work.craft == craft) {
            taken = std::min(wanted, work.*held);
            work.*held -= taken;
            wanted -= taken;
        }
        for (const auto [dx, dy] : AT_HAND) {
            const int x = py_mod(agent.x + dx, width_), y = agent.y + dy;
            taken = std::min(wanted, pile_at(x, y, kind));
            if (taken > 0) add_to_pile(x, y, kind, -taken);
            wanted -= taken;
        }
        for (auto& [helper, gave] : helpers) {
            taken = std::min(wanted, helper->*carried);
            helper->*carried -= taken;
            gave += taken;
            wanted -= taken;
        }
    };
    spend(need.stone, &Bitzkey::carried_stone, &Work::stone, StonePile);
    spend(need.bone, &Bitzkey::carried_bone, &Work::bone, BonePile);
    spend(need.wood, &Bitzkey::carried_wood, &Work::wood, WoodPile);
    if (need.hide > 0) {  // the poorest it carries, else the one it wears, else the work's
        if (!agent.spare_hides.empty()) {
            agent.spare_hides.erase(std::min_element(agent.spare_hides.begin(), agent.spare_hides.end(), [](const auto& a, const auto& b) {
                return a.kind != b.kind ? a.kind < b.kind : a.armour < b.armour;
            }));
        } else if (agent.hide) {
            agent.hide = 0;
            agent.hide_armour = 0.0;
        } else if (work.craft == craft) {
            --work.hide;
        }
    }
    if (work.craft == craft && work.stone + work.bone + work.wood + work.hide <= 0) work = Work{};  // finished
    for (auto& [helper, gave] : helpers) {
        if (gave <= 0) continue;
        helper->reward += SHARE_JOY * generosity(*helper) * gave / total;
        if (craft >= 0 && (helper->crafts >> craft & 1)) {  // a hand in the making, a try at it
            int& tries = helper->craft_tries[static_cast<std::size_t>(craft)];
            tries = std::min(CRAFT_TRIES, tries + 1);
        }
        if (craft >= 0) note_first("helped_craft", helper->species, helper->identifier, ACTIONS[static_cast<std::size_t>(MakeBoneAxe + craft)]);
    }
}

void Simulation::pursue(Bitzkey& agent, Situation& s, Senses& senses, int sight, const std::array<bool, ACTION_COUNT>& available) {
    // Its needs now, each 0 to 1 (see GOAL_JOY).
    std::array<double, GOAL_NEEDS> now{};
    now[NeedHunger] = senses[SenseHunger];
    now[NeedFatigue] = 1.0 - senses[SenseStamina];
    now[NeedPain] = 1.0 - senses[SenseHealth];
    now[NeedFear] = senses[SenseThreatCloseness];
    now[NeedLoneliness] = solitary(agent.species) ? 0.0 : 1.0 - senses[SenseHerdCloseness];
    now[NeedDiscomfort] = senses[SenseClimateDiscomfort];
    for (double& need : now) need = std::clamp(need, 0.0, 1.0);
    // The companions it cares for in sight (family wholly, or held a friend), kept among the few it learns of; and the
    // deeds it sees done, each as close as the nearest doing it (a cue to want it, see DESIRE).
    std::array<double, ACTION_COUNT> seen_deeds{};
    for (const Bitzkey* other : around(agent, sight)) {
        if (other == &agent || !other->alive() || !other->brain || distance(other->x, other->y, agent.x, agent.y) > sight) continue;
        if (other->last_choice >= 0 && other->last_choice < ACTION_COUNT) {
            double& seen = seen_deeds[static_cast<std::size_t>(other->last_choice)];
            seen = std::max(seen, closeness(agent, spot(*other), sight));
        }
        const bool kin = family(agent, *other);
        if (!kin && raw_regard_for(agent, *other) < REGARD_STRONG) continue;
        if (std::any_of(agent.relief_ones.begin(), agent.relief_ones.end(), [&](const ReliefOne& one) { return one.one == other->identifier; })) continue;
        if (static_cast<int>(agent.relief_ones.size()) < RELIEF_ONES) {
            agent.relief_ones.push_back(ReliefOne{other->identifier, -1.0, {}});
            continue;
        }
        // full: the one it has learnt least of, out of sight, makes room
        const auto weight = [](const ReliefOne& one) { double sum = 0.0; for (const double r : one.relief) sum += std::abs(r); return sum; };
        auto least = agent.relief_ones.end();
        for (auto it = agent.relief_ones.begin(); it != agent.relief_ones.end(); ++it) {
            if (one_closeness(agent, it->one, sight) > 0) continue;
            if (least == agent.relief_ones.end() || weight(*it) < weight(*least)) least = it;
        }
        if (least != agent.relief_ones.end()) *least = ReliefOne{other->identifier, -1.0, {}};
    }
    std::erase_if(agent.relief_ones, [&](const ReliefOne& one) { const Bitzkey* found = find_agent(one.one); return !found || !found->alive(); });
    // What eased each need since last turn, beyond its usual drift, after what it came nearer and what it did.
    std::array<double, RELIEF_ONES> ones_close{};
    for (std::size_t at = 0; at < agent.relief_ones.size(); ++at) ones_close[at] = one_closeness(agent, agent.relief_ones[at].one, sight);
    const bool lived = agent.has_needs;  // it has a turn before this one to learn from
    if (agent.has_needs && RELIEF_RATE > 0) {
        const double rate = std::min(1.0, RELIEF_RATE);
        for (int need = 0; need < GOAL_NEEDS; ++need) {
            const auto n = static_cast<std::size_t>(need);
            const double eased = agent.needs[n] - now[n];
            const double gain = eased - agent.need_drift[n];
            agent.need_drift[n] += rate * (eased - agent.need_drift[n]);
            for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
                if (agent.moved[thing] > 0) agent.relief_things[n][thing] += rate * (gain - agent.relief_things[n][thing]);
            }
            if (agent.last_choice >= 0 && agent.last_choice < ACTION_COUNT) {
                double& deed = agent.relief_deeds[n][static_cast<std::size_t>(agent.last_choice)];
                deed += rate * (gain - deed);
            }
            for (std::size_t at = 0; at < agent.relief_ones.size(); ++at) {
                ReliefOne& one = agent.relief_ones[at];
                if (one.close >= 0 && ones_close[at] > one.close) one.relief[n] += rate * (gain - one.relief[n]);
            }
        }
    }
    agent.needs = now;
    agent.has_needs = true;
    // Ingenuity (see OPENS_RATE): what is open to it now, each thing close and each deed it could do; and, from what it
    // did and came nearer last turn, what opened what, or did not.
    std::array<bool, OPEN_NODES> open_now{};
    for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) open_now[thing] = senses[OUTSIDE_SENSES[thing]] >= CLOSE_SEEN;
    for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) open_now[OUTSIDE_SEEN + deed] = available[deed];
    if (agent.has_open && lived && OPENS_RATE > 0) {
        const double rate = std::min(1.0, OPENS_RATE);
        std::vector<int> causes;
        for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
            if (agent.moved[thing] > 0) causes.push_back(static_cast<int>(thing));
        }
        if (agent.last_choice >= 0 && agent.last_choice < ACTION_COUNT) causes.push_back(OUTSIDE_SEEN + agent.last_choice);
        std::vector<int> opened;  // shut before, open now, found once
        for (int to = 0; to < OPEN_NODES; ++to) {
            if (!agent.was_open[static_cast<std::size_t>(to)] && open_now[static_cast<std::size_t>(to)]) opened.push_back(to);
        }
        for (const int from : causes) {
            for (OpensLink& link : agent.opens) {  // shut before and shut still: it did not open it
                const auto to = static_cast<std::size_t>(link.to);
                if (link.from == from && !agent.was_open[to] && !open_now[to]) link.strength += rate * (0.0 - link.strength);
            }
            for (const int to : opened) {  // shut before, open now: it opened it
                if (to == from) continue;
                const auto it = std::find_if(agent.opens.begin(), agent.opens.end(), [&](const OpensLink& link) { return link.from == from && link.to == to; });
                if (it != agent.opens.end()) {
                    it->strength += rate * (1.0 - it->strength);
                } else if (static_cast<int>(agent.opens.size()) < OPENS_LINKS) {
                    agent.opens.push_back(OpensLink{from, to, rate, false});
                } else {
                    const auto weakest = std::min_element(agent.opens.begin(), agent.opens.end(), [](const OpensLink& a, const OpensLink& b) { return a.strength < b.strength; });
                    if (weakest->strength < rate) *weakest = OpensLink{from, to, rate, false};
                }
            }
        }
    }
    agent.was_open = open_now;
    agent.has_open = true;
    // How much a goal eases a need, as it has learnt.
    const auto worth = [&](int kind, int target, int need) {
        const auto n = static_cast<std::size_t>(need);
        if (kind == GoalForThing) return agent.relief_things[n][static_cast<std::size_t>(target)];
        if (kind == GoalForDeed) return agent.relief_deeds[n][static_cast<std::size_t>(target)];
        for (const ReliefOne& one : agent.relief_ones) {
            if (one.one == target) return one.relief[n];
        }
        return 0.0;
    };
    // Places (see PLACE_MEMORY): where it stood when each thing was close, and where each companion it saw stood; come
    // back to a place and find nothing there, forgotten.
    for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
        const double sensed = senses[OUTSIDE_SENSES[thing]];
        if (sensed >= CLOSE_SEEN) {
            agent.place_x[thing] = agent.x;
            agent.place_y[thing] = agent.y;
            agent.place_turn[thing] = turn_;
        } else if (sensed <= 0 && agent.place_turn[thing] >= 0 && distance(agent.place_x[thing], agent.place_y[thing], agent.x, agent.y) <= 1) {
            agent.place_turn[thing] = -1;
        }
    }
    for (std::size_t at = 0; at < agent.relief_ones.size(); ++at) {
        if (ones_close[at] <= 0) continue;
        if (const Bitzkey* other = find_agent(agent.relief_ones[at].one)) {
            const Cell there = spot(*other);
            agent.relief_ones[at].seen_x = there.x;
            agent.relief_ones[at].seen_y = there.y;
            agent.relief_ones[at].seen_turn = turn_;
        }
    }
    const auto remembered = [&](int seen_turn) {  // how strongly a remembered place wakes desire, fading with age
        if (seen_turn < 0 || REMEMBERED_CUE <= 0 || PLACE_MEMORY <= 0) return 0.0;
        return std::clamp(REMEMBERED_CUE, 0.0, 1.0) * std::max(0.0, 1.0 - static_cast<double>(turn_ - seen_turn) / PLACE_MEMORY);
    };
    // Where a goal lies, if known: a thing's remembered place, a companion's last seen.
    const auto place_of = [&](int kind, int target) -> std::optional<Cell> {
        if (kind == GoalForThing) {
            const auto t = static_cast<std::size_t>(target);
            if (agent.place_turn[t] >= 0 && turn_ - agent.place_turn[t] <= PLACE_MEMORY) return Cell{agent.place_x[t], agent.place_y[t]};
        } else if (kind == GoalForOne) {
            for (const ReliefOne& one : agent.relief_ones) {
                if (one.one == target && one.seen_turn >= 0) return Cell{one.seen_x, one.seen_y};
            }
            for (const Enemy& enemy : agent.enemies) {  // an enemy where last seen (see VENDETTA)
                if (enemy.one == target && enemy.seen_turn >= 0 && turn_ - enemy.seen_turn <= VENDETTA_MEMORY) return Cell{enemy.seen_x, enemy.seen_y};
            }
        }
        return std::nullopt;
    };
    // How close a goal is: as seen, or, out of sight, a little for each step nearer its place (always under sight's).
    const auto goal_closeness = [&](int kind, int target) {
        agent.goal_remembered = false;
        double close = kind == GoalForThing ? senses[OUTSIDE_SENSES[static_cast<std::size_t>(target)]]
                     : kind == GoalForOne  ? one_closeness(agent, target, sight)
                                           : -1.0;
        if (close == 0.0) {
            if (const auto place = place_of(kind, target)) {
                close = 0.5 / (1.0 + distance(place->x, place->y, agent.x, agent.y));
                agent.goal_remembered = true;
            }
        }
        return close;
    };
    // Desire (see DESIRE): each want's spark, lingering, and woken by a cue; and pleasure faded, returning.
    const auto spark_of = [&](int kind, int target) {
        if (kind == GoalForThing) return agent.spark_things[static_cast<std::size_t>(target)];
        if (kind == GoalForDeed) return agent.spark_deeds[static_cast<std::size_t>(target)];
        for (const ReliefOne& one : agent.relief_ones) {
            if (one.one == target) return one.spark;
        }
        for (const Enemy& enemy : agent.enemies) {
            if (enemy.one == target) return enemy.spark;
        }
        return 0.0;
    };
    const auto fade_of = [&](int kind, int target) -> double* {
        if (kind == GoalForThing) return &agent.fade_things[static_cast<std::size_t>(target)];
        if (kind == GoalForDeed) return &agent.fade_deeds[static_cast<std::size_t>(target)];
        for (ReliefOne& one : agent.relief_ones) {
            if (one.one == target) return &one.fade;
        }
        return nullptr;
    };
    {
        const double linger = std::clamp(DESIRE_LINGER, 0.0, 1.0), recover = std::clamp(PLEASURE_RETURN, 0.0, 1.0);
        const double heard = std::clamp(HEARD_CUE, 0.0, 1.0);
        const double curious = 0.5 + agent.feeling(Curiosity), social = 0.5 + agent.feeling(Sociability);
        const bool heard_last = agent.meant_turn == turn_ - 1;  // its words heard last turn (see hear, after this)
        const int heard_thing = heard_last && !agent.meant_by_deed ? agent.meant_thing : -1;
        const int heard_deed = heard_last && agent.meant_by_deed ? agent.meant_deed : -1;
        const int heard_one = agent.called_turn == turn_ - 1 ? agent.called_one : -1;
        std::array<double, SPARK_CUES> rise{};  // its wanting woken the more this turn, by cue (see LIKING)
        const auto wake = [&](double& spark, double& fade, int& from, double want, double cue, int source, double trait) {
            const double before = spark;
            spark *= linger;
            if (DESIRE > 0 && want > 0 && cue > 0) {
                const double woken = DESIRE * want * cue * trait * (1.0 - fade);
                if (woken > spark) {
                    spark = woken;
                    from = source;
                }
                if (woken > before) rise[static_cast<std::size_t>(source)] += woken - before;
            }
            fade *= 1.0 - recover;
        };
        for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
            double cue = std::max(0.0, senses[OUTSIDE_SENSES[thing]]);
            int source = CueSeen;
            if (cue <= 0) {
                cue = remembered(agent.place_turn[thing]);
                source = CueRemembered;
            }
            if (static_cast<int>(thing) == heard_thing && heard > cue) {
                cue = heard;
                source = CueHeard;
            }
            wake(agent.spark_things[thing], agent.fade_things[thing], agent.spark_from_things[thing], agent.want_things[thing], cue, source, curious);
        }
        for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) {
            double cue = seen_deeds[deed];
            int source = CueSeenDone;
            if (static_cast<int>(deed) == heard_deed && heard > cue) {
                cue = heard;
                source = CueHeard;
            }
            wake(agent.spark_deeds[deed], agent.fade_deeds[deed], agent.spark_from_deeds[deed], agent.want_deeds[deed], cue, source, curious);
        }
        for (std::size_t at = 0; at < agent.relief_ones.size(); ++at) {
            ReliefOne& one = agent.relief_ones[at];
            double cue = ones_close[at] > 0 ? ones_close[at] : remembered(one.seen_turn);
            int source = ones_close[at] > 0 ? CueSeen : CueRemembered;
            if (one.one == heard_one && heard > cue) {
                cue = heard;
                source = CueHeard;
            }
            wake(one.spark, one.fade, one.spark_from, one.want, cue, source, social);
        }
        if (LIKING > 0) {  // anticipation: its wanting woken the more, felt (see LIKING)
            const double scale = LIKING * agent.value(LikingValue);
            for (std::size_t cue = 0; cue < SPARK_CUES; ++cue) {
                if (rise[cue] <= 0) continue;
                const double joy = scale * rise[cue];
                agent.reward += joy;
                agent.liked += joy;
                agent.liked_by_cue[cue] += joy;
            }
        }
        // Its enemies (see VENDETTA): seen, the grudge faded, the dead let go, and each sparked by sight, place or name.
        const double fierce = 0.5 + agent.feeling(Aggression), fading = VENDETTA_MEMORY > 0 ? 1.0 / VENDETTA_MEMORY : 1.0;
        for (auto it = agent.enemies.begin(); it != agent.enemies.end();) {
            Enemy& enemy = *it;
            const Bitzkey* other = find_agent(enemy.one);
            if (!other || !other->alive() || enemy.grudge < 0.01) {
                if (!enemy.settled && (!other || !other->alive())) ++agent.vendettas_ended;
                it = agent.enemies.erase(it);
                continue;
            }
            enemy.grudge *= 1.0 - fading;
            const double close = one_closeness(agent, enemy.one, sight);
            if (close > 0) {
                enemy.seen_x = other->x;
                enemy.seen_y = other->y;
                enemy.seen_turn = turn_;
            }
            double cue = close;
            if (cue <= 0 && enemy.seen_turn >= 0 && VENDETTA_MEMORY > 0)
                cue = std::clamp(REMEMBERED_CUE, 0.0, 1.0) * std::max(0.0, 1.0 - static_cast<double>(turn_ - enemy.seen_turn) / VENDETTA_MEMORY);
            if (enemy.one == heard_one) cue = std::max(cue, heard);
            enemy.spark *= linger;
            if (VENDETTA > 0 && cue > 0) enemy.spark = std::max(enemy.spark, VENDETTA * enemy.grudge * cue * fierce);
            ++it;
        }
    }
    // Its goal: reached, given up, let go, or held a turn more.
    if (agent.goal_kind != NoGoal) {
        bool met = false, gone = false;
        double close = -1.0;
        if (agent.goal_kind == GoalForThing) {
            close = goal_closeness(agent.goal_kind, agent.goal_target);
            met = close >= 0.99;
        } else if (agent.goal_kind == GoalForOne) {
            const Bitzkey* other = find_agent(agent.goal_target);
            gone = !other || !other->alive();
            close = gone ? 0.0 : goal_closeness(agent.goal_kind, agent.goal_target);
            met = !gone && close >= 0.99;
        } else {
            met = agent.goal_turn < turn_ && agent.last_choice == agent.goal_target;  // the deed done last turn
        }
        // A need's goal is pushed by that need; a desire's pulled by its spark, and not let go for a need met; a project's
        // step by its project, gone with it; an instruction by its urgency (see PROJECT_PULL).
        if (agent.goal_project && agent.project_aim < 0) gone = true;
        const bool pulled = agent.goal_desire || agent.goal_project || agent.goal_instructed;
        const double push = agent.goal_desire ? spark_of(agent.goal_kind, agent.goal_target)
                          : pulled ? agent.goal_urgency : now[static_cast<std::size_t>(std::max(0, agent.goal_need))];
        const bool sated = !pulled && push < GOAL_SATED;
        const double patience = agent.feeling(Patience);
        if (met) {
            double joy = agent.goal_project || agent.goal_vendetta ? 0.0 : GOAL_JOY * agent.goal_urgency * agent.value(GoalValue);  // a project's step: only progress brings joy
            if (agent.goal_instructed) ++agent.instructions_taken;
            if (agent.goal_desire) {  // as much as its pleasure in it has not faded, and fading the more (PLEASURE_FADE)
                if (double* fade = fade_of(agent.goal_kind, agent.goal_target)) {
                    joy *= 1.0 - *fade;
                    *fade += std::clamp(PLEASURE_FADE, 0.0, 1.0) * (1.0 - *fade);
                }
                ++agent.desires_reached;
                agent.desire_reach_turns += turn_ - agent.goal_turn;
            }
            s.goal_relief += joy;
            ++agent.goals_reached;
            agent.goal_reach_turns += turn_ - agent.goal_turn;
            agent.goal_kind = NoGoal;
        } else if (gone || sated) {
            ++agent.goals_dropped;
            agent.goal_kind = NoGoal;
        } else if (turn_ - agent.goal_turn > GOAL_PATIENCE * (0.5 + patience)) {
            s.goal_relief -= GOAL_GIVE_UP;
            ++agent.goals_abandoned;
            agent.goal_kind = NoGoal;
        } else {
            if (close >= 0 && agent.goal_close >= 0) s.goal_relief += GOAL_PROGRESS * ((close > agent.goal_close) - (close < agent.goal_close));
            agent.goal_close = close;
            agent.goal_urgency = std::min(GOAL_URGENCY_MAX, agent.goal_urgency + GOAL_RISE * std::min(1.0, push));
        }
        if (agent.goal_kind == NoGoal) {
            agent.goal_target = agent.goal_need = -1;
            agent.goal_urgency = 0.0;
            agent.goal_close = -1.0;
            agent.goal_desire = false;
            agent.goal_remembered = false;
            agent.goal_project = agent.goal_instructed = agent.goal_vendetta = false;
            agent.instructed_by = -1;
        }
    }
    // What it liked (see DESIRE): the good it felt since last turn, beyond its usual, after what it came nearer and did:
    // its own joys only, not a goal's joy or progress, lest whatever it sought be liked for being sought.
    if (lived && WANTING_RATE > 0) {
        const double rate = std::min(1.0, WANTING_RATE);
        const double good = std::max(0.0, agent.reward - agent.joy_mark - agent.liked);  // liking kept out (see LIKING)
        const double gain = good - agent.good_drift;
        agent.good_drift += rate * (good - agent.good_drift);
        for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
            if (agent.moved[thing] > 0) agent.want_things[thing] += rate * (gain - agent.want_things[thing]);
        }
        if (agent.last_choice >= 0 && agent.last_choice < ACTION_COUNT) {
            double& deed = agent.want_deeds[static_cast<std::size_t>(agent.last_choice)];
            deed += rate * (gain - deed);
        }
        for (std::size_t at = 0; at < agent.relief_ones.size(); ++at) {
            ReliefOne& one = agent.relief_ones[at];
            if (one.close >= 0 && ones_close[at] > one.close) one.want += rate * (gain - one.want);
        }
    }
    for (std::size_t at = 0; at < agent.relief_ones.size(); ++at) agent.relief_ones[at].close = ones_close[at];
    // Projects (see PROJECT_PULL): the long aims sampled, now and then, and learnt against the good felt since.
    const double felt_good = lived ? std::max(0.0, agent.reward - agent.joy_mark) : 0.0;
    agent.aim_good += felt_good;
    const double patience_now = agent.feeling(Patience), mind = (patience_now + agent.feeling(Curiosity)) / 2.0;
    if (PROJECT_EVERY > 0 && (turn_ + agent.identifier) % PROJECT_EVERY == 0) {
        std::array<double, PROJECT_AIMS> measured{};
        const int here_group = hostile_realm(agent);
        for (int aim = 0; aim < PROJECT_AIMS; ++aim)
            measured[static_cast<std::size_t>(aim)] = aim_measure(agent, aim, agent.x, agent.y, here_group, chosen_concept(agent, aim), sight);
        if (agent.aim_sampled && PROJECT_RATE > 0) {
            const double rate = std::min(1.0, PROJECT_RATE);
            const double good = agent.aim_good / PROJECT_EVERY, gain = good - agent.aim_good_drift;
            agent.aim_good_drift += rate * (good - agent.aim_good_drift);
            for (std::size_t aim = 0; aim < PROJECT_AIMS; ++aim) {
                const double moved = std::clamp((measured[aim] - agent.aim_last[aim]) / AIM_SCALE[aim], -1.0, 1.0);
                agent.aim_value[aim] += rate * (moved * gain - agent.aim_value[aim]);
                const double together = moved * gain;  // the way it moved with good felt, when it moved at all
                if (together != 0.0) agent.aim_agree[aim] += rate * ((together > 0 ? 1.0 : -1.0) - agent.aim_agree[aim]);
            }
        }
        agent.aim_last = measured;
        agent.aim_sampled = true;
        agent.aim_good = 0.0;
        if (agent.project_aim < 0 || agent.project_confided) {  // the aim it values most, if enough, its own project
            // its worth, counted only as far as it moved that way consistently (see PROJECT_CONSISTENCY)
            const auto sure = [&](std::size_t aim) {
                const double value = agent.aim_value[aim];
                return value * agent.aim_agree[aim] > 0 ? std::abs(agent.aim_agree[aim]) : 0.0;
            };
            int best = 0;
            const auto score = [&](int aim) {
                if (aim == GroupOwn && agent.aim_value[GroupOwn] < 0 && !wanting(agent)) return 0.0;  // fed, no wish to thin its own (see HOSTILITY_IN_WANT)
                return std::abs(agent.aim_value[static_cast<std::size_t>(aim)]) * sure(static_cast<std::size_t>(aim));
            };
            for (int aim = 1; aim < PROJECT_AIMS; ++aim) {
                if (score(aim) > score(best)) best = aim;
            }
            const double worth = std::abs(agent.aim_value[static_cast<std::size_t>(best)]);
            const int group = hostile_realm(agent);
            const bool targetable = (best != GroupFoes && best != GroupPeace) || group >= 0;
            if (PROJECT_MIN > 0 && targetable && worth * (0.5 + mind) >= PROJECT_MIN && sure(static_cast<std::size_t>(best)) >= PROJECT_CONSISTENCY) {
                agent.project_aim = best;
                agent.project_dir = agent.aim_value[static_cast<std::size_t>(best)] >= 0 ? 1 : -1;
                agent.project_turn = agent.project_progress_turn = turn_;
                agent.project_x = agent.x;
                agent.project_y = agent.y;
                agent.project_group = group;
                agent.project_concept = chosen_concept(agent, best);
                agent.project_last = measured[static_cast<std::size_t>(best)];
                agent.project_confided = false;
                agent.project_from = -1;
                agent.project_deeds = {};
                agent.project_things = {};
                ++agent.projects_taken;
            }
        }
    }
    // Its project: progress felt, what moved it learnt, given up when long without progress; to thin its own, dropped once fed.
    if (agent.project_aim == GroupOwn && agent.project_dir < 0 && !wanting(agent)) agent.project_aim = -1;
    int project_kind = NoGoal, project_target = -1;
    double project_pull = 0.0;
    if (agent.project_aim >= 0) {
        const double m = aim_measure(agent, agent.project_aim, agent.project_x, agent.project_y, agent.project_group, agent.project_concept, sight);
        const double moved = (m - agent.project_last) * agent.project_dir;
        if (moved > 1e-9) {
            s.goal_relief += PROJECT_PROGRESS;
            agent.project_progress_turn = turn_;
            ++agent.project_progress_turns;
        }
        if (lived && RELIEF_RATE > 0) {
            const double rate = std::min(1.0, RELIEF_RATE), gain = std::clamp(moved / AIM_SCALE[static_cast<std::size_t>(agent.project_aim)], -1.0, 1.0);
            if (agent.last_choice >= 0 && agent.last_choice < ACTION_COUNT) {
                double& deed = agent.project_deeds[static_cast<std::size_t>(agent.last_choice)];
                deed += rate * (gain - deed);
            }
            for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
                if (agent.moved[thing] > 0) agent.project_things[thing] += rate * (gain - agent.project_things[thing]);
            }
        }
        agent.project_last = m;
        if (turn_ - agent.project_progress_turn > PROJECT_PATIENCE * (0.5 + patience_now)) {
            if (!agent.project_confided) ++agent.projects_given_up;
            agent.project_aim = -1;
        }
    }
    if (agent.project_aim >= 0) {  // the step it would take: to its site first, else what it learnt moves its aim most
        const bool site = AIM_TARGET[static_cast<std::size_t>(agent.project_aim)] == TargetSite;
        const int dx = agent.project_x - agent.x, dy = agent.project_y - agent.y;
        if (site && distance(agent.project_x, agent.project_y, agent.x, agent.y) > PROJECT_REACH) {
            project_kind = GoalForDeed;
            project_target = std::abs(dx) >= std::abs(dy) ? (dx > 0 ? GoEast : GoWest) : (dy > 0 ? GoSouth : GoNorth);
        } else {
            double best = GOAL_MIN_RELIEF;
            for (int deed = 0; deed < ACTION_COUNT; ++deed) {
                if (agent.project_deeds[static_cast<std::size_t>(deed)] >= best && !(project_kind != NoGoal && agent.project_deeds[static_cast<std::size_t>(deed)] == best)) {
                    best = agent.project_deeds[static_cast<std::size_t>(deed)];
                    project_kind = GoalForDeed;
                    project_target = deed;
                }
            }
            for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) {
                if (agent.project_things[static_cast<std::size_t>(thing)] > best) {
                    best = agent.project_things[static_cast<std::size_t>(thing)];
                    project_kind = GoalForThing;
                    project_target = thing;
                }
            }
        }
        if (project_kind != NoGoal) project_pull = PROJECT_PULL * (0.5 + patience_now) * (agent.project_confided ? CONFIDE_SHARE : 1.0);
    }
    // Its leader's instruction (see INSTRUCTED_PULL): the step one it follows, or one that one confided in, showed in its
    // sight last turn, or a deed-word one of them said to it.
    int instructed_deed = -1, instructor = -1;
    bool instructed_word = false;
    double instructed_pull = 0.0;
    if (INSTRUCTED_PULL > 0 && agent.follows >= 0) {
        for (const Bitzkey* other : around(agent, sight)) {
            if (other == &agent || !other->alive() || distance(other->x, other->y, agent.x, agent.y) > sight) continue;
            if (other->identifier != agent.follows && other->project_from != agent.follows) continue;
            int deed = -1;
            bool word = false;
            if (other->shown_turn == turn_ - 1 && other->shown_step >= 0) deed = other->shown_step;  // by sign
            if (other->plan_open && agent.meant_turn == turn_ - 1 && agent.meant_by_deed && agent.word_from == other->identifier && agent.meant_deed >= 0) {
                deed = agent.meant_deed;  // by word
                word = true;
            }
            if (deed < 0) continue;
            const double pull = INSTRUCTED_PULL * std::clamp(regard_for(agent, *other), 0.0, 1.0);
            if (pull > instructed_pull) {
                instructed_pull = pull;
                instructed_deed = deed;
                instructor = other->identifier;
                instructed_word = word;
            }
        }
    }
    // Its worst need, and what it has found eases that need most; and its strongest desire. The greater pull is a goal,
    // or a better one in place of its own.
    int worst = -1;
    for (int need = 0; need < GOAL_NEEDS; ++need) {
        if (now[static_cast<std::size_t>(need)] >= GOAL_SATED && (worst < 0 || now[static_cast<std::size_t>(need)] > now[static_cast<std::size_t>(worst)])) worst = need;
    }
    int kind = NoGoal, target = -1;
    if (worst >= 0) {
        double best = GOAL_MIN_RELIEF;
        const auto consider = [&](int k, int t) {
            const double value = worth(k, t, worst);
            if (value >= best && !(kind != NoGoal && value == best)) {
                best = value;
                kind = k;
                target = t;
            }
        };
        for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) consider(GoalForThing, thing);
        for (const ReliefOne& one : agent.relief_ones) consider(GoalForOne, one.one);
        for (int deed = 0; deed < ACTION_COUNT; ++deed) consider(GoalForDeed, deed);
    }
    int wish_kind = NoGoal, wish_target = -1;
    bool wish_enemy = false;
    double wish = DESIRE > 0 ? DESIRE_MIN : 0.0;
    if (DESIRE > 0) {
        const auto consider = [&](int k, int t, double spark) {
            if (spark >= wish && !(wish_kind != NoGoal && spark == wish)) {
                wish = spark;
                wish_kind = k;
                wish_target = t;
                wish_enemy = false;
            }
        };
        for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) consider(GoalForThing, thing, agent.spark_things[static_cast<std::size_t>(thing)]);
        for (const ReliefOne& one : agent.relief_ones) consider(GoalForOne, one.one, one.spark);
        for (int deed = 0; deed < ACTION_COUNT; ++deed) consider(GoalForDeed, deed, agent.spark_deeds[static_cast<std::size_t>(deed)]);
        for (const Enemy& enemy : agent.enemies) {  // a vendetta (see VENDETTA)
            if (enemy.spark >= wish && !(wish_kind != NoGoal && enemy.spark == wish)) {
                wish = enemy.spark;
                wish_kind = GoalForOne;
                wish_target = enemy.one;
                wish_enemy = true;
            }
        }
    }
    const double need_pull = kind != NoGoal ? now[static_cast<std::size_t>(worst)] : 0.0;
    bool desired = wish_kind != NoGoal && wish > need_pull;
    if (desired) {
        kind = wish_kind;
        target = wish_target;
    }
    // A project's step, held above a need by its patience (the need pressing the harder each turn it waits), and an
    // instruction: the greatest pull is the goal.
    double pull = desired ? wish : need_pull;
    const double held_up = project_pull * (1.0 + PROJECT_RESOLVE * patience_now) / (1.0 + GOAL_RISE * agent.project_waited);
    bool projected = false, instructed = false;
    if (project_kind != NoGoal && held_up > pull) {
        projected = true;
        desired = false;
        kind = project_kind;
        target = project_target;
        pull = held_up;
    }
    if (instructed_deed >= 0 && instructed_pull > pull) {
        instructed = true;
        projected = desired = false;
        kind = GoalForDeed;
        target = instructed_deed;
        pull = instructed_pull;
    }
    if (projected && worst >= 0) ++agent.project_waited;
    else if (!projected) agent.project_waited = 0;
    if (kind != NoGoal) {
        const bool same = kind == agent.goal_kind && target == agent.goal_target && desired == agent.goal_desire && projected == agent.goal_project &&
                          instructed == agent.goal_instructed && (desired || projected || instructed || worst == agent.goal_need);
        bool adopt = agent.goal_kind == NoGoal;
        if (agent.goal_kind != NoGoal && !same) {
            const double margin = 1.0 + GOAL_STUBBORNNESS * 2.0 * agent.feeling(Patience);
            double held = 0.0, offered = 0.0;
            const bool held_pulled = agent.goal_desire || agent.goal_project || agent.goal_instructed;
            if (!desired && !projected && !instructed && !held_pulled) {  // need against need: each by how much it eases its need
                held = now[static_cast<std::size_t>(agent.goal_need)] * worth(agent.goal_kind, agent.goal_target, agent.goal_need);
                offered = need_pull * worth(kind, target, worst);
            } else {  // a desire in it: pull against pull
                held = agent.goal_desire ? spark_of(agent.goal_kind, agent.goal_target)
                     : held_pulled ? agent.goal_urgency : now[static_cast<std::size_t>(std::max(0, agent.goal_need))];
                offered = pull;
            }
            if (offered > std::max(0.0, held) * margin) {
                adopt = true;
                ++agent.goals_switched;
            }
        }
        if (adopt) {
            agent.goal_kind = kind;
            agent.goal_target = target;
            agent.goal_need = desired || projected || instructed ? -1 : worst;
            agent.goal_desire = desired;
            agent.goal_project = projected;
            agent.goal_instructed = instructed;
            agent.goal_vendetta = desired && wish_enemy && kind == GoalForOne && target == wish_target;
            if (agent.goal_vendetta) ++agent.vendettas_formed;
            agent.instructed_by = instructed ? instructor : -1;
            if (instructed) ++(instructed_word ? agent.instructed_by_word : agent.instructed_by_sign);
            agent.goal_turn = turn_;
            agent.goal_urgency = std::min(GOAL_URGENCY_MAX, pull);
            agent.goal_close = goal_closeness(kind, target);
            ++agent.goals_formed;
            if (desired) {
                ++agent.desires_formed;
                int from = CueNone;
                if (kind == GoalForThing) from = agent.spark_from_things[static_cast<std::size_t>(target)];
                else if (kind == GoalForDeed) from = agent.spark_from_deeds[static_cast<std::size_t>(target)];
                else for (const ReliefOne& one : agent.relief_ones) if (one.one == target) from = one.spark_from;
                ++agent.desires_by_cue[static_cast<std::size_t>(std::clamp(from, 0, SPARK_CUES - 1))];
            }
        }
    }
    // Ingenuity (see OPENS_RATE): its goal shut to it, the steps it seeks toward it, each what it learnt opens the one above.
    const auto node_of = [](int k, int t) { return k == GoalForThing ? t : k == GoalForDeed ? OUTSIDE_SEEN + t : -1; };
    const auto shut = [&](int node) {
        if (node < OUTSIDE_SEEN) return senses[OUTSIDE_SENSES[static_cast<std::size_t>(node)]] <= 0 && !place_of(GoalForThing, node);
        return !available[static_cast<std::size_t>(node - OUTSIDE_SEEN)];
    };
    const int root = agent.goal_kind != NoGoal ? node_of(agent.goal_kind, agent.goal_target) : -1;
    if (root < 0 || agent.goal_turn != agent.chain_goal_turn) {  // a new goal, or none, or a companion: no steps of old
        if (!agent.goal_steps.empty()) ++agent.chains_unfinished;
        agent.goal_steps.clear();
        agent.failed_links.clear();
        agent.chain_goal_turn = root < 0 ? -1 : agent.goal_turn;
    }
    if (root >= 0) {
        const auto above = [&](std::size_t at) { return at == 0 ? root : agent.goal_steps[at - 1]; };
        while (!agent.goal_steps.empty()) {  // a step reached, done or close, hands back to the one above
            const int step = agent.goal_steps.back();
            const bool reached = step < OUTSIDE_SEEN ? open_now[static_cast<std::size_t>(step)]
                                                     : agent.step_turn < turn_ && agent.last_choice == step - OUTSIDE_SEEN;
            if (!reached) break;
            const int up = above(agent.goal_steps.size() - 1);
            for (OpensLink& link : agent.opens) {
                if (link.from != step || link.to != up) continue;
                if (!link.used) ++agent.links_first_followed;
                link.used = true;
            }
            ++agent.steps_reached;
            agent.goal_steps.pop_back();
            agent.step_turn = turn_;
        }
        for (std::size_t at = 0; at < agent.goal_steps.size(); ++at) {  // what it sought a step for, open now: no need of the rest
            if (!shut(above(at))) {
                agent.goal_steps.resize(at);
                break;
            }
        }
        const double patience = agent.feeling(Patience);
        if (!agent.goal_steps.empty() && turn_ - agent.step_turn > GOAL_PATIENCE * (0.5 + patience) / 2.0) {
            // held too long: that step given up, its link weakened and not tried again for this goal
            const int step = agent.goal_steps.back(), up = above(agent.goal_steps.size() - 1);
            for (OpensLink& link : agent.opens) {
                if (link.from == step && link.to == up) link.strength += std::min(1.0, std::max(0.0, OPENS_RATE)) * (0.0 - link.strength);
            }
            agent.failed_links.emplace_back(step, up);
            agent.goal_steps.pop_back();
            agent.step_turn = turn_;
            ++agent.steps_given_up;
        }
        const double mind = (patience + agent.feeling(Curiosity)) / 2.0;
        const int depth = 1 + static_cast<int>(std::lround(std::max(0.0, PLAN_DEPTH) * mind));
        while (static_cast<int>(agent.goal_steps.size()) < depth) {
            const int current = agent.goal_steps.empty() ? root : agent.goal_steps.back();
            if (!shut(current)) break;
            const OpensLink* best = nullptr;
            for (const OpensLink& link : agent.opens) {
                if (link.to != current || link.from == root || std::find(agent.goal_steps.begin(), agent.goal_steps.end(), link.from) != agent.goal_steps.end()) continue;
                if (std::find(agent.failed_links.begin(), agent.failed_links.end(), std::make_pair(link.from, link.to)) != agent.failed_links.end()) continue;
                if (link.strength * (0.5 + mind) < OPENS_MIN) continue;
                if (!best || link.strength > best->strength) best = &link;
            }
            if (!best) break;
            if (agent.goal_steps.empty()) ++agent.chains_begun;
            agent.goal_steps.push_back(best->from);
            agent.step_turn = turn_;
        }
    }
    // Asking (see HELPED_JOY): its goal stuck, or come free soon after it called while stuck, one of its kind beside it.
    const bool stuck = root >= 0 && shut(root);
    if (agent.goal_kind != NoGoal) ++(stuck ? agent.stuck_turns : agent.free_turns);
    if (stuck && agent.goal_project) ++agent.project_stuck_turns;
    if (agent.stuck && !stuck && agent.goal_kind != NoGoal && agent.goal_turn == agent.stuck_goal_turn) {
        const bool called = agent.help_call_turn >= 0 && turn_ - agent.help_call_turn <= HELP_WINDOW;
        if (agent.goal_project) ++(called ? agent.project_unstuck_after_call : agent.project_unstuck_silent);
        ++(called ? agent.unstuck_after_call : agent.unstuck_silent);
    }
    agent.stuck = stuck;
    if (stuck) agent.stuck_goal_turn = agent.goal_turn;
    // Its project, sensed (see PROJECT_PULL).
    if (agent.project_aim >= 0) {
        senses[SensePlan + PlanHeld] = agent.project_confided ? 0.5 : 1.0;
        senses[SensePlan + PlanProgressing] = turn_ - agent.project_progress_turn <= DAY_LENGTH ? 1.0 : 0.0;
        const int target_kind = AIM_TARGET[static_cast<std::size_t>(agent.project_aim)];
        if (target_kind == TargetSite) {
            const double steps = std::max(1, distance(agent.project_x, agent.project_y, agent.x, agent.y));
            senses[SensePlan + PlanEast] = (agent.project_x - agent.x) / steps;
            senses[SensePlan + PlanSouth] = (agent.project_y - agent.y) / steps;
        }
        senses[SensePlan + PlanSite + target_kind] = 1.0;
        senses[SensePlan + PlanRaise] = agent.project_dir;
    }
    // Felt, and sensed: the goal's urgency and need, but what it seeks now, its step if it has one.
    if (agent.goal_kind != NoGoal) {
        s.goal_unease = GOAL_UNEASE * agent.goal_urgency;
        senses[SenseGoal + Goal] = 1.0;
        senses[SenseGoal + GoalUrgency] = agent.goal_urgency / GOAL_URGENCY_MAX;
        int seek_kind = agent.goal_kind, seek = agent.goal_target;
        double seek_close = agent.goal_close;
        if (!agent.goal_steps.empty()) {
            const int step = agent.goal_steps.back();
            seek_kind = step < OUTSIDE_SEEN ? GoalForThing : GoalForDeed;
            seek = step < OUTSIDE_SEEN ? step : step - OUTSIDE_SEEN;
            const bool remembered_goal = agent.goal_remembered;
            seek_close = seek_kind == GoalForThing ? goal_closeness(seek_kind, seek) : -1.0;
            agent.goal_remembered = remembered_goal;
            const double deep = static_cast<double>(agent.goal_steps.size());
            senses[SenseGoal + GoalDepth] = deep / (deep + 1.0);
        }
        senses[SenseGoal + GoalCloseness] = std::max(0.0, seek_close);
        if (const auto place = place_of(seek_kind, seek)) {  // its way there
            const double steps = std::max(1, distance(place->x, place->y, agent.x, agent.y));
            senses[SenseGoal + GoalEast] = (place->x - agent.x) / steps;
            senses[SenseGoal + GoalSouth] = (place->y - agent.y) / steps;
        }
        if (agent.stuck) senses[SenseGoal + GoalStuck] = 1.0;  // shut to it (see HELPED_JOY)
        if (agent.goal_project) senses[SenseGoal + GoalProject] = 1.0;
        if (agent.goal_instructed) senses[SenseGoal + GoalInstructed] = 1.0;
        if (agent.goal_vendetta) senses[SenseGoal + GoalEnemy] = 1.0;
        if (agent.goal_desire) senses[SenseGoal + GoalDesire] = 1.0;
        else if (agent.goal_need >= 0) senses[SenseGoal + GoalNeed + agent.goal_need] = 1.0;
        if (seek_kind == GoalForThing) {
            senses[SenseGoal + GoalThing + seek] = 1.0;
        } else if (seek_kind == GoalForOne) {
            senses[SenseGoal + GoalOne] = 1.0;
            if (const Bitzkey* other = find_agent(agent.goal_target)) {
                senses[SenseGoal + GoalOneRegard] = std::clamp(regard_for(agent, *other), -1.0, 1.0);
                senses[SenseGoal + GoalOneFamily] = family(agent, *other) ? 1.0 : 0.0;
            }
        } else {
            senses[SenseGoal + GoalDeed + seek] = 1.0;
        }
    }
}

void Simulation::inherit_relief(Bitzkey& child, const Bitzkey& mother, const Bitzkey* father) {
    // What eased its parents' needs, a share of it, as if it had learnt it (see RELIEF_INHERIT); and what they liked
    // (see WANTING_INHERIT).
    const double share = std::clamp(RELIEF_INHERIT, 0.0, 1.0), liked = std::clamp(WANTING_INHERIT, 0.0, 1.0);
    const auto parents = [&](auto member, std::size_t at) { return father ? ((mother.*member)[at] + ((*father).*member)[at]) / 2 : (mother.*member)[at]; };
    if (share > 0) {
        for (int need = 0; need < GOAL_NEEDS; ++need) {
            const auto n = static_cast<std::size_t>(need);
            for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
                const double both = father ? (mother.relief_things[n][thing] + father->relief_things[n][thing]) / 2 : mother.relief_things[n][thing];
                child.relief_things[n][thing] = share * both;
            }
            for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) {
                const double both = father ? (mother.relief_deeds[n][deed] + father->relief_deeds[n][deed]) / 2 : mother.relief_deeds[n][deed];
                child.relief_deeds[n][deed] = share * both;
            }
        }
    }
    if (liked > 0) {
        for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) child.want_things[thing] = liked * parents(&Bitzkey::want_things, thing);
        for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) child.want_deeds[deed] = liked * parents(&Bitzkey::want_deeds, deed);
    }
    // And what the long aims were worth to them (see PROJECT_INHERIT).
    const double aims = std::clamp(PROJECT_INHERIT, 0.0, 1.0);
    for (std::size_t aim = 0; aim < PROJECT_AIMS; ++aim) child.aim_value[aim] = aims * (father ? (mother.aim_value[aim] + father->aim_value[aim]) / 2 : mother.aim_value[aim]);
    // And what they learnt opens what (see OPENS_INHERIT): a share of each link, the parents' averaged, the strongest kept.
    const double opened = std::clamp(OPENS_INHERIT, 0.0, 1.0);
    child.opens.clear();
    if (opened > 0) {
        std::vector<OpensLink> links;
        const double each = father ? 0.5 : 1.0;
        for (const Bitzkey* parent : {&mother, father}) {
            if (!parent) continue;
            for (const OpensLink& link : parent->opens) {
                const auto it = std::find_if(links.begin(), links.end(), [&](const OpensLink& l) { return l.from == link.from && l.to == link.to; });
                if (it != links.end()) it->strength += each * link.strength;
                else links.push_back(OpensLink{link.from, link.to, each * link.strength, false});
            }
        }
        for (OpensLink& link : links) link.strength *= opened;
        std::stable_sort(links.begin(), links.end(), [](const OpensLink& a, const OpensLink& b) { return a.strength > b.strength; });
        if (static_cast<int>(links.size()) > OPENS_LINKS) links.resize(static_cast<std::size_t>(OPENS_LINKS));
        child.opens = std::move(links);
    }
}

bool Simulation::speak_beside(Bitzkey& agent, const Bitzkey& other) {
    // Up to the other, no nearer than beside it, and its call this turn said to that one alone, just loud enough: heard
    // by that one only, and only if it got beside it (see hear in sense).
    const Cell there = spot(other);
    const int away = distance(there.x, there.y, agent.x, agent.y);
    if (away > 1) move_toward(agent, there.x, there.y, std::min(agent.pace(), away - 1));
    agent.address_turn = turn_;
    const bool lives = in_reach(other) ? other.alive() : other.was_alive;
    agent.address_to = lives && distance(there.x, there.y, agent.x, agent.y) <= 1 ? other.identifier : -1;
    return agent.address_to >= 0;
}

void Simulation::craft_arrows(Bitzkey& agent, Bitzkey& archer) {
    if (!archer.bow || at_hand(agent, -1, nearby(agent, 1)).wood <= 0) {  // the bow or the wood gone since it chose
        agent.last_action = "had nothing to craft";
        return;
    }
    constexpr int bow = MakeBow - MakeBoneAxe;
    const Parts wood{0, 0, 1, 0};
    use_parts(agent, -1, &wood);
    archer.bow_uses = BOW_USES;
    int& tries = agent.craft_tries[static_cast<std::size_t>(bow)];
    tries = std::min(CRAFT_TRIES, tries + 1);  // a step toward mastering the bow
    agent.reward += CRAFT_JOY * (0.5 + agent.feeling(Curiosity));
    if (&archer != &agent) {
        note_deed(archer, agent, 1.0, 1.0, PlainDeed, true);  // a gift, a kindness
        note_first("made_arrows_for_another", agent.species, agent.identifier);
    }
    note_first("made_arrows", agent.species, agent.identifier);
    agent.last_action = "crafted arrows";
    deed_seen(agent, CRAFT_DEED, nullptr, SkillDeed, bow, CraftCulture);
}

void Simulation::rot_works() {
    for (std::size_t cell = 0; cell < works_.size(); ++cell) {
        Work& work = works_[cell];
        if (work.craft < 0 || turn_ - work.turn < SITE_TURNS) continue;
        const int x = static_cast<int>(cell % width_), y = static_cast<int>(cell / width_);
        add_to_pile(x, y, StonePile, work.stone);  // fallen apart, its stone, bone and wood lie where it was
        add_to_pile(x, y, BonePile, work.bone);
        add_to_pile(x, y, WoodPile, work.wood);
        if (work.stone + work.bone + work.wood > 0) any_piles_ = true;
        work = Work{};
    }
}

void Simulation::take_gear(Bitzkey& agent, Situation& s) {
    const Cell pile = *s.gear_pile;
    move_toward(agent, pile.x, pile.y);
    if (distance(pile.x, pile.y, agent.x, agent.y) > 1 || pile_at(pile.x, pile.y, s.gear_kind) <= 0) {
        agent.last_action = "sought a pile";
        return;
    }
    int& wear = pile_turns_[s.gear_kind][static_cast<std::size_t>(pile.y) * width_ + pile.x];
    const int uses = wear / pile_at(pile.x, pile.y, s.gear_kind);  // its share of the pile's wear
    wear -= uses;
    add_to_pile(pile.x, pile.y, s.gear_kind, -1);
    const bool had_weapon = agent.wielding(), had_armour = agent.wearing();
    switch (s.gear_kind) {
        case BoneAxePile: agent.spare_tools.push_back({BoneAxe, uses}); break;  // to hand if the best (see arrange)
        case ClubPile: agent.spare_tools.push_back({Club, uses}); break;
        case StoneAxePile: agent.spare_tools.push_back({StoneAxe, uses}); break;
        case BowPile:  // empty, perhaps, awaiting arrows
            agent.bow = true;
            agent.bow_uses = std::max(0, BOW_USES - uses);
            break;
        case BoneArmourPile: agent.armour = BoneArmour; agent.armour_uses = uses; break;
        default: agent.armour = WoodArmour; agent.armour_uses = uses;
    }
    arrange(agent);
    donned(agent, had_weapon, had_armour);
    agent.last_action = "took gear";
}

double Simulation::armed(const Bitzkey& animal) {
    const double share = animal.species == Species::Predator  ? 1.0
                         : animal.species == Species::Omnivore ? 0.75
                         : animal.species == Species::Grazer   ? 0.5
                                                               : 0.0;
    return animal.physique(Weapons) * (share > 0 ? PREDATOR_WEAPONS * share : 1.0);
}

void Simulation::attack(Bitzkey& agent, Bitzkey& victim, std::string_view activity) {
    if (safe_inside(victim)) {  // safe at rest inside
        agent.last_action = "missed";
        return;
    }
    if (victim.species != Species::Plant && SMALL_HIDING > 0 && victim.body[Size] < TRAIT_MAX) {  // a small animal may slip away
        const double smallness = 1 - victim.physique(Size);
        if (rng().random() < SMALL_HIDING * smallness * smallness) {
            agent.last_action = "missed";
            exhausted(agent);
            return;
        }
    }
    if (victim.species != Species::Plant) {  // gaze (see GAZE_SENSE): the struck saw it look at it, and is forewarned
        auto& gaze = gaze_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
        ++gaze.strikes;
        if (victim.gazer == agent.identifier && victim.gazed_at && victim.gazer_turn >= turn_ - 1) {
            ++gaze.strikes_seen;
            if (GAZE_WARNING > 0 && rng().random() < GAZE_WARNING) {
                ++gaze.warned_misses;
                agent.last_action = "missed";
                exhausted(agent);
                return;
            }
        }
    }
    const double empathy = agent.feeling(Empathy);
    const double joy = FIGHT_JOY * agent.feeling(Aggression) * (1 - 0.6 * empathy) * (1 - 0.75 * agent.feeling(Tolerance));
    double blow = damage(agent, victim);
    gear_pays(agent, victim, blow);
    gear_witnessed(agent, victim);
    wear_weapon(agent);
    wear_armour(victim);
    int mates = 0;  // herd-mates alongside the prey, up to PACK_MATES
    for (const Bitzkey* other : around(victim, 1)) {
        if (other != &agent && herd_mate(agent, *other) && ++mates >= PACK_MATES) break;
    }
    if (mates > 0) {
        blow *= 1 + PACK_BONUS * mates * agent.herd_instinct() * land_herd(agent);  // hunting as a pack, the more so in its own land
        agent.reward += JOINED_HUNT_JOY * (0.5 + agent.herd_instinct());  // and glad of it
    }
    blow *= land_guard(victim, agent);  // and harder to bring down in its own land
    victim.health -= blow;
    const bool eats = agent.species != Species::Grazer;  // a grazer strikes, but makes no meal of it
    if (eats) agent.nourish(5, true);
    agent.hunger += STRIKE_EFFORT * blow / agent.stomach;  // the harder the blow, the more it costs
    agent.reward += joy + harm_felt(agent, regard_for(agent, victim));
    if (victim.species != Species::Plant) tally_attack(agent, victim);
    agent.last_action = "attacked";
    experience(agent, Hit);
    const bool killed = !victim.alive();
    if (victim.species != Species::Plant) {  // a vendetta's harm: its grudge follows the joy of it (see VENDETTA)
        for (Enemy& enemy : agent.enemies) {
            if (enemy.one != victim.identifier) continue;
            enemy.grudge += std::clamp(VENDETTA_RATE, 0.0, 1.0) * (harm_felt(agent, regard_for(agent, victim)) - enemy.grudge);
            if (killed && !enemy.settled) {
                enemy.settled = true;
                ++agent.vendettas_settled;
            }
        }
        if (!killed) record_enemy(victim, agent.identifier, ENEMY_STRUCK);
        else {  // its kin and its own group who saw it killed hold the killer an enemy
            const int killer = agent.identifier, dead = victim.identifier;
            const auto mourn = [this, killer, dead] {
                const Bitzkey* body = find_agent(dead);
                if (!body) return;
                for (Bitzkey* other : around(*body, MAX_SIGHT)) {
                    if (!other->alive() || !other->brain || other->identifier == killer || distance(other->x, other->y, body->x, body->y) > other->sight) continue;
                    if (family(*other, *body)) record_enemy(*other, killer, ENEMY_KIN_KILLED);
                    else if (other->species == body->species && other->realm >= 0 && other->realm == body->realm) record_enemy(*other, killer, ENEMY_GROUP_KILLED);
                }
            };
            if (!later(mourn)) mourn();
        }
    }
    if (!killed) {
        victim.last_action = "wounded";
        struck(victim, agent);
        experience(victim, Wounded);
        const auto close_by = nearby(victim, 2);
        if (std::none_of(close_by.begin(), close_by.end(), [&](const Bitzkey* other) { return other->species == victim.species; })) {
            experience(victim, WoundedAlone);
        }
    } else {
        const double meal = eats ? KILL_MEAL + KILL_MEAL_FOR_SIZE * victim.physique(Size) : 0.0;
        if (eats) agent.nourish(meal, true);
        agent.reward += 2 * joy;
        witness(agent, meal / agent.stomach / 100);  // its pack sees it succeed: the fullness it gained
        if ((rival_weight(agent, victim) > 0 || is_foe(agent, victim)) && wanting(agent)) {  // one fewer rival for the feeding ground, in want
            agent.reward += RIVAL_KILL_JOY * agent.rivalry * (1 - 0.5 * agent.feeling(Tolerance)) * agent.value(GloryValue);
        }
        experience(agent, Kill);
    }
    const double pain = EMPATHY_PAIN * (killed ? 2 : 1);
    agent.reward -= pain * empathy * (same_kind(agent, victim) ? 1.0 : OTHER_KIND);
    for (Bitzkey* witness : around(victim, 2)) {
        if (witness != &agent && witness->brain) {
            const double kinship = witness->species == victim.species ? 1.0 : OTHER_KIND;
            witness->reward -= pain * witness->feeling(Empathy) * kinship;
        }
    }
    if (killed) die(victim, "killed", &agent, activity);

    const double sting = (victim.species == Species::Omnivore ? 0.0  // an omnivore's weapons are for fighting, not spines
                                                              : 4.5 * armed(victim) * defence_share(victim) * (1 - 0.6 * agent.toughness)) *
                         (agent.species == Species::Predator ? PREDATOR_STING : 1.0);  // a predator takes spines half as hard
    if (sting > 0) {
        agent.health -= sting;
        experience(agent, Stung);
        if (!agent.alive()) die(agent, "killed", &victim, "spines");  // its victim's spines
    }
    exhausted(agent);
    if (agent.species == Species::Predator && agent.alive() && blow > std::max(0.0, sting)) agent.reward += ATTACK_JOY;  // a blow that went its way
}

int Simulation::sight_now(const Bitzkey& agent) const {
    if (agent.nocturnal == night(agent.x)) return agent.sight;  // in its own hours
    return std::max(1, static_cast<int>(py_round(agent.sight * OFF_HOURS_SIGHT)));
}

void Simulation::exhausted(Bitzkey& agent) {
    // A blow's effort, or a long way gone, can leave an animal starved: it dies there, rather than
    // lingering as a body whose death was never recorded.
    if (!agent.alive() && !agent.died_turn) die(agent, "exhausted");
}

void Simulation::defend(Bitzkey& agent, Bitzkey& assailant, bool for_herd) {
    const double blow = damage(agent, assailant, true) * land_guard(assailant, agent);  // less, at one in its own land
    gear_pays(agent, assailant, blow);
    gear_witnessed(agent, assailant);
    wear_weapon(agent);
    wear_armour(assailant);
    assailant.health -= blow;
    agent.hunger += STRIKE_EFFORT * blow / agent.stomach;
    experience(assailant, Stung);
    if (agent.species != Species::Plant) {
        agent.reward += FIGHT_JOY * agent.feeling(Aggression) * (1 - 0.6 * agent.feeling(Empathy)) *
                        (1 - 0.75 * agent.feeling(Tolerance));  // as attacking is
        if (for_herd) {
            agent.reward += HERD_DEFEND_JOY * agent.herd_instinct();
            bond_in_defence(agent, assailant);
        }
        agent.last_action = "defended";
        experience(agent, Defended);
    }
    if (!assailant.alive()) {
        die(assailant, "killed", &agent, "defending");
    } else if (assailant.species != Species::Plant) {
        struck(assailant, agent);
    }
    exhausted(agent);
}

void Simulation::share_hearths(const std::vector<Bitzkey*>& agents, const std::vector<Sensed>& plans) {
    // Those beside a fire of their own or their herd's, together: each thinks the better of the others, a little each turn.
    if (SHARED_BOND <= 0) return;
    std::map<std::pair<int, int>, std::vector<Bitzkey*>> hearths;  // by the fire's column and row
    for (std::size_t index = 0; index < agents.size(); ++index) {
        Bitzkey* agent = agents[index];
        const std::optional<Cell>& fire = plans[index].situation.fire;
        if (!fire || !agent->alive() || !agent->brain || distance(agent->x, agent->y, fire->x, fire->y) > HEARTH_REACH) continue;
        if (!fire_friendly(*agent, *fire)) continue;
        std::vector<Bitzkey*>& company = hearths[{fire->x, fire->y}];
        if (static_cast<int>(company.size()) < HEARTH_COMPANY) company.push_back(agent);
    }
    for (const auto& [cell, company] : hearths) {
        for (Bitzkey* one : company) {
            for (const Bitzkey* other : company) {
                if (one != other) note_deed(*one, *other, HEARTH_DEED, SHARED_BOND);
            }
        }
    }
}

void Simulation::bond_in_defence(Bitzkey& defender, const Bitzkey& assailant) {
    // The herd-mates it struck back for think the better of it, and it of them, having stood together; those who saw it, too.
    for (Bitzkey* other : around(defender, 2)) {
        if (other == &defender || !other->alive() || !other->brain || other->assailant != assailant.identifier || !herd_mate(defender, *other)) continue;
        note_deed(*other, defender, DEFENCE_DEED);
        if (SHARED_BOND > 0) note_deed(defender, *other, DEFENCE_DEED, SHARED_BOND);
    }
    deed_seen(defender, DEFENCE_DEED, &assailant);
}

void Simulation::struck(Bitzkey& victim, const Bitzkey& striker) {
    victim.assailant = striker.identifier;
    victim.struck_turn = turn_;
    note_deed(victim, striker, BLOW_DEED, 1.0, HarmDeed);
    deed_seen(striker, BLOW_DEED, &victim, HarmDeed);
    victim.danger_memory = Place{victim.x, victim.y, turn_};
    int herd_near = 0;
    for (Bitzkey* other : around(victim, 2)) {
        if (other == &striker || !other->brain) continue;
        herd_near += herd_mate(victim, *other);
        if (herd_mate(*other, victim) || follows(*other, victim)) {  // its herd, and its followers
            other->alarm = striker.identifier;
            // beside the striker, or the blow came from afar, as an arrow does: the herd may answer it
            if (distance(other->x, other->y, striker.x, striker.y) <= 1 || distance(victim.x, victim.y, striker.x, striker.y) > 1) {
                other->herd_assailant = striker.identifier;
            }
        }
    }
    const double unhurt = PANIC[0], dying = PANIC[1];
    const double hurt = 1 - std::max(0.0, victim.health) / victim.max_health;
    const double steadied = std::max(0.0, 1 - HERD_SAFETY * victim.herd_instinct() * land_herd(victim) * std::min(3, herd_near) / 3);
    // Its land and its wars steady it, or not: in its own land, even a born coward may stand.
    const double nerved = nerve(victim, &striker);
    const bool coward = victim.species == Species::Omnivore && COWARDLY_OMNIVORES != 0 && (nerved >= 1 || rng().random() < nerved);  // an omnivore struck always breaks
    const double chance = std::max(victim.fearfulness() * (unhurt + (dying - unhurt) * hurt) * steadied,
                                   CARRION_COWARDICE * victim.scavenger()) * nerved;  // and a carrion-eater, the more so the more it is one
    if (coward || rng().random() < chance) {
        victim.panicked = true;
        experience(victim, Panicked);
    }
}

bool Simulation::primal_fear(Bitzkey& agent, const Bitzkey* hunter) {
    if (!hunter || agent.species == Species::Plant) {
        agent.primal_fear = false;
        return false;
    }
    if (!agent.primal_fear) {
        const double lopsided = disparity(agent, *hunter);
        if (lopsided > 0) {
            const double chance =
                PRIMAL_FEAR * lopsided * (agent.species == Species::Predator ? PRIMAL_FEAR_PREDATORS : 1.0) * agent.unafraid() * nerve(agent, hunter);
            if (rng().random() < chance) {
                agent.primal_fear = true;
                experience(agent, Panicked);
            }
        }
    }
    return agent.primal_fear;
}

double Simulation::disparity(const Bitzkey& agent, const Bitzkey& opponent) {
    const double mine = looming_damage(agent, opponent) / std::max(1.0, looming_health(opponent));
    const double theirs = looming_damage(opponent, agent) / std::max(1.0, looming_health(agent));
    return theirs <= mine ? 0.0 : 1 - mine / theirs;
}

namespace {
// Size and strength, as shares of their full range, as they count in sizing up a fight.
std::pair<double, double> looming(const Bitzkey& animal) {
    const double more = animal.species == Species::Predator ? static_cast<double>(PREDATOR_LOOMS) / TRAIT_MAX : 0.0;
    return {animal.physique(Size) + more, animal.physique(Strength) + more};
}
}  // namespace

double Simulation::looming_damage(const Bitzkey& attacker, const Bitzkey& defender) {
    const auto [size, strength] = looming(attacker);
    const double defender_size = looming(defender).first;
    const double might = (1 - SIZE_IN_MIGHT) * strength + SIZE_IN_MIGHT * size;
    const double toughness = (1 - SIZE_IN_MIGHT) * defender.physique(Armour) + SIZE_IN_MIGHT * defender_size;
    return STRIKE_FORCE * (2 + 9 * might) * (1 + 0.75 * armed(attacker)) * (1 - 0.6 * toughness);
}

double Simulation::looming_health(const Bitzkey& animal) {
    return animal.health * (60.0 + 90 * looming(animal).first) / animal.max_health;
}

void Simulation::breed(Bitzkey& first, Bitzkey& second) {
    // The parent that chose to breed conceives the litter and carries it for its gestation.
    note_deed(first, second, MATING_DEED);
    note_deed(second, first, MATING_DEED);
    ++first.matings;
    ++second.matings;
    // Wished into it (see WISHED_MATING_JOY): one wished to breed, and the other met that wish and now breeds with it.
    for (int side = 0; side < 2 && WISHED_MATING_JOY > 0; ++side) {
        Bitzkey& caller = side ? second : first;
        Bitzkey& comer = side ? first : second;
        if (comer.breed_wish_from == caller.identifier && comer.breed_wish_turn >= 0 && turn_ - comer.breed_wish_turn <= WOO_WINDOW) {
            caller.wished_mating_turn = turn_;
            comer.wished_came_turn = turn_;
            ++caller.wished_matings;
            ++comer.wished_comings;
        }
    }
    // Wooed (see WOO_JOY): one called ready to breed, and the other heard it from afar, moved, and came.
    for (int side = 0; side < 2 && WOO_JOY > 0; ++side) {
        Bitzkey& caller = side ? second : first;
        Bitzkey& comer = side ? first : second;
        if (caller.woo_call_turn < 0 || turn_ - caller.woo_call_turn > WOO_WINDOW || comer.woo_to != caller.identifier ||
            comer.woo_move_turn < caller.woo_call_turn || turn_ - comer.woo_move_turn > WOO_WINDOW) continue;
        caller.wooed_turn = turn_;
        caller.wooed_said = caller.voiced_turn == caller.woo_call_turn && !caller.habits.empty();
        if (caller.wooed_said) {
            caller.wooed_senses = caller.habits.back().senses;
            caller.wooed_sounds = caller.habits.back().said;
            const int first_sound = caller.wooed_sounds[0];
            if (first_sound >= 0 && first_sound < 5) ++caller.woo_calls[static_cast<std::size_t>(first_sound)];
        }
        ++caller.wooed_count;
        caller.wooed_far_total += comer.woo_far;
        comer.came_turn = turn_;
        ++comer.came_count;
        comer.woo_to = -1;
        note_first("wooed", caller.species, caller.identifier);
        break;
    }
    const std::array<std::pair<int, int>, 2> parents = {std::pair{first.trait(Litter), first.trait(Size)},
                                                        std::pair{second.trait(Litter), second.trait(Size)}};
    int litter = litter_size(parents);
    if (BRAIN_LITTER > 0) {  // bigger-brained parents have smaller litters, by their mean inborn intellect
        const double bright = (first.inborn[Intellect] + second.inborn[Intellect]) / (2.0 * TRAIT_MAX);
        litter = std::max(1, static_cast<int>(litter * (1 - BRAIN_LITTER * bright) + 0.5));
    }
    if (CROWDING_LIMIT) litter = std::max(1, static_cast<int>(litter * (1 - static_cast<double>(crowding(first, second, true)) / CROWDING_LIMIT) + 0.5));  // its own kind
    if (const double needed = food_needed(first); needed > 0) {  // litters follow food only while food limits breeding
        litter = std::max(1, static_cast<int>(litter * std::min(1.0, food_supply(first) / (2 * needed)) + 0.5));
    }
    // A grazer's litters follow the plants in its home band, a predator's the prey, an omnivore's both, half each.
    litter = std::max(1, static_cast<int>(litter * home_fed(first) + 0.5));
    if (NEWBORN_FOOD) {  // only as many young as the parents could feed, rather than many born starving
        // What the parents could give, BREEDING_COST_MOST of each stomach (or what each has left), whatever they pay:
        // neither a fertile parent's cheap breeding nor a hunter's halved cost shrinks its litters.
        const std::array<double, 2> could = {std::min(BREEDING_COST_MOST, std::max(0.0, 100 - first.hunger)) * first.stomach,
                                             std::min(BREEDING_COST_MOST, std::max(0.0, 100 - second.hunger)) * second.stomach};
        const double could_give = py_sum(could);
        const double stomach = (first.stomach + second.stomach) / 2;
        litter = std::max(1, std::min(litter, static_cast<int>(could_give / (NEWBORN_FOOD * stomach))));
    }
    litter = static_cast<int>(std::max(1.0, std::min(static_cast<double>(litter), room())));
    // Each parent pays its breeding cost, and at least its half of what its young need, NEWBORN_FOOD of a stomach each,
    // so a large litter costs what it is worth rather than being born starving.
    const std::array<double, 2> costs = {std::max(first.breeding_price(), litter * NEWBORN_FOOD / 2),
                                         std::max(second.breeding_price(), litter * NEWBORN_FOOD / 2)};
    const std::array<double, 2> gifts = {std::min(costs[0], std::max(0.0, 100 - first.hunger)) * first.stomach,
                                         std::min(costs[1], std::max(0.0, 100 - second.hunger)) * second.stomach};
    const double given = py_sum(gifts);
    const int generation = std::max(first.generation, second.generation) + 1;
    Bitzkey* couple[] = {&first, &second};
    sync(couple);  // their brains as they now are, to inherit from
    for (int young = 0; young < litter; ++young) {
        // The child's mind starts at the average of its parents' current minds, mutated, and its
        // dot is written from that mind, so experience is inherited and shows. Its brain, a mix of
        // its parents', is as deep as its own inborn intellect makes it.
        const Mind mind = inherit_mind(first.mind, second.mind, rng(), mind_mutation_);
        Dna dna = evolved(first.dna, cross(first.dna, second.dna, rng(), mind, MIND_MUTATION_CHANCE, body_mutation_, has_sea()));
        if (first.species == Species::Predator || second.species == Species::Predator) {
            dna = predator_dna(dna);  // a predator's young are predators, whatever crossing over or a mutation made
        }
        const auto [depth, width] = brain_shape(dna);
        auto brain = std::make_shared<Brain>();  // made in conceive(), with the turn's other young
        const bool born_hunter = static_cast<Species>(decode_body(dna)[SpeciesTrait]) == Species::Predator && first.species != Species::Predator;
        (acting_ ? acting_->conceptions : conceptions_).push_back({brain, first.brain, second.brain, rng().getrandbits(64), depth, width, born_hunter});
        first.womb.push_back({dna, mind, std::move(brain), given / litter, generation, second.identifier});
    }
    const int carried = gestation(first.trait(Size));  // a grazer's the shorter, by GRAZER_GESTATION
    const double brain_carry = 1 + BRAIN_GESTATION * first.inborn[Intellect] / TRAIT_MAX;  // a bigger brain is carried longer
    first.due_turn = turn_ + std::max(1, static_cast<int>(brain_carry * (first.species == Species::Grazer ? carried * GRAZER_GESTATION : carried) + 0.5));
    const std::array<Bitzkey*, 2> pair = {&first, &second};
    for (int index = 0; index < 2; ++index) {
        Bitzkey& parent = *pair[index];
        parent.hunger += costs[index];
        const double rest = parent.species == Species::Predator ? PREDATOR_BREED_COOLDOWN : BREED_COOLDOWN;
        parent.cooldown = static_cast<int>(py_round((60 - 45 * parent.physique(Fertility)) * rest *
                                                    (parent.terrain == Terrain::Amphibious ? AMPHIBIOUS_COOLDOWN : 1.0)));
        parent.children += litter;
        parent.stamina = std::max(0.0, parent.stamina - fatigue(parent, BREED_FATIGUE));
        parent.reward += mating_joy(parent, BREED_JOY * (pair[1 - index]->leader ? 1 + LEADER_ALLURE * pair[1 - index]->rank_factor() : 1.0));
        if (!parent.alive()) {
            die(parent, "bred to death");
        } else {
            experience(parent, parent.hunger >= 75 ? BredIntoHunger : Bred);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Space

void Simulation::Around::iterator::settle() {
    const std::vector<Offset>& offsets = nearby_offsets(around_->radius_);
    while (offset_ < offsets.size()) {
        if (!list_) {
            list_ = around_->simulation_.cell_if(around_->cell_.x + offsets[offset_].dx, around_->cell_.y + offsets[offset_].dy);
            inner_ = 0;
            if (list_ && around_->sighted_ && !list_->empty() && !around_->simulation_.line_clear(around_->cell_, offsets[offset_].dx, offsets[offset_].dy)) list_ = nullptr;
            if (!list_) {
                ++offset_;
                continue;
            }
        }
        for (; inner_ < list_->size(); ++inner_) {
            const Bitzkey* other = (*list_)[inner_];
            if (other != around_->except_ && other->alive()) return;
        }
        list_ = nullptr;
        ++offset_;
    }
    inner_ = 0;
}

Simulation::Around::iterator Simulation::Around::begin() const {
    iterator first(*this, 0);
    first.settle();
    return first;
}

Simulation::Around::iterator Simulation::Around::end() const { return iterator(*this, nearby_offsets(radius_).size()); }

std::vector<Bitzkey*> Simulation::nearby_cell(Cell cell, int radius, const Bitzkey* except) const {
    std::vector<Bitzkey*> found;
    for (const Offset& offset : nearby_offsets(radius)) {
        const auto* list = cell_if(cell.x + offset.dx, cell.y + offset.dy);
        if (!list) continue;
        for (Bitzkey* other : *list) {
            if (other != except && other->alive()) found.push_back(other);
        }
    }
    return found;
}

Bitzkey* Simulation::find_agent(int identifier) const {
    // Among those indexed, by their identifiers alone; then among those born since, by their own.
    const std::size_t indexed = identifiers_.size() <= agents_.size() ? identifiers_.size() : 0;
    const auto among = std::lower_bound(identifiers_.begin(), identifiers_.begin() + static_cast<std::ptrdiff_t>(indexed), identifier);
    if (among != identifiers_.begin() + static_cast<std::ptrdiff_t>(indexed) && *among == identifier) {
        Bitzkey* agent = agents_[static_cast<std::size_t>(among - identifiers_.begin())].get();
        if (agent && agent->identifier == identifier) return agent;
    }
    const auto found = std::lower_bound(agents_.begin() + static_cast<std::ptrdiff_t>(indexed), agents_.end(), identifier,
                                        [](const std::unique_ptr<Bitzkey>& agent, int wanted) { return agent->identifier < wanted; });
    return found != agents_.end() && (*found)->identifier == identifier ? found->get() : nullptr;
}

std::vector<Bitzkey*> Simulation::nearby(const Bitzkey& agent, int radius) const {
    return nearby_cell({agent.x, agent.y}, radius, &agent);
}

double Simulation::room() const {
    if (!population_cap_) return std::numeric_limits<double>::infinity();
    return static_cast<double>(*population_cap_ - population_);
}

int Simulation::crowding(const Bitzkey& agent, const Bitzkey& partner, bool own_kind) const {
    if (acting_ && own_kind) {  // as far as it sees is further than its tile: as counted when acting began, less its partner
        const bool counted = &partner != &agent && partner.species != Species::Plant && same_kind(agent, partner) &&
                             distance(partner.was_x, partner.was_y, agent.was_x, agent.was_y) <= agent.sight;
        return agent.crowd_seen - (counted ? 1 : 0);
    }
    int count = 0;
    for (const Bitzkey* other : around(agent, agent.sight)) {  // within its sight
        count += other->species != Species::Plant && other != &partner && (!own_kind || same_kind(agent, *other));
    }
    return count;
}

void Simulation::conceive() {
    std::for_each(std::execution::par, conceptions_.begin(), conceptions_.end(), [](const Conception& young) {
        Brain& brain = *young.into;
        brain = Brain::inherit(*young.first, *young.second, young.seed, young.depth, young.width);
        if (young.born_hunter) {
            // Born a predator of other parents: what they learnt of eating and uprooting it brings to
            // hunting and feasting.
            for (const auto& [learnt, now] : {std::pair{Eat, Hunt}, std::pair{Uproot, Feast}}) {
                brain.output_weights[static_cast<std::size_t>(now)] = brain.output_weights[static_cast<std::size_t>(learnt)];
                brain.output_biases[static_cast<std::size_t>(now)] = brain.output_biases[static_cast<std::size_t>(learnt)];
            }
        }
    });
    conceptions_.clear();
}

void Simulation::give_birth(Bitzkey& mother) {
    conceive();  // young conceived outside a turn's thinking, as in a test
    // In the squares nearest it with room for each, of land or sea as each may live in, its own first and several to a
    // square while there is room, as many as the population cap allows; the rest are lost.
    int born = 0;
    for (Bitzkey::Young& young : mother.womb) {
        if (born >= room()) break;
        const int space = 1 + decode_body(young.dna)[Size];
        const Terrain terrain = decode_terrain(young.dna);
        std::optional<Cell> found;
        for (const Cell& cell : squares_near(mother)) {
            if (suits(terrain, cell) && room_in(cell) >= space) {
                found = cell;
                break;
            }
        }
        if (!found) continue;  // no room left near it
        Bitzkey& child = add_agent(young.dna, found->x, found->y, std::move(young.brain));
        child.mother = mother.identifier;
        child.father = young.father;
        child.mind = young.mind;
        inherit_words(child, mother);  // a share of each parent's words (see LEXICON_INHERIT)
        if (WISH_WORDS > 0) {  // and its mother's wish-words, half as sure (see WISH_WORDS)
            child.wish_word = mother.wish_word;
            for (std::size_t wish = 0; wish < child.wish_sure.size(); ++wish) child.wish_sure[wish] = mother.wish_sure[wish] / 2;
        }
        if (const Bitzkey* father = find_agent(young.father)) inherit_words(child, *father);
        inherit_relief(child, mother, find_agent(young.father));  // and what eased its parents' needs (see RELIEF_INHERIT)
        inherit_values(child, mother, find_agent(young.father));  // and its parents' values, and some of what its mother was taught
        name_at_birth(child, mother);  // and its mother names it (see NAMES_SIZE)
        if (CUES) {  // its mother's cry, or now and then another
            child.cry = mother.own_cry();
            if (whim(child.identifier ^ 0xC27, turn_) < CRY_DRIFT) child.cry = FirstCall + std::min(CALL_COUNT - 1, static_cast<int>(whim(~child.identifier ^ 0xC27, turn_) * CALL_COUNT));
        }
        child.hunger = std::max(0.0, 100 - young.energy / child.stomach);
        child.generation = young.generation;
        population_ += 1;
        born += 1;
    }
    mother.womb.clear();
    mother.due_turn.reset();
}

std::vector<Cell> Simulation::squares_near(const Bitzkey& agent) const {
    std::vector<Cell> cells{Cell{agent.x, agent.y}};
    for (const Offset& offset : birth_offsets(BIRTH_REACH)) {
        if (agent.y + offset.dy < 0 || agent.y + offset.dy >= height_) continue;  // beyond the top or bottom of the map
        cells.push_back(Cell{py_mod(agent.x + offset.dx, width_), agent.y + offset.dy});
    }
    return cells;
}

std::vector<Cell> Simulation::free_cells_near(const Bitzkey& agent) const {
    std::vector<Cell> cells;
    for (const Cell& cell : squares_near(agent)) {
        if (can_enter(agent, cell) && room_in(cell) > 0) cells.push_back(cell);
    }
    return cells;
}

int Simulation::room_in(Cell cell, const Bitzkey* leaving) const {
    int used = 0;
    for (const Bitzkey* other : cells_[static_cast<std::size_t>(cell.y) * width_ + cell.x]) {
        if (other->alive() && other != leaving) used += other->space();
    }
    if (!in_bounds(cell.x, cell.y)) return CELL_SPACE - used;
    return CELL_SPACE * (shelter_at(cell.x, cell.y) ? 2 : 1) - site_at(cell.x, cell.y) - used;
}

std::optional<Cell> Simulation::spot_near(Cell cell, int space, Terrain terrain) const {
    const int x = py_mod(cell.x, width_), y = within(cell.y);
    if (suits(terrain, Cell{x, y}) && room_in(Cell{x, y}) >= space) return Cell{x, y};
    for (const Offset& offset : birth_offsets(BIRTH_REACH)) {
        if (y + offset.dy < 0 || y + offset.dy >= height_) continue;
        const Cell near{py_mod(x + offset.dx, width_), y + offset.dy};
        if (suits(terrain, near) && room_in(near) >= space) return near;
    }
    return std::nullopt;
}

bool Simulation::step(Bitzkey& agent, int x, int y) {
    if ((x != agent.x || y != agent.y) && (!can_enter(agent, Cell{x, y}) || room_in(Cell{x, y}, &agent) < agent.space())) {
        return false;  // full, or sea (or land) it can't go into: it stops short
    }
    move(agent, x, y);
    return true;
}

Simulation::Side Simulation::tie_side(const Bitzkey& agent) const {
    const int turns = agent.identifier + turn_;
    return {turns & 1 ? -1 : 1, turns & 2 ? -1 : 1};
}

std::optional<Cell> Simulation::nearest_grass(const Bitzkey& agent, int sight) const {
    const double worst = agent.climate_steps(in_bounds(agent.x, agent.y) ? temperature(agent.y) : Medium);
    const Side side = tie_side(agent);
    for (const Offset& offset : SIGHT_WITHIN[static_cast<std::size_t>(sight)]) {
        const int x = agent.x + side.x * offset.dx, y = agent.y + side.y * offset.dy;
        if (grass_at(x, y) > 0 && can_enter(agent, Cell{x, y}) && agent.climate_steps(temperature(y)) <= worst && in_view(agent, x, y)) return Cell{x, y};
    }
    return std::nullopt;
}

std::optional<Cell> Simulation::nearest_pile(const Bitzkey& agent, int sight, PileKind kind) const {
    const Side side = tie_side(agent);
    for (const Offset& offset : SEEN_WITHIN[static_cast<std::size_t>(sight)]) {
        const int x = agent.x + side.x * offset.dx, y = agent.y + side.y * offset.dy;
        if (pile_at(x, y, kind) > 0 && can_enter(agent, Cell{x, y}) && in_view(agent, x, y)) return Cell{x, y};
    }
    return std::nullopt;
}

bool Simulation::line_clear(Cell from, int dx, int dy) const {
    // Bresenham's line from one to the other, the squares at its ends aside.
    const int ax = std::abs(dx), ay = std::abs(dy), sx = dx > 0 ? 1 : -1, sy = dy > 0 ? 1 : -1;
    if (std::max(ax, ay) <= 1 || relief_.empty()) return true;
    int x = 0, y = 0, error = ax - ay;
    for (;;) {
        const int doubled = 2 * error;
        if (doubled > -ay) {
            error -= ay;
            x += sx;
        }
        if (doubled < ax) {
            error += ax;
            y += sy;
        }
        if (x == dx && y == dy) return true;
        const int row = from.y + y;
        if (row < 0 || row >= height_) return true;
        if (relief_[static_cast<std::size_t>(row) * width_ + py_mod(from.x + x, width_)]) return false;
    }
}

bool Simulation::in_view(const Bitzkey& agent, int x, int y) const {
    if (!sight_blocks(agent)) return true;
    int dx = x - agent.x;
    if (dx > width_ / 2) dx -= width_;
    else if (dx < -(width_ / 2)) dx += width_;
    return line_clear({agent.x, agent.y}, dx, y - agent.y);
}

void Simulation::grow_relief() {
    if (relief_grown_) return;
    relief_grown_ = true;
    const std::size_t area = static_cast<std::size_t>(width_) * height_;
    relief_.assign(area, 0);
    relief_squares_ = 0;
    // An LCG of the map's size, as the stones' (and Python's the same), so that the world's own draws are untouched.
    std::uint64_t state = static_cast<std::uint64_t>(width_) * 2000029u + static_cast<std::uint64_t>(height_) * 7u + 1u;
    const auto draw = [&](int below) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<int>((state >> 33) % static_cast<std::uint64_t>(std::max(1, below)));
    };
    std::size_t land = 0;
    for (int y = 0; y < height_; ++y) {
        for (int x = 0; x < width_; ++x) land += !sea(x, y);
    }
    const auto target = [&](double percent) { return static_cast<std::size_t>(static_cast<double>(land) * std::clamp(percent, 0.0, 100.0) / 100); };
    constexpr int DX[8] = {1, 1, 0, -1, -1, -1, 0, 1}, DY[8] = {0, 1, 1, 1, 0, -1, -1, -1};
    std::size_t ridges = 0, thickets = 0;
    std::vector<std::size_t> ridge_squares;
    const std::size_t ridges_wanted = target(TERRAIN_RIDGES), thickets_wanted = target(TERRAIN_THICKETS);
    for (int tries = 0; ridges < ridges_wanted && tries < 100000; ++tries) {  // each a wandering line of hills
        int x = draw(width_), y = draw(height_), heading = draw(8);
        const int length = 12 + draw(30);
        for (int step = 0; step < length && ridges < ridges_wanted; ++step) {
            if (y < 0 || y >= height_ || sea(x, y)) break;
            const std::size_t square = static_cast<std::size_t>(y) * width_ + x;
            if (!relief_[square]) {
                relief_[square] = 1;
                ++ridges;
                ridge_squares.push_back(square);
            }
            if (draw(4) == 0) heading = (heading + (draw(2) ? 1 : 7)) % 8;
            x = py_mod(x + DX[heading], width_);
            y += DY[heading];
        }
    }
    for (int tries = 0; thickets < thickets_wanted && tries < 100000; ++tries) {  // each a ragged patch
        const int cx = draw(width_), cy = draw(height_), radius = 2 + draw(3);
        if (sea(cx, cy)) continue;
        for (int dy = -radius; dy <= radius; ++dy) {
            for (int dx = -radius; dx <= radius; ++dx) {
                const int x = py_mod(cx + dx, width_), y = cy + dy;
                if (dx * dx + dy * dy > radius * radius - draw(radius + 1) || y < 0 || y >= height_ || sea(x, y)) continue;
                std::uint8_t& square = relief_[static_cast<std::size_t>(y) * width_ + x];
                if (square) continue;
                square = 2;
                ++thickets;
            }
        }
    }
    relief_squares_ = static_cast<int>(ridges + thickets);
    for (const std::size_t square : ridge_squares) {  // caves, shelters in all ways
        if (draw(10000) < static_cast<int>(std::clamp(RIDGE_CAVES, 0.0, 100.0) * 100)) shelters_[square] = 1;
    }
}

void Simulation::set_relief(int x, int y, int kind) {
    if (!in_bounds(x, y)) return;
    if (relief_.empty()) relief_.assign(static_cast<std::size_t>(width_) * height_, 0);
    relief_grown_ = true;
    std::uint8_t& square = relief_[static_cast<std::size_t>(y) * width_ + x];
    relief_squares_ += (kind != 0) - (square != 0);
    square = static_cast<std::uint8_t>(std::clamp(kind, 0, 2));
}


int Simulation::cache_at(int x, int y, PileKind kind) const {
    if (!in_bounds(x, y)) return 0;
    const std::shared_lock lock(*caches_writing_);
    const auto found = caches_.find(y * width_ + x);
    if (found == caches_.end()) return 0;
    return kind == MeatPile ? found->second.meat : kind == FruitPile ? found->second.fruit : 0;
}

void Simulation::cache_food(Bitzkey& agent) {
    // Its raw food buried where it stands, hidden; it and any whose gaze was on it know the place (see CACHE_SPOIL).
    if (agent.carried_meat + agent.carried_fruit <= 0) {
        agent.last_action = "had nothing to bury";
        return;
    }
    const std::unique_lock lock(*caches_writing_);  // held while its store is changed (see caches_writing_)
    HiddenStore& cache = caches_[agent.y * width_ + agent.x];
    const bool fresh = cache.maker < 0;
    cache.meat += agent.carried_meat, cache.fruit += agent.carried_fruit;
    const PileKind kind = cache.meat >= cache.fruit ? MeatPile : FruitPile;
    agent.carried_meat = agent.carried_fruit = 0;
    cache.turn = turn_;
    if (fresh) cache.maker = agent.identifier, cache.species = static_cast<int>(agent.species), cache.intellect = inborn_intellect(agent);
    const auto know = [&](Bitzkey& knower) {
        if (knower.told_from >= 0 && knower.identifier != agent.identifier) return;  // following another told place
        knower.told_kind = kind, knower.told_x = agent.x, knower.told_y = agent.y;
        knower.told_until = turn_ + std::max(STASH_MEMORY, 1);
    };
    know(agent);
    bool watched = false;
    if (GAZE_SENSE > 0 && GAZE_RANGE > 0) {
        for (const Bitzkey* seen : around(agent, GAZE_RANGE)) {
            Bitzkey* other = find_agent(seen->identifier);
            if (other == &agent || !other->alive() || other->species == Species::Plant || !looks_at(*other, agent)) continue;
            watched = true;
            if (std::find(cache.watchers.begin(), cache.watchers.end(), other->identifier) == cache.watchers.end()) cache.watchers.push_back(other->identifier);
            know(*other);
        }
    }
    cache.watched = cache.watched || watched;
    agent.cache_watched = watched;
    auto& tally = cache_tally_[static_cast<std::size_t>(agent.species)].by[static_cast<std::size_t>(inborn_intellect(agent))];
    ++tally.made, tally.made_watched += watched;
    if (agent.dug_watched_turn >= 0 && turn_ - agent.dug_watched_turn <= 20) ++tally.moved, agent.dug_watched_turn = -1;
    agent.last_action = watched ? "buried food, watched" : "buried food";
    note_first("cached_food", agent.species, agent.identifier);
}

void Simulation::dig_caches() {
    // One standing on a store, not its maker as it buries, finds it: a pile now, as any; one left too long is gone.
    const int lasts = static_cast<int>(PILE_LASTS * CORPSE_TURNS / std::max(CACHE_SPOIL, 1e-9));
    for (auto it = caches_.begin(); it != caches_.end();) {
        HiddenStore& cache = it->second;
        const int x = it->first % width_, y = it->first / width_;
        auto& tally = cache_tally_[static_cast<std::size_t>(cache.species)].by[static_cast<std::size_t>(cache.intellect)];
        const Bitzkey* finder = nullptr;
        for (const Bitzkey* other : Around(*this, {x, y}, 0, nullptr, false)) {
            if (!other->alive() || other->species == Species::Plant) continue;
            if (other->identifier == cache.maker && cache.turn == turn_) continue;
            finder = other;
            if (other->identifier == cache.maker) break;
        }
        if (finder) {
            add_to_pile(x, y, true, cache.meat);
            add_to_pile(x, y, false, cache.fruit);
            if (finder->identifier == cache.maker) {
                ++tally.dug_own, tally.dug_own_watched += cache.watched;
                if (cache.watched) {
                    if (Bitzkey* maker = find_agent(cache.maker)) maker->dug_watched_turn = turn_;
                }
            } else if (std::find(cache.watchers.begin(), cache.watchers.end(), finder->identifier) != cache.watchers.end()) ++tally.dug_watcher;
            else ++tally.dug_other, tally.dug_other_watched += cache.watched;
            it = caches_.erase(it);
        } else if (turn_ - cache.turn > lasts) {
            ++tally.spoiled;
            it = caches_.erase(it);
        } else ++it;
    }
}

void Simulation::startle_all() {
    // A sudden snap near an animal, at the rule's chance, from a way of its own (see STARTLE_RATE).
    if (STARTLE_RATE <= 0) return;
    for (auto& agent : agents_) {
        if (!agent->alive() || agent->species == Species::Plant) continue;
        if (own_draw(turn_, agent->identifier, 0x5A17) >= STARTLE_RATE) continue;
        const double angle = 6.283185307179586 * own_draw(turn_, agent->identifier, 0xA11CE);
        agent->startle_turn = turn_, agent->startle_east = std::cos(angle), agent->startle_south = std::sin(angle);
    }
}

std::optional<Cell> Simulation::told_pile(const Bitzkey& agent, PileKind kind) const {
    if ((TOLD_MEMORY <= 0 && STASH_MEMORY <= 0) || agent.told_kind != kind || agent.told_until < turn_ || pile_at(agent.told_x, agent.told_y, kind) + cache_at(agent.told_x, agent.told_y, kind) <= 0) return std::nullopt;
    return Cell{agent.told_x, agent.told_y};
}

void Simulation::tell_place(Bitzkey& hearer, const Bitzkey& pointer, int thing) {
    static constexpr std::array<std::pair<int, PileKind>, 5> TOLD = {{{SenseMeatPileCloseness, MeatPile}, {SenseFruitPileCloseness, FruitPile},
        {SenseStonePileCloseness, StonePile}, {SenseBonePileCloseness, BonePile}, {SenseWoodPileCloseness, WoodPile}}};
    const int sense = OUTSIDE_SENSES[static_cast<std::size_t>(thing)];
    for (const auto& [told_sense, kind] : TOLD) {
        if (told_sense != sense) continue;
        const std::optional<Cell> pile = nearest_pile(pointer, sight_now(pointer), kind);  // the one it sees
        if (!pile) return;
        hearer.told_kind = kind;
        hearer.told_x = pile->x;
        hearer.told_y = pile->y;
        hearer.told_until = turn_ + TOLD_MEMORY;
        const std::lock_guard<std::mutex> hold(*windfall_writing_);  // animals sense side by side
        const bool again = hearer.told_from >= 0 && hearer.told_x == pile->x && hearer.told_y == pile->y;
        if (hearer.told_from >= 0 && !again) end_told(hearer, &FollowTally::replaced);
        ++windfall_tally_.told;
        bool windfall = false;
        for (const Windfall& fall : windfalls_) windfall = windfall || (fall.x == pile->x && fall.y == pile->y);
        windfall_tally_.told_of_windfalls += windfall;
        if (!again) {  // told the same place again, it is still the same following
            hearer.told_from = hearer.told_closest = distance(hearer.x, hearer.y, pile->x, pile->y);
            hearer.told_windfall = windfall;
        }
        return;
    }
}

void Simulation::end_told(Bitzkey& hearer, long long FollowTally::*why) {
    FollowTally& tally = follow_tally_;
    ++tally.ended;
    ++(tally.*why);
    tally.from_steps += hearer.told_from;
    tally.closest_steps += hearer.told_closest;
    const bool nearer = hearer.told_closest < hearer.told_from;
    tally.came_nearer += nearer;
    if (hearer.told_windfall) {
        ++tally.windfall_ended;
        tally.windfall_arrived += why == &FollowTally::arrived;
        tally.windfall_came_nearer += nearer;
    }
    hearer.told_from = -1;
}

bool Simulation::own_to_do(int wish) {
    return wish == WishFlee || wish == WishRest || wish == WishEat || wish == WishTrade || wish == WishFight || wish == WishBuild ||
           wish == WishAttackThat || wish == WishDefend;
}

void Simulation::settle_promises() {
    if (PROMISE_TURNS <= 0) return;
    // Each word given: kept as it does that wish, broken once PROMISE_TURNS pass without it.
    for (const auto& held : agents_) {
        Bitzkey& speaker = *held;
        if (speaker.promise_wish < 0 || speaker.promise_state != 0 || !speaker.alive()) continue;
        if ((deeds_of(speaker, speaker) >> speaker.promise_wish) & 1U) speaker.promise_state = 1;
        else if (turn_ - speaker.promise_turn >= PROMISE_TURNS) speaker.promise_state = 2;
        else continue;
        const bool kept = speaker.promise_state == 1;
        speaker.word_kept += WORD_KEPT_RATE * ((kept ? 1.0 : 0.0) - speaker.word_kept);
        PromiseTally& tally = promise_tally_[static_cast<std::size_t>(speaker.species)];
        ++(kept ? tally.kept : tally.broken);
    }
    // And each who held a word judges it, once settled, if it sees the speaker; a word it no longer holds is let go.
    for (const auto& held : agents_) {
        Bitzkey& hearer = *held;
        if (hearer.heard_promise_from < 0) continue;
        const Bitzkey* speaker = hearer.alive() ? find_agent(hearer.heard_promise_from) : nullptr;
        if (!speaker || !speaker->alive() || speaker->promise_turn != hearer.heard_promise_turn) {
            hearer.heard_promise_from = -1;
            continue;
        }
        if (speaker->promise_state == 0) continue;
        if (distance(hearer.x, hearer.y, speaker->x, speaker->y) <= hearer.sight) {
            judge_speaker(hearer, speaker->identifier, speaker->promise_state == 1);
            ++promise_tally_[static_cast<std::size_t>(speaker->species)].judged;
        }
        hearer.heard_promise_from = -1;
    }
}

void Simulation::settle_told() {
    if (TOLD_MEMORY <= 0) return;
    for (const auto& agent : agents_) {
        Bitzkey& hearer = *agent;
        if (hearer.told_from < 0) continue;
        if (hearer.died_turn) {
            end_told(hearer, &FollowTally::died);
            continue;
        }
        const int steps = distance(hearer.x, hearer.y, hearer.told_x, hearer.told_y);
        hearer.told_closest = std::min(hearer.told_closest, steps);
        if (steps <= 1) end_told(hearer, &FollowTally::arrived);
        else if (pile_at(hearer.told_x, hearer.told_y, static_cast<PileKind>(hearer.told_kind)) + cache_at(hearer.told_x, hearer.told_y, static_cast<PileKind>(hearer.told_kind)) <= 0) end_told(hearer, &FollowTally::gone_first);
        else if (hearer.told_until < turn_) end_told(hearer, &FollowTally::lapsed);
    }
}

void Simulation::drop_windfall() {
    if (WINDFALL_DAYS <= 0 || DAY_LENGTH <= 0 || width_ <= 0 || height_ <= 0) return;
    // A draw of its own, from the turn, so that the world's own draws are untouched.
    std::uint64_t state = static_cast<std::uint64_t>(turn_) * 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(width_) * 1000003u + height_);
    const auto next = [&]() {
        state += 0x9E3779B97F4A7C15ull;
        std::uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    if (static_cast<double>(next() >> 11) / 9007199254740992.0 >= 1.0 / (WINDFALL_DAYS * DAY_LENGTH)) return;
    const bool fruit = next() % 2 == 0;
    // Only deep in a thicket: a thicket square with the most of its eight neighbours ridge or thicket, so that it is
    // seen only from beside it or from a ridge; of 64 such squares drawn, the one fewest animals see.
    std::vector<Cell> deep;
    int most = 0;
    for (int y = 0; y < height_; ++y) {
        for (int x = 0; x < width_; ++x) {
            if (sea(x, y) || !thicket_at(x, y)) continue;
            int around_it = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) around_it += (dx || dy) && relief_at(py_mod(x + dx, width_), y + dy) != 0;
            }
            if (around_it < most) continue;
            if (around_it > most) deep.clear();
            most = around_it;
            deep.push_back({x, y});
        }
    }
    if (deep.empty()) return;  // no thicket, no windfall
    std::optional<Cell> best;
    int best_seen = 0;
    for (int tries = 0; tries < 64; ++tries) {
        const Cell cell = deep[static_cast<std::size_t>(next() % deep.size())];
        int seen = 0;
        for (const Bitzkey* other : nearby_cell(cell, MAX_SIGHT, nullptr)) {
            if (other->species == Species::Plant) continue;
            seen += distance(other->x, other->y, cell.x, cell.y) <= sight_now(*other) && in_view(*other, cell.x, cell.y);
        }
        if (!best || seen < best_seen) {
            best = cell;
            best_seen = seen;
        }
        if (seen == 0) break;
    }
    if (!best) return;
    const PileKind kind = fruit ? FruitPile : MeatPile;
    add_to_pile(best->x, best->y, kind, std::max(1, fruit ? WINDFALL_FRUIT : WINDFALL_MEAT));
    any_piles_ = true;
    windfalls_.push_back({best->x, best->y, kind, turn_, {}, 0});
    ++windfall_tally_.made;
}

void Simulation::settle_windfalls() {
    for (std::size_t index = 0; index < windfalls_.size();) {
        const Windfall& fall = windfalls_[index];
        if (pile_at(fall.x, fall.y, static_cast<PileKind>(fall.kind)) > 0) {
            ++index;
            continue;
        }
        ++windfall_tally_.gone;
        windfall_tally_.found += !fall.eaters.empty();
        windfall_tally_.eaters += static_cast<long long>(fall.eaters.size());
        windfall_tally_.told_eaters += fall.told_eaters;
        windfalls_.erase(windfalls_.begin() + static_cast<std::ptrdiff_t>(index));
    }
}

// ---------------------------------------------------------------------------------------------
// Disasters (see DROUGHT_YEARS)


double Simulation::drought_share() const {
    if (!in_drought()) return 0.0;
    for (auto it = disasters_.rbegin(); it != disasters_.rend(); ++it) {
        if (it->kind == "drought") return it->share;
    }
    return 0.0;
}

std::uint64_t Simulation::disaster_draw(std::uint64_t salt) const {
    return static_cast<std::uint64_t>(turn_) * 0xD1B54A32D192ED03ull ^ (static_cast<std::uint64_t>(width_) * 1000003u + static_cast<std::uint64_t>(height_)) ^
           (salt + 0x51EDull * disasters_.size()) * 0x9E3779B97F4A7C15ull;
}

void Simulation::lose_in(int x, int y, std::string_view cause, Disaster& disaster) {
    if (!in_bounds(x, y)) return;
    const std::vector<Bitzkey*> here = cell_at(x, y);  // a copy: deaths may change the square's list
    for (Bitzkey* agent : here) {
        if (agent->alive()) {
            die(*agent, cause);
            (agent->species == Species::Plant ? disaster.plants : disaster.lost) += 1;
        }
        agent->meat = 0.0;  // the body is gone with the rest
        agent->portions = 0;
    }
    const std::size_t cell = static_cast<std::size_t>(y) * width_ + x;
    grass_[cell] = 0;
    for (auto& pile : piles_) pile[cell] = 0;
    if (!arable_.empty()) arable_[cell] = 0;
    if (!fertilized_.empty()) fertilized_[cell] = 0;
    if (!roads_.empty()) roads_[cell] = 0;
    if (!shelters_.empty()) shelters_[cell] = 0;
    if (!sites_.empty()) sites_[cell] = 0;
    const std::unique_lock lock(*caches_writing_);
    caches_.erase(static_cast<int>(cell));
}

const Simulation::Disaster& Simulation::start_drought(std::optional<double> share, bool chance) {
    DisasterStream draw{disaster_draw(1)};
    Disaster drought{"drought", turn_, chance, checked_share(share, draw, "drought")};
    std::vector<Bitzkey*> plants;  // those on dry land: plants by the sea or a river are spared
    for (Bitzkey* agent : living()) {
        if (agent->species == Species::Plant && !near_water(agent->x, agent->y)) plants.push_back(agent);
    }
    const int month = std::max(1, YEAR_LENGTH / 12);
    const auto doomed = static_cast<std::size_t>(py_round(static_cast<double>(plants.size()) * drought.share));
    for (std::size_t index = 0; index < doomed && index < plants.size(); ++index) {  // a partial shuffle: the first `doomed`
        std::swap(plants[index], plants[index + static_cast<std::size_t>(draw.below(static_cast<int>(plants.size() - index)))]);
        doomed_.push_back({plants[index]->identifier, turn_ + 1 + draw.below(month)});
    }
    std::sort(doomed_.begin(), doomed_.end(), [](const auto& a, const auto& b) { return std::pair{a.second, a.first} > std::pair{b.second, b.first}; });
    drought_ends_ = turn_ + month;
    disasters_.push_back(std::move(drought));
    return disasters_.back();
}

const Simulation::Disaster& Simulation::open_crevasse(std::optional<int> x, std::optional<int> y, std::optional<int> length, bool chance) {
    DisasterStream draw{disaster_draw(2)};
    if (y && (*y < 0 || *y >= height_)) throw std::invalid_argument("crevasse: y must be on the map");
    if (length && *length < 1) throw std::invalid_argument("crevasse: length must be at least 1");
    int rows = std::clamp(length ? *length : static_cast<int>(py_round(height_ * (0.25 + 0.75 * draw.unit()))), 1, height_);
    const int top = y ? *y : draw.below(height_ - rows + 1);
    rows = std::min(rows, height_ - top);
    int column = x ? py_mod(*x, width_) : -1;
    for (int tries = 0; column < 0 && tries < 400; ++tries) {  // a column with land in its rows, drawn
        const int cx = draw.below(width_), cy = top + draw.below(rows);
        if (!sea(cx, cy)) column = cx;
    }
    if (column < 0) throw std::invalid_argument("crevasse: no land found to open in");
    // The way down: each row a step straight on, or one aside, the squares between filled so that none slips through.
    std::vector<Cell> path;
    for (int row = top; row < top + rows; ++row) {
        const int roll = row == top ? 2 : draw.below(5), next = py_mod(column + (roll == 0 ? -1 : roll == 1 ? 1 : 0), width_);
        if (!sea(column, row)) path.push_back({column, row});
        if (next != column && !sea(next, row)) path.push_back({next, row});
        column = next;
    }
    if (path.empty()) throw std::invalid_argument("crevasse: its line lies all in the sea");
    Disaster crevasse{"crevasse", turn_, chance, 0.0, path.front().x, top, rows};
    if (rift_.empty()) rift_.assign(static_cast<std::size_t>(width_) * height_, 0);
    for (const Cell square : path) {
        int& opened = rift_[static_cast<std::size_t>(square.y) * width_ + square.x];
        if (opened == turn_ + 1) continue;
        if (!opened) ++rift_squares_;
        opened = turn_ + 1;
        ++crevasse.squares;
        lose_in(square.x, square.y, "fell into a crevasse", crevasse);
    }
    if (std::find(rift_turns_.begin(), rift_turns_.end(), turn_) == rift_turns_.end()) rift_turns_.push_back(turn_);
    ++river_version_;  // a river reopened as a crevasse is a river no more
    disasters_.push_back(std::move(crevasse));
    return disasters_.back();
}

const Simulation::Disaster& Simulation::tremor(std::optional<double> share, bool chance) {
    DisasterStream draw{disaster_draw(3)};
    Disaster quake{"tremor", turn_, chance, checked_share(share, draw, "tremor")};
    for (int y = 0; y < height_ && rift_squares_ > 0; ++y) {  // the land closes: all in it lost
        for (int x = 0; x < width_; ++x) {
            if (!rift_at(x, y)) continue;
            lose_in(x, y, river_at(x, y) ? "drowned as a river closed" : "crushed as a crevasse closed", quake);
            rift_[static_cast<std::size_t>(y) * width_ + x] = 0;
            ++quake.closed;
        }
    }
    rift_squares_ = 0;
    rift_turns_.clear();
    ++river_version_;
    std::vector<Bitzkey*> plants;
    for (Bitzkey* agent : living()) {
        if (agent->species == Species::Plant) plants.push_back(agent);
    }
    const auto falling = static_cast<std::size_t>(py_round(static_cast<double>(plants.size()) * quake.share));
    for (std::size_t index = 0; index < falling && index < plants.size(); ++index) {
        std::swap(plants[index], plants[index + static_cast<std::size_t>(draw.below(static_cast<int>(plants.size() - index)))]);
        toppling_.push_back({plants[index]->identifier, turn_ + 1 + draw.below(std::max(1, DAY_LENGTH))});
    }
    std::sort(toppling_.begin(), toppling_.end(), [](const auto& a, const auto& b) { return std::pair{a.second, a.first} > std::pair{b.second, b.first}; });
    disasters_.push_back(std::move(quake));
    return disasters_.back();
}

void Simulation::disasters_turn() {
    // By chance, each about once in its years, drawn apart from the world's draws.
    if (YEAR_LENGTH > 0) {
        const std::array<double, 3> years{DROUGHT_YEARS, CREVASSE_YEARS, TREMOR_YEARS};
        for (std::size_t kind = 0; kind < years.size(); ++kind) {
            if (years[kind] <= 0) continue;
            DisasterStream roll{disaster_draw(100 + kind)};
            if (roll.unit() >= 1.0 / (years[kind] * YEAR_LENGTH)) continue;
            try {
                if (kind == 0) start_drought(std::nullopt, true);
                else if (kind == 1) open_crevasse(std::nullopt, std::nullopt, std::nullopt, true);
                else tremor(std::nullopt, true);
            } catch (const std::invalid_argument&) {  // no land to split: none comes
            }
        }
    }
    // A drought's doomed plants wither, and a tremor's trees fall, each at its turn.
    const auto latest = [this](const char* kind) -> Disaster* {
        for (auto it = disasters_.rbegin(); it != disasters_.rend(); ++it) {
            if (it->kind == kind) return &*it;
        }
        return nullptr;
    };
    while (!doomed_.empty() && doomed_.back().second <= turn_) {
        Bitzkey* plant = find_agent(doomed_.back().first);
        doomed_.pop_back();
        if (!plant || !plant->alive()) continue;
        die(*plant, "withered in a drought");
        if (Disaster* drought = latest("drought")) ++drought->plants;
    }
    while (!toppling_.empty() && toppling_.back().second <= turn_) {
        Bitzkey* plant = find_agent(toppling_.back().first);
        toppling_.pop_back();
        if (!plant || !plant->alive()) continue;
        const int fruit = fruit_left(*plant);
        plant->fruit = 0;
        die(*plant, "uprooted by a tremor");  // a dead plant is wood
        if (fruit > 0 && in_bounds(plant->x, plant->y)) add_to_pile(plant->x, plant->y, FruitPile, fruit);
        any_piles_ = true;
        if (Disaster* quake = latest("tremor")) ++quake->plants;
    }
    // A crevasse a year full is a river: the watered land is found again.
    for (const int opened : rift_turns_) {
        if (turn_ - opened == YEAR_LENGTH) ++river_version_;
    }
}

void Simulation::windfall_eaten(const Bitzkey& agent, int x, int y) {
    if (windfalls_.empty()) return;
    for (Windfall& fall : windfalls_) {
        if (fall.x != x || fall.y != y) continue;
        const std::lock_guard<std::mutex> hold(*windfall_writing_);
        if (std::find(fall.eaters.begin(), fall.eaters.end(), agent.identifier) == fall.eaters.end()) {
            fall.eaters.push_back(agent.identifier);
            fall.told_eaters += agent.told_until >= turn_ && agent.told_x == x && agent.told_y == y;
        }
        return;
    }
}

double Simulation::warmth(const Bitzkey& agent, int y) const {
    return std::max(-2.0, std::min(2.0, agent.climate.temperature - temperature(y))) / 2;
}

Bitzkey* Simulation::nearest_carrion(const Bitzkey& agent, int sight) const {
    if (carrion_count_ == 0) return nullptr;
    const Side side = tie_side(agent);
    for (const Offset& offset : SEEN_WITHIN[static_cast<std::size_t>(sight)]) {
        const int x = agent.x + side.x * offset.dx, y = agent.y + side.y * offset.dy;
        if (!in_bounds(x, y) || carrion_[static_cast<std::size_t>(y) * width_ + x].empty() || !in_view(agent, x, y)) continue;
        for (Bitzkey* corpse : carrion_[static_cast<std::size_t>(y) * width_ + x]) {
            if (corpse->meat > 0 && agent.can_be(corpse->wet)) return corpse;
        }
    }
    return nullptr;
}

Bitzkey* Simulation::nearest_kill(const Bitzkey& agent, int sight) const {
    if (kill_count_ == 0) return nullptr;
    const Side side = tie_side(agent);
    for (const Offset& offset : SEEN_WITHIN[static_cast<std::size_t>(sight)]) {
        const int x = agent.x + side.x * offset.dx, y = agent.y + side.y * offset.dy;
        if (!in_bounds(x, y) || kills_[static_cast<std::size_t>(y) * width_ + x].empty() || !in_view(agent, x, y)) continue;
        for (Bitzkey* corpse : kills_[static_cast<std::size_t>(y) * width_ + x]) {
            if (feeds_on(agent, *corpse) && agent.can_be(corpse->wet) && !spares(agent, *corpse)) return corpse;
        }
    }
    return nullptr;
}

Simulation::Seen Simulation::look_around(const Bitzkey& agent, int sight, int prey_sight) const {
    Seen seen;
    if (prey_sight < 0) prey_sight = sight;
    const bool hunts = agent.species == Species::Omnivore || agent.species == Species::Predator;
    const bool hunted = agent.species != Species::Plant;
    const bool browses = agent.species == Species::Grazer || agent.species == Species::Omnivore;
    const bool courts = BLIND_BREEDING <= 0 && agent.can_breed();
    const bool blocks = sight_blocks(agent);
    const Side side = tie_side(agent);
    for (const Offset& offset : SEEN_WITHIN[static_cast<std::size_t>(std::max(sight, prey_sight))]) {
        const bool far = std::abs(offset.dx) + std::abs(offset.dy) > sight;  // beyond its sight but for prey
        if ((seen.quarry || !hunts) && (far || ((seen.hunter || !hunted) && (seen.suitor || !courts) && (seen.flora || !browses)))) break;
        const auto* list = cell_if(agent.x + side.x * offset.dx, agent.y + side.y * offset.dy);
        if (!list || list->empty() || (blocks && !line_clear({agent.x, agent.y}, side.x * offset.dx, side.y * offset.dy))) continue;
        for (Bitzkey* other : *list) {
            if (other == &agent || !other->alive()) continue;
            if (!seen.quarry && preys_on(agent, *other)) {
                seen.quarry = other;
            } else if (far) {
                continue;
            } else if (!seen.hunter && preys_on(*other, agent)) {
                seen.hunter = other;
            } else if (browses && !seen.flora && other->species == Species::Plant && fruit_left(*other) > 0 && agent.can_be(other->wet)) {
                seen.flora = other;
            } else if (courts && !seen.suitor && other->can_breed() && compatible(agent, *other)) {
                seen.suitor = other;
            }
        }
    }
    return seen;
}

void Simulation::move(Bitzkey& agent, int x, int y) {
    // Each cell left behind on the way, the shorter way round east or west; a move goes straight or
    // diagonally, so every cell on the way is a whole one.
    int dx = x - agent.x;
    const int dy = y - agent.y;
    if (dx > width_ / 2) dx -= width_;
    else if (dx < -(width_ / 2)) dx += width_;
    const int cells = std::max(std::abs(dx), std::abs(dy));
    for (int step = 0; step < cells; ++step) {
        agent.trail.emplace_back(py_mod(agent.x + dx * step / cells, width_), agent.y + dy * step / cells);
    }
    if (RIDGE_CLIMB > 1 && relief_squares_ > 0) {  // each ridge square stepped onto, a climb (see RIDGE_CLIMB)
        for (int step = 1; step <= cells; ++step) {
            if (ridge_at(py_mod(agent.x + dx * step / cells, width_), agent.y + dy * step / cells)) agent.hunger += agent.burn * GO_EFFORT * (RIDGE_CLIMB - 1);
        }
    }
    if (in_bounds(agent.x, agent.y)) {
        auto& from = cell_at(agent.x, agent.y);
        const auto found = std::find(from.begin(), from.end(), &agent);
        if (found != from.end()) from.erase(found);
    }
    agent.x = x;
    agent.y = y;
    agent.wet = sea(x, y);
    if (in_bounds(x, y)) cell_at(x, y).push_back(&agent);
}

void Simulation::move_toward(Bitzkey& agent, int x, int y, int steps) {
    if (steps < 0) steps = agent.pace();
    int cells = 0;
    for (int taken = 0; taken < steps; ++taken) {
        bool moved;
        if (agent.x != x) {
            moved = step(agent, agent.x + (x > agent.x ? 1 : -1), agent.y);
        } else if (agent.y != y) {
            moved = step(agent, agent.x, agent.y + (y > agent.y ? 1 : -1));
        } else {
            break;
        }
        if (!moved) break;
        ++cells;
        taken += slowness(agent.x, agent.y) - 1;  // see THICKET_SLOW, RIVER_SLOW
    }
    effort(agent, cells);
}

void Simulation::move_away(Bitzkey& agent, Cell threat) {
    int cells = 0;
    for (int taken = 0, pace = agent.pace(); taken < pace; ++taken) {
        const Side side = tie_side(agent);  // straight in line with it, either way
        const int dx = agent.x == threat.x ? side.x : agent.x > threat.x ? 1 : -1;
        const int dy = agent.y == threat.y ? side.y : agent.y > threat.y ? 1 : -1;
        if (!step(agent, py_mod(agent.x + dx, width_), within(agent.y + dy))) break;
        ++cells;
        taken += slowness(agent.x, agent.y) - 1;  // see THICKET_SLOW, RIVER_SLOW
    }
    effort(agent, cells);
}

bool Simulation::compatible(const Bitzkey& first, const Bitzkey& second) {
    return first.species != Species::Plant && first.species == second.species && willing(first, second) &&
           willing(second, first);
}

bool Simulation::willing(const Bitzkey& agent, const Bitzkey& other) {
    const double tolerance = agent.feeling(Tolerance);
    const double accepted = agent.species == Species::Predator ? KIND_DIFFERENCE : MATE_RING_DIFFERENCE;  // a predator its kind
    return ring_difference(agent.dna, other.dna) <= accepted + (1 - accepted) * tolerance &&
           dot_difference(agent.dna, other.dna) <= MATE_DOT_DIFFERENCE + (1 - MATE_DOT_DIFFERENCE) * tolerance &&
           social_difference(agent.dna, other.dna) <= 1 - KINSHIP_SHUN * agent.feeling(Kinship) * (1 - tolerance);  // its kin
}

bool Simulation::same_kind(const Bitzkey& first, const Bitzkey& second) {
    return first.species == second.species &&
           (first.species != Species::Predator || ring_difference(first.dna, second.dna) <= KIND_DIFFERENCE);
}

double Simulation::cannibal_reluctance(const Bitzkey& animal) {
    return (animal.feeling(Empathy) + animal.feeling(Tolerance) + animal.feeling(Patience)) / 3;
}

double Simulation::rival_weight(const Bitzkey& hunter, const Bitzkey& other) {
    // Only its own species: predators for a predator, omnivores for an omnivore. Other species are prey.
    const bool hunts = hunter.species == Species::Predator || hunter.species == Species::Omnivore;
    return hunts && other.species == hunter.species ? 1.0 : 0.0;
}

void Simulation::witness(const Bitzkey& actor, double outcome) {
    if (!actor.has_last_senses) return;
    if (acting_) {
        acting_->witnessed.emplace_back(&actor, outcome);
        return;
    }
    witnessed_by(actor, outcome, witnesses_of(actor));
}

std::vector<std::pair<Bitzkey*, double>> Simulation::witnesses_of(const Bitzkey& actor) const {
    std::vector<std::pair<Bitzkey*, double>> seen;
    for (const Offset& offset : nearby_offsets(MAX_SIGHT)) {  // as nearby() would list them, in the same order
        const auto* list = cell_if(actor.x + offset.dx, actor.y + offset.dy);
        if (!list) continue;
        for (Bitzkey* observer : *list) {
            if (observer == &actor || !observer->alive() || !observer->brain || !society(*observer, actor) ||
                distance(observer->x, observer->y, actor.x, actor.y) > observer->sight) {
                continue;
            }
            seen.emplace_back(observer, observer->feeling(Empathy) * observer->intelligence() *
                                            (1 + TRUST_HEED * (2 * observer->feeling(Trust) - 1)) *  // the trusting take in more
                                            (1 + UNSURE_HEED * observer->unsure));  // and the unsure (see UNSURE_HEED)
        }
    }
    return seen;
}

void Simulation::witnessed_by(const Bitzkey& actor, double outcome, const std::vector<std::pair<Bitzkey*, double>>& seen) {
    for (const auto& [observer, heed] : seen) {
        const double heft = outcome <= -DEATH_PENALTY ? FATAL_LESSON : 1.0;  // a death seen teaches hard
        witnessed_.push_back({observer, actor.last_senses, actor.last_choice, outcome, LEARNING_RATE * heed * SOCIAL_LEARNING * heft * lesson_weight(actor.last_choice, outcome)});  // learnt at the end
        observer->reward += SOCIAL_MOOD * heed * outcome;
        if (outcome > 0) observer->seen_success = 1.0;
        else observer->seen_failure = 1.0;
    }
}

bool Simulation::society(const Bitzkey& observer, const Bitzkey& actor) const {
    return &observer != &actor && !solitary(observer.species) && observer.species == actor.species &&
           (observer.species != Species::Predator || same_kind(observer, actor)) && willing(observer, actor);
}

bool Simulation::herd_mate(const Bitzkey& agent, const Bitzkey& other) const {
    return &other != &agent && other.alive() && (!solitary(agent.species) || agent.infant()) && other.species == agent.species &&
           (agent.species != Species::Predator || same_kind(agent, other)) && willing(agent, other);
}

Simulation::HerdView Simulation::herd(const Bitzkey& agent) const {
    std::vector<const Bitzkey*> mates;
    for (const Bitzkey* other : around(agent, agent.sight)) {  // its herd: herd-mates within its sight
        if (herd_mate(agent, *other)) mates.push_back(other);
    }
    if (mates.empty()) return {};
    HerdView view{true, 0, std::nullopt};
    long long sum_x = 0, sum_y = 0;
    for (const Bitzkey* other : mates) {
        view.close += distance(other->x, other->y, agent.x, agent.y) <= 2;
        sum_x += other->x;
        sum_y += other->y;
    }
    const double count = static_cast<double>(mates.size());
    view.middle = Cell{static_cast<int>(py_round(static_cast<double>(sum_x) / count)),
                       static_cast<int>(py_round(static_cast<double>(sum_y) / count))};
    return view;
}

std::pair<double, double> Simulation::territory(const Bitzkey& hunter) const {
    const Territory& rule = TERRITORY[hunter.species == Species::Predator ? 0 : 1];
    const double fewest = rule.fewest, most = rule.most, strength = rule.strength;
    const double tolerated = fewest + (most - fewest) * hunter.feeling(Empathy);
    double rivals = 0.0, own = 0.0;
    for (const Bitzkey* other : around(hunter, hunter.sight)) {  // its territory: the cells within its sight
        // A predator's pack-mates count only PACK_RIVALRY each: its pack mentality overcomes rivalry.
        const double pack = hunter.species == Species::Predator && herd_mate(hunter, *other) ? PACK_RIVALRY : 1.0;
        rivals += std::max(rival_weight(hunter, *other), other != &hunter && is_foe(hunter, *other) ? 1.0 : 0.0) * pack;  // a foe, by nature a rival
        own += (other->species == hunter.species) * pack;
    }
    const auto crowded = [&](double count) {
        return strength * std::min(1.0, std::max(0.0, count - tolerated) / TERRITORY_RAMP);
    };
    return {crowded(rivals), crowded(own)};
}

bool Simulation::feeds_on(const Bitzkey& eater, const Bitzkey& other) {
    // A food source, when judging whether to breed: predators live on grazers and omnivores, and
    // omnivores on grazers. Other predators, of any kind, are rivals for that prey rather than a
    // supply of food, though they may be hunted.
    if (eater.species == Species::Predator) {
        return other.species == Species::Grazer || other.species == Species::Omnivore;
    }
    return eater.species == Species::Omnivore && other.species == Species::Grazer;
}

double Simulation::diet_share(const Bitzkey& eater, const Bitzkey& other) {
    // Fully a mouth on its food for its own species (every predator, whatever its kind), half for another
    // species eating some of the same food.
    if (other.species == Species::Plant || feeds_on(eater, other)) return 0.0;
    if (other.species == eater.species) return 1.0;
    const auto grazes = [](Species species) { return species == Species::Grazer || species == Species::Omnivore; };
    if (grazes(eater.species) && grazes(other.species)) return SHARED_DIET;  // both eat grass and plants
    if (eater.species == Species::Omnivore && other.species == Species::Predator) return SHARED_DIET;  // both hunt grazers
    return 0.0;
}

double Simulation::plant_yield(const Bitzkey& plant) const {
    return 1 - (1 - PLANT_CLIMATE_YIELD) * std::min(1.0, plant.climate_steps(in_bounds(plant.x, plant.y) ? temperature(plant.y) : Medium));
}

std::optional<Cell> Simulation::comfort_row(const Bitzkey& agent, int sight) const {
    for (int rows_away = 1; rows_away <= sight; ++rows_away) {
        for (const int y : {agent.y - rows_away, agent.y + rows_away}) {
            if (0 <= y && y < height_ && agent.climate_steps(temperature(y)) < 0.5) return Cell{agent.x, y};
        }
    }
    return std::nullopt;
}

double Simulation::food_needed(const Bitzkey& agent) {
    // The meals a mouth an animal needs about it to breed: 0, none.
    return agent.species == Species::Predator ? PREDATOR_FOOD_NEEDED : FOOD_NEEDED;
}

double Simulation::food_supply(const Bitzkey& agent) const {
    // The meals within FORAGE_RADIUS per mouth sharing them, itself included: grass and plants for
    // those that graze, as well as they digest them, and prey for hunters. Grass is judged by what
    // will grow back over GRASS_OUTLOOK turns where it grows now, and a share of what stands now, so a
    // crowd can't breed on a stock it is about to eat.
    if (acting_) return agent.food_seen;  // as it was when acting began
    double food = 0.0;
    if (agent.grazing != 0.0) {
        double cells = 0.0;
        int tufts = 0;
        for (const Offset& offset : nearby_offsets(FORAGE_RADIUS)) {
            if (!in_bounds(agent.x + offset.dx, agent.y + offset.dy) || !can_enter(agent, Cell{agent.x + offset.dx, agent.y + offset.dy})) continue;
            cells += growth_at(agent.x + offset.dx, agent.y + offset.dy);
            tufts += grass_at(agent.x + offset.dx, agent.y + offset.dy);
        }
        const double growing = grass_rows_.empty() ? 0.0 : width_ * grass_reach_.back();
        const double regrowth = growing ? cells * grass_regrowth_ / growing * GRASS_OUTLOOK : 0.0;
        food += agent.grazing * (STANDING_GRASS * tufts + regrowth);
    }
    double mouths = 1.0;
    for (const Bitzkey* other : around(agent, FORAGE_RADIUS)) {
        if (other->species == Species::Plant) {
            if (agent.can_be(other->wet)) food += PLANT_MEALS * agent.browsing * plant_yield(*other);
        } else if (feeds_on(agent, *other)) {
            food += PREY_MEALS;
        } else {
            double share = diet_share(agent, *other);
            if ((agent.species == Species::Omnivore || agent.species == Species::Predator) && herd_mate(agent, *other)) {
                share *= PACK_MOUTHS;  // a pack shares its kills
            }
            mouths += share;
        }
    }
    return food / mouths;
}

double Simulation::flee_range(const Bitzkey& agent, int herd_near) {
    // How close a hunter must be before fleeing it is worthwhile: less among a herd keeping watch.
    return FLEE_RANGE * (1 - HERD_VIGILANCE * agent.herd_instinct() * std::min(3, herd_near) / 3);
}

std::pair<bool, bool> Simulation::prey_switching(const Bitzkey& hunter) const {
    // Which prey a hunter goes after, grazers and omnivores. A predator always hunts both. An omnivore
    // hunts grazers only while they make up at least SWITCH_SHARE of the food weighed within
    // FORAGE_RADIUS, against plants, or while none of that food is near at all.
    if (hunter.species == Species::Predator) return {true, true};  // grazers are always prey to a predator, and omnivores it would beat
    int grazers = 0, omnivores = 0, plants = 0;
    for (const Bitzkey* other : around(hunter, FORAGE_RADIUS)) {
        grazers += other->species == Species::Grazer;
        omnivores += other->species == Species::Omnivore;
        plants += other->species == Species::Plant;
    }
    const auto common = [](int count, int total) {
        return total == 0 || static_cast<double>(count) / total >= SWITCH_SHARE;
    };
    return {common(grazers, grazers + plants), false};
}

int Simulation::other_food(const Bitzkey& omnivore) const {
    int food = 0;
    for (const Bitzkey* other : around(omnivore, FORAGE_RADIUS)) food += other->species == Species::Grazer || other->species == Species::Plant;
    for (int dx = -FORAGE_RADIUS; dx <= FORAGE_RADIUS; ++dx) {
        const int reach = FORAGE_RADIUS - std::abs(dx);
        for (int dy = -reach; dy <= reach; ++dy) {
            food += grass_at(omnivore.x + dx, omnivore.y + dy) > 0 && can_enter(omnivore, Cell{omnivore.x + dx, omnivore.y + dy});
        }
    }
    return food;
}

bool Simulation::would_win(const Bitzkey& agent, const Bitzkey& opponent) {
    return damage(agent, opponent) / std::max(1.0, opponent.health) >= damage(opponent, agent) / std::max(1.0, agent.health);
}

bool Simulation::within_reach(const Bitzkey& hunter, const Bitzkey& other) {
    if (!hunter.can_be(other.wet)) return false;
    const bool grounded = hunter.terrain == Terrain::Terrestrial || hunter.terrain == Terrain::Aquatic;
    return !(grounded && other.terrain == Terrain::Avian && other.species != Species::Plant && other.last_action != "rested");
}

bool Simulation::is_prey(const Bitzkey& hunter, const Bitzkey& other) {
    if (other.guarded) return false;  // a predator's infant, guarded by a grown one of its kind
    if (!within_reach(hunter, other)) return false;
    if (hunter.species == Species::Omnivore) {
        // Grazers while they are common enough to switch to, and other omnivores only in an
        // overcrowded territory, once hungry past its reluctance as that rivalry wears it down.
        // Predators only when it would win, blow for blow.
        return (other.species == Species::Grazer && hunter.hunts_grazers) ||
               (other.species == Species::Predator && hunter.hunts_predators && would_win(hunter, other)) ||
               (other.species == Species::Omnivore && hunter.own_rivalry > 0 && wanting(hunter) &&
                hunter.hunger / 100 > cannibal_reluctance(hunter) * (1 - RIVALRY_WEAR * hunter.own_rivalry));
    }
    if (hunter.species != Species::Predator) return false;
    if (other.species == Species::Grazer) return hunter.hunts_grazers;
    if (other.species == Species::Omnivore) return hunter.hunts_omnivores && would_win(hunter, other);  // only one it would beat
    if (other.species != Species::Predator) return false;
    // Other kinds of predator only when hungry past its reluctance, which a territory overcrowded with predators
    // wears away, and so does a world glutted with them or running out of prey; its own kind only once that is
    // twice as bad.
    const double reluctance = cannibal_reluctance(hunter) * (1 - RIVALRY_WEAR * (wanting(hunter) ? hunter.own_rivalry : 0.0));
    if (same_kind(hunter, other)) {
        const double own = std::min(1.0, std::max(0.0, hunter.glut - 1));
        return own > 0 && hunter.hunger / 100 > reluctance * (1 - own);
    }
    return hunter.hunger / 100 > reluctance * (1 - std::min(1.0, hunter.glut));
}

}  // namespace bitzkey

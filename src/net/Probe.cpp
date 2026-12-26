#include <map>
#include "net/Probe.hpp"

#include <cstdio>
#include <unordered_map>
#include <algorithm>
#include <array>
#include <set>
#include <unordered_set>
#include <cmath>
#include <numbers>
#include <numeric>
#include <optional>
#include <random>
#include <regex>
#include <stdexcept>
#include <tuple>

#include <httplib.h>

#include "core/Insights.hpp"
#include "core/Rules.hpp"

namespace bitzkey::net {

namespace {

using Json = Probe::Json;

constexpr std::size_t MOST_KEPT = 100000;  // turns of a watched track kept at most
constexpr int FAMILY_DEPTH = 4;            // generations up and down a family is followed
constexpr std::array<const char*, 4> WEAPON_NAMES{"none", "bone_axe", "club", "stone_axe"};
constexpr std::array<const char*, 3> ARMOUR_NAMES{"none", "bone_armour", "wood_armour"};

std::optional<Species> species_named(const std::string& name) {
    for (std::size_t index = 0; index < SPECIES.size(); ++index) {
        if (SPECIES[index] == name) return static_cast<Species>(index);
    }
    return std::nullopt;
}

Json brief(const Bitzkey& agent) {
    return {{"id", agent.identifier},
            {"species", std::string(species_name(agent.species))},
            {"terrain", std::string(terrain_name(agent.terrain))},
            {"nocturnal", agent.nocturnal},
            {"wet", agent.wet},
            {"x", agent.x},
            {"y", agent.y},
            {"age", agent.age},
            {"health", agent.max_health > 0 ? std::max(0.0, agent.health) / agent.max_health : 0.0},
            {"hunger", agent.hunger},
            {"stamina", agent.stamina},
            {"action", std::string(agent.last_action)}};
}

// Across the map, east and west wrapping round: the nearer way from one column to another.
int across(int from, int to, int width) {
    int dx = (to - from) % width;
    if (dx > width / 2) dx -= width;
    if (dx < -width / 2) dx += width;
    return dx;
}

// The mean of columns on a map that wraps east to west.
double mean_column(const std::vector<int>& columns, int width) {
    double sine = 0, cosine = 0;
    for (const int x : columns) {
        const double angle = 2 * std::numbers::pi * x / width;
        sine += std::sin(angle);
        cosine += std::cos(angle);
    }
    double angle = std::atan2(sine, cosine);
    if (angle < 0) angle += 2 * std::numbers::pi;
    return angle * width / (2 * std::numbers::pi);
}

int number_in(const std::smatch& matches) { return std::stoi(matches[1].str()); }

std::vector<int> numbers_in(const std::string& text) {
    std::vector<int> found;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t comma = text.find(',', at);
        const std::string part = text.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (!part.empty()) found.push_back(std::stoi(part));
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return found;
}

void reply(httplib::Response& response, const Json& value, int status = 200) {
    response.status = status;
    response.set_content(value.dump(), "application/json; charset=utf-8");
}

// A route's answer, its errors answered as JSON: an unknown Bitzkey 404, a bad request 400, no world 503.
template <class Handler>
httplib::Server::Handler answered(Handler handler) {
    return [handler](const httplib::Request& request, httplib::Response& response) {
        try {
            handler(request, response);
        } catch (const std::out_of_range& error) {
            reply(response, {{"error", error.what()}}, 404);
        } catch (const std::invalid_argument& error) {
            reply(response, {{"error", error.what()}}, 400);
        } catch (const std::exception& error) {
            reply(response, {{"error", error.what()}}, 503);
        }
    };
}

}  // namespace

Probe::Probe(Run run) : run_(std::move(run)) {}

Json Probe::state(Simulation& world) const {
    std::array<int, 4> counts{};
    std::array<std::array<int, 4>, 4> terrains{};  // by species, then terrain
    std::array<int, 4> infants{}, sheltered{};     // the infants, and those of them beside a living parent
    for (const Bitzkey* agent : world.living()) {
        counts[static_cast<std::size_t>(agent->species)] += 1;
        if (agent->infant()) {
            infants[static_cast<std::size_t>(agent->species)] += 1;
            if (world.sheltered(*agent)) sheltered[static_cast<std::size_t>(agent->species)] += 1;
        }
        terrains[static_cast<std::size_t>(agent->species)][static_cast<std::size_t>(agent->terrain)] += 1;
    }
    Json alive = Json::object(), by_terrain = Json::object(), young = Json::object();
    for (std::size_t index = 0; index < SPECIES.size(); ++index) {
        alive[std::string(SPECIES[index])] = counts[index];
        young[std::string(SPECIES[index])] = {{"infants", infants[index]}, {"sheltered", sheltered[index]}};
        Json kinds = Json::object();
        for (std::size_t terrain = 0; terrain < TERRAINS.size(); ++terrain) kinds[std::string(TERRAINS[terrain])] = terrains[index][terrain];
        by_terrain[std::string(SPECIES[index])] = std::move(kinds);
    }
    return {{"turn", world.turn()},
            {"year", year(world.turn())},
            {"season", std::string(SEASONS[static_cast<std::size_t>(season(world.turn()))])},
            {"year_length", YEAR_LENGTH},
            {"width", world.width()},
            {"height", world.height()},
            {"alive", alive},
            {"by_terrain", by_terrain},
            {"infants", young},
            {"day_length", DAY_LENGTH},
            {"night_start", world.night_start()},  // the night runs east half the map's width from this column
            {"night_width", world.width() / 2}};
}

Json Probe::animals(Simulation& world, const std::string& species, int x, int y, int radius, std::size_t limit) const {
    const std::optional<Species> kind = species.empty() ? std::nullopt : species_named(species);
    if (!species.empty() && !kind) throw std::invalid_argument("no species " + species);
    Json found = Json::array();
    std::size_t matched = 0;
    for (const Bitzkey* agent : world.living()) {
        if (kind ? agent->species != *kind : agent->species == Species::Plant) continue;
        if (radius >= 0 && std::abs(across(x, agent->x, world.width())) + std::abs(agent->y - y) > radius) continue;
        ++matched;
        if (found.size() < limit) found.push_back(brief(*agent));
    }
    return {{"turn", world.turn()}, {"matched", matched}, {"animals", found}};
}

Json Probe::animal(Simulation& world, int identifier) const {
    const Bitzkey* agent = world.find_agent(identifier);
    if (!agent) throw std::out_of_range("no Bitzkey " + std::to_string(identifier) + " in the world now");
    Json result = brief(*agent);
    result["turn"] = world.turn();
    result["alive"] = agent->alive();
    if (agent->died_turn) result["died_turn"] = *agent->died_turn;
    result["lifespan"] = agent->lifespan;
    result["infant"] = agent->infant();
    result["feeble"] = agent->feeble;
    result["generation"] = agent->generation;
    result["taught_by"] = agent->taught_by;
    result["carried_meat"] = agent->carried_meat;
    result["carried_fruit"] = agent->carried_fruit;
    result["capacity"] = agent->capacity();
    result["mother"] = agent->mother;
    result["mark"] = agent->mark == PrestigeMark ? "prestige" : agent->mark == WarriorMark ? "warrior" : "none";
    result["leader"] = agent->leader;
    result["followers"] = agent->followers;
    result["follows"] = agent->follows;
    result["standout"] = agent->standout;
    result["realm"] = agent->realm;
    result["in_own_land"] = world.in_own_land(*agent);
    result["trespassing_turns"] = agent->trespass;
    result["war_standing"] = world.war_standing(agent->realm);
    result["father"] = agent->father;
    result["children"] = agent->children;
    result["max_health"] = agent->max_health;
    result["cooldown"] = agent->cooldown;
    result["in_heat"] = agent->in_heat;
    result["can_breed"] = agent->can_breed();
    result["carrying"] = agent->womb.size();
    if (agent->due_turn) result["due_turn"] = *agent->due_turn;
    Json body = Json::object();
    for (int trait = 0; trait < BODY_TRAIT_COUNT; ++trait) body[std::string(BODY_TRAITS[static_cast<std::size_t>(trait)])] = agent->trait(trait);
    result["body"] = body;
    result["memories"] = agent->memories.size();
    if (agent->food_memory) result["food_memory"] = {agent->food_memory->x, agent->food_memory->y, agent->food_memory->turn};
    if (agent->danger_memory) result["danger_memory"] = {agent->danger_memory->x, agent->danger_memory->y, agent->danger_memory->turn};
    result["rivalry"] = agent->rivalry;
    result["panicked"] = agent->panicked;
    result["primal_fear"] = agent->primal_fear;
    result["last_choice"] = std::string(ACTIONS[static_cast<std::size_t>(agent->last_choice)]);
    result["reward"] = agent->reward;
    result["last_comfort"] = agent->last_comfort;
    result["last_wellbeing"] = agent->last_wellbeing;
    result["home"] = std::string(TEMPERATURES[static_cast<std::size_t>(agent->climate.temperature)]);
    result["heat_tolerant"] = agent->climate.heat;
    result["cold_tolerant"] = agent->climate.cold;
    if (agent->y >= 0 && agent->y < world.height()) {
        const double here = world.temperature(agent->y);
        result["temperature_here"] = here;
        result["steps_from_home"] = agent->climate_steps(here);
    }
    if (agent->species == Species::Plant) return result;
    result["infant_taught"] = agent->infant_taught;  // given its brain by a parent, its first chance
    static constexpr std::array<std::string_view, 6> CRAFT_SOURCES = {"unrecorded", "discovered", "parent", "elder", "watched", "tutored"};  // how it came to know it
    Json crafts = Json::object();  // each craft: whether it has discovered it, how often it has tried, and from whom it came
    for (int craft = 0; craft < CRAFT_COUNT; ++craft) {
        crafts[std::string(ACTIONS[static_cast<std::size_t>(MakeBoneAxe + craft)])] = {{"known", (agent->crafts >> craft & 1) != 0},
                                                                                      {"tries", agent->craft_tries[static_cast<std::size_t>(craft)]},
                                                                                      {"source", CRAFT_SOURCES[static_cast<std::size_t>(agent->craft_source[static_cast<std::size_t>(craft)])]}};
    }
    result["crafts"] = crafts;
    result["boredom"] = agent->boredom;
    result["shelter_known"] = agent->shelter_known;
    result["road_known"] = agent->road_known;
    result["hide"] = agent->hide ? std::string(SPECIES[static_cast<std::size_t>(agent->hide)]) : std::string("none");
    result["regarded"] = agent->regarded;
    result["meat_lean"] = agent->meat_lean;
    result["cooked_known"] = agent->cooked_known;
    result["plenty"] = agent->plenty;
    result["plenty_known"] = agent->plenty_known;
    result["surprise"] = agent->surprise;
    if (agent->brain && agent->has_last_senses && agent->last_call > Silent) {  // what it made of its last call
        world.sync_brains();
        const CallIntent intent = call_intent(*agent->brain, agent->last_senses, agent->last_call);
        Json drivers = Json::array();
        for (const auto& [sense, raised] : intent.drivers) drivers.push_back({{"sense", std::string(SENSES[static_cast<std::size_t>(sense)])}, {"raised", raised}});
        result["call_intent"] = {{"call", agent->last_call == AlertCall ? std::string("alert") : "call_" + std::to_string(agent->last_call - FirstCall + 1)},
                                 {"sounds", [&] {  // its whole call, sound by sound, 1 to 5
                                      Json sounds = Json::array();
                                      if (agent->last_call >= FirstCall) sounds.push_back(agent->last_call - FirstCall + 1);
                                      for (const int sound : agent->last_sounds) {
                                          if (agent->last_call >= FirstCall && sound >= 0) sounds.push_back(sound + 1);
                                      }
                                      return sounds;
                                  }()},
                                 {"over_silence", intent.margin}, {"drivers", drivers},
                                 {"expects", {{"hunger", intent.expects[0]}, {"health", intent.expects[1]}, {"stamina", intent.expects[2]}, {"food", intent.expects[3]}}}};
    }
    result["gear"] = {{"weapon", WEAPON_NAMES[static_cast<std::size_t>(agent->weapon)]}, {"weapon_uses", agent->weapon_uses},
                      {"bow", agent->bow}, {"bow_uses", agent->bow_uses}, {"archery", agent->archery},
                      {"desire", {{"weapon", agent->desire[WeaponDesire]}, {"armour", agent->desire[ArmourDesire]}, {"bow", agent->desire[BowDesire]}}},
                      {"armour", ARMOUR_NAMES[static_cast<std::size_t>(agent->armour)]}, {"armour_uses", agent->armour_uses},
                      {"spare_tools", [&] {
                           Json tools = Json::array();
                           for (const auto& tool : agent->spare_tools) tools.push_back(WEAPON_NAMES[static_cast<std::size_t>(tool.kind)]);
                           return tools;
                       }()},
                      {"spare_hides", [&] {
                           Json hides = Json::array();
                           for (const auto& hide : agent->spare_hides) hides.push_back(std::string(SPECIES[static_cast<std::size_t>(hide.kind)]));
                           return hides;
                       }()},
                      {"wagon", agent->wagon >= 0},
                      {"seeds", agent->carried_seed}, {"stone", agent->carried_stone}, {"bone", agent->carried_bone}, {"wood", agent->carried_wood},
                      {"cooked_meat", agent->cooked_meat}, {"cooked_fruit", agent->cooked_fruit}};
    Json mind = Json::object();
    for (int trait = 0; trait < TEMPERAMENT_COUNT; ++trait) mind[std::string(TEMPERAMENT[static_cast<std::size_t>(trait)])] = agent->feeling(trait);
    result["mind"] = mind;
    Json odds = Json::object();  // the chance of each action open to it at its last choice
    for (int action = 0; action < ACTION_COUNT; ++action) {
        if (agent->odds_offered & (1U << action)) odds[std::string(ACTIONS[static_cast<std::size_t>(action)])] = agent->odds[static_cast<std::size_t>(action)];
    }
    result["odds"] = odds;
    if (agent->has_last_senses) {  // what it sensed as it chose
        Json senses = Json::object();
        for (int sense = 0; sense < INPUT_SIZE; ++sense) senses[std::string(SENSES[static_cast<std::size_t>(sense)])] = agent->last_senses[static_cast<std::size_t>(sense)];
        result["senses"] = senses;
    }
    if (agent->alive()) {
        const Simulation::HerdView view = world.herd(*agent);
        result["herd"] = {{"any", view.any}, {"close", view.close}};
        if (view.middle) result["herd"]["middle"] = {view.middle->x, view.middle->y};
    }
    return result;
}

Json Probe::family(Simulation& world, int identifier) const {
    if (!world.find_agent(identifier)) throw std::out_of_range("no Bitzkey " + std::to_string(identifier) + " in the world now");
    std::map<int, std::vector<int>> young;  // by parent: the living young
    for (const Bitzkey* agent : world.living()) {
        for (const int parent : {agent->mother, agent->father}) {
            if (parent >= 0) young[parent].push_back(agent->identifier);
        }
    }
    const auto node = [&](int id) -> Json {
        const Bitzkey* agent = world.find_agent(id);
        if (!agent) return {{"id", id}, {"held", false}};  // gone from the world: its body rotted away
        return {{"id", id}, {"held", true}, {"species", std::string(species_name(agent->species))}, {"alive", agent->alive()},
                {"age", agent->age}, {"x", agent->x}, {"y", agent->y}};
    };
    std::function<Json(int, int)> up = [&](int id, int depth) -> Json {
        Json entry = node(id);
        const Bitzkey* agent = world.find_agent(id);
        if (agent && depth > 0) {
            entry["mother"] = agent->mother >= 0 ? up(agent->mother, depth - 1) : Json(nullptr);
            entry["father"] = agent->father >= 0 ? up(agent->father, depth - 1) : Json(nullptr);
        }
        return entry;
    };
    std::function<Json(int, int)> down = [&](int id, int depth) -> Json {
        Json entry = node(id);
        if (depth > 0) {
            Json children = Json::array();
            if (const auto found = young.find(id); found != young.end()) {
                for (const int child : found->second) children.push_back(down(child, depth - 1));
            }
            entry["young"] = children;
        }
        return entry;
    };
    return {{"turn", world.turn()}, {"ancestors", up(identifier, FAMILY_DEPTH)}, {"descendants", down(identifier, FAMILY_DEPTH)}};
}

Json Probe::herds(Simulation& world, const std::string& species, bool members, int reach) {
    const std::optional<Species> kind = species_named(species.empty() ? "grazer" : species);
    if (!kind || *kind == Species::Plant) throw std::invalid_argument("no herds of " + species);
    if (reach < 1) throw std::invalid_argument("a herd's reach is at least 1 step");
    // Herd-mates within `reach` steps of one another are one herd, and so are their herd-mates: close enough to hold
    // a herd together, not just to see one another, or a crowded map chains into one herd from end to end.
    std::vector<const Bitzkey*> animals;
    for (const Bitzkey* agent : world.living()) {
        if (agent->species == *kind) animals.push_back(agent);
    }
    std::map<int, std::size_t> index;
    for (std::size_t at = 0; at < animals.size(); ++at) index[animals[at]->identifier] = at;
    std::vector<std::size_t> root(animals.size());
    std::iota(root.begin(), root.end(), std::size_t{0});
    std::function<std::size_t(std::size_t)> find = [&](std::size_t at) { return root[at] == at ? at : root[at] = find(root[at]); };
    for (const Bitzkey* agent : animals) {
        for (const Bitzkey* other : world.nearby(*agent, std::min(reach, agent->sight))) {
            const auto found = index.find(other->identifier);
            if (found == index.end() || !(world.herd_mate(*agent, *other) || world.herd_mate(*other, *agent))) continue;
            root[find(index[agent->identifier])] = find(found->second);
        }
    }
    std::map<std::size_t, std::vector<const Bitzkey*>> groups;
    for (std::size_t at = 0; at < animals.size(); ++at) groups[find(at)].push_back(animals[at]);

    std::lock_guard lock(herd_mutex_);
    std::vector<Herd>& last = herds_[std::string(species_name(*kind))];
    std::vector<Herd> now;
    int alone = 0;
    for (const auto& [_, group] : groups) {
        if (group.size() < 2) {
            ++alone;
            continue;
        }
        Herd herd;
        herd.since = world.turn();
        std::vector<int> columns;
        double rows = 0;
        for (const Bitzkey* agent : group) {
            herd.members.insert(agent->identifier);
            columns.push_back(agent->x);
            rows += agent->y;
        }
        herd.x = mean_column(columns, world.width());
        herd.y = rows / static_cast<double>(group.size());
        now.push_back(std::move(herd));
    }
    // Each herd keeps the number of the herd it shares most members with, if no larger share claimed it first;
    // the rest take new numbers, and say which herd they split from, and which herds merged into each.
    std::vector<std::tuple<std::size_t, std::size_t, std::size_t>> shares;  // members shared, now, last
    for (std::size_t a = 0; a < now.size(); ++a) {
        for (std::size_t b = 0; b < last.size(); ++b) {
            std::size_t shared = 0;
            for (const int member : now[a].members) shared += last[b].members.count(member);
            if (shared) shares.emplace_back(shared, a, b);
        }
    }
    std::sort(shares.begin(), shares.end(), [](const auto& p, const auto& q) { return std::get<0>(p) > std::get<0>(q); });
    std::vector<std::optional<std::size_t>> heir(now.size());  // the last herd each continues
    std::vector<bool> claimed(last.size(), false);
    for (const auto& [shared, a, b] : shares) {
        if (heir[a] || claimed[b]) continue;
        heir[a] = b;
        claimed[b] = true;
    }
    Json listed = Json::array();
    int kin_in_herds = 0, herded = 0;
    for (std::size_t a = 0; a < now.size(); ++a) {
        Herd& herd = now[a];
        Json entry;
        if (heir[a]) {
            const Herd& before = last[*heir[a]];
            herd.id = before.id;
            herd.since = before.since;
            entry["drift"] = {across(static_cast<int>(std::lround(before.x)), static_cast<int>(std::lround(herd.x)), world.width()),
                              herd.y - before.y};
        } else {
            herd.id = next_herd_++;
            entry["drift"] = nullptr;
        }
        Json split_from = Json::array(), merged_from = Json::array();
        for (const auto& [shared, here, b] : shares) {
            if (here != a || (heir[a] && *heir[a] == b)) continue;
            // Another herd's members joined it (a merge), or it came from a herd another kept the number of (a split).
            if (!heir[a]) split_from.push_back(last[b].id);
            else merged_from.push_back(last[b].id);
        }
        double spread = 0, home = 0;
        std::vector<int> ids(herd.members.begin(), herd.members.end());
        // Its families: members with a parent, a child or a sibling (sharing a parent) among the herd too.
        int with_kin = 0;
        for (const int id : ids) {
            const Bitzkey* agent = animals[index[id]];
            const bool kin = herd.members.count(agent->mother) || herd.members.count(agent->father) ||
                             std::any_of(ids.begin(), ids.end(), [&](int other_id) {
                                 if (other_id == id) return false;
                                 const Bitzkey* other = animals[index[other_id]];
                                 return other->mother == id || other->father == id ||
                                        (agent->mother >= 0 && other->mother == agent->mother) ||
                                        (agent->father >= 0 && other->father == agent->father);
                             });
            with_kin += kin;
        }
        kin_in_herds += with_kin;
        herded += static_cast<int>(ids.size());
        for (const int id : ids) {
            const Bitzkey* agent = animals[index[id]];
            spread += std::abs(across(static_cast<int>(std::lround(herd.x)), agent->x, world.width())) + std::abs(agent->y - herd.y);
            home += agent->climate.temperature;
        }
        const double size = static_cast<double>(ids.size());
        entry["id"] = herd.id;
        entry["size"] = ids.size();
        entry["x"] = herd.x;
        entry["y"] = herd.y;
        entry["spread"] = spread / size;  // the mean distance of its members from its middle
        entry["home"] = home / size;      // the mean home temperature, 0 hot to 3 very cold
        entry["kin"] = with_kin / size;   // the share of its members with family among it
        entry["since"] = herd.since;      // the turn it was first seen
        if (!split_from.empty()) entry["split_from"] = split_from;
        if (!merged_from.empty()) entry["merged_from"] = merged_from;
        if (members) entry["members"] = ids;
        listed.push_back(std::move(entry));
    }
    std::sort(listed.begin(), listed.end(), [](const Json& p, const Json& q) { return p["size"].get<std::size_t>() > q["size"].get<std::size_t>(); });
    last = std::move(now);
    // And for comparison, of those in herds, the share with any family alive anywhere: the most that could be with it.
    std::set<int> living;
    for (const Bitzkey* agent : animals) living.insert(agent->identifier);
    std::map<int, int> children_of;
    for (const Bitzkey* agent : animals) {
        for (const int parent : {agent->mother, agent->father}) {
            if (parent >= 0) children_of[parent] += 1;
        }
    }
    int with_family = 0;
    for (const Herd& herd : last) {
        for (const int id : herd.members) {
            const Bitzkey* agent = animals[index[id]];
            const bool parent = living.count(agent->mother) || living.count(agent->father);
            const bool child = children_of.count(id) > 0;
            const bool sibling = (agent->mother >= 0 && children_of[agent->mother] > 1) || (agent->father >= 0 && children_of[agent->father] > 1);
            with_family += parent || child || sibling;
        }
    }
    const double count = std::max(1, herded);
    return {{"turn", world.turn()}, {"species", std::string(species_name(*kind))}, {"herds", listed}, {"alone", alone},
            {"kin_in_herd", kin_in_herds / count}, {"family_alive", with_family / count}};
}

void Probe::watch(const std::vector<int>& identifiers, std::size_t keep) {
    std::lock_guard lock(watch_mutex_);
    if (keep) keep_ = std::min(keep, MOST_KEPT);
    for (const int identifier : identifiers) watched_.try_emplace(identifier);
}

void Probe::unwatch(const std::vector<int>& identifiers) {
    std::lock_guard lock(watch_mutex_);
    if (identifiers.empty()) watched_.clear();
    for (const int identifier : identifiers) watched_.erase(identifier);
}

Json Probe::tracks() const {
    std::lock_guard lock(watch_mutex_);
    Json tracks = Json::object();
    for (const auto& [identifier, samples] : watched_) tracks[std::to_string(identifier)] = Json(std::vector<Json>(samples.begin(), samples.end()));
    return {{"watching", watched_.size()}, {"keep", keep_}, {"tracks", tracks}};
}

void Probe::after_turn(const Simulation& world) {
    {
        std::lock_guard informed_lock(informed_mutex_);
        if (informing_) {
            const bool next = informed_turn_ == world.turn() - 1;
            std::map<int, Before> now;
            for (const Bitzkey* agent : world.living()) {
                const int species = static_cast<int>(agent->species);
                if (species < 1 || species > 3) continue;
                if (next) {
                    const auto was = informed_last_.find(agent->identifier);
                    if (was != informed_last_.end()) {
                        const int bin = std::min(INFORMED_BINS - 1, static_cast<int>(was->second.surprise / 0.025));
                        const double drop = was->second.surprise - agent->outside_surprise;
                        Tally& tally = informed_[species][bin][was->second.told ? 1 : 0];
                        ++tally.n;
                        tally.drop += drop;
                        tally.drop2 += drop * drop;
                    }
                }
                now[agent->identifier] = {species, agent->told_by >= 0, agent->outside_surprise};
            }
            informed_last_ = std::move(now);
            informed_turn_ = world.turn();
        }
    }
    std::lock_guard lock(watch_mutex_);
    for (auto& [identifier, samples] : watched_) {
        const Bitzkey* agent = world.find_agent(identifier);
        if (!agent || !agent->alive()) {  // gone: said once
            if (samples.empty() || !samples.back().contains("gone")) {
                Json gone = {{"turn", world.turn()}, {"gone", true}};
                if (agent) gone["cause"] = std::string(agent->last_action);
                samples.push_back(std::move(gone));
            }
            continue;
        }
        Json sample = {{"turn", world.turn()}, {"x", agent->x}, {"y", agent->y}, {"action", std::string(agent->last_action)},
                       {"health", agent->max_health > 0 ? std::max(0.0, agent->health) / agent->max_health : 0.0},
                       {"hunger", agent->hunger}};
        if (agent->y >= 0 && agent->y < world.height()) {
            const double here = world.temperature(agent->y);
            sample["temperature"] = here;
            sample["steps_from_home"] = agent->climate_steps(here);
        }
        samples.push_back(std::move(sample));
        while (samples.size() > keep_) samples.pop_front();
    }
}

Json Probe::rules() const {
    Json all = Json::object();
    for (const rules::Rule& rule : rules::all()) {
        all[rule.key] = {{"value", rule.get()}, {"group", rule.group}, {"label", rule.label}, {"hint", rule.hint},
                         {"minimum", rule.minimum}, {"maximum", rule.maximum}, {"step", rule.step}};
    }
    return {{"rules", all}};
}

Json Probe::change_rules(Simulation& world, const Json& asked) {
    if (!asked.is_object()) throw std::invalid_argument("expected {\"rules\": {KEY: value, ...}}");
    rules::Values values = rules::current();
    for (const auto& [key, value] : asked.items()) {
        const rules::Rule* rule = rules::find(key);
        if (!rule) throw std::invalid_argument("no rule " + key);
        if (key == "USE_GPU") throw std::invalid_argument("USE_GPU holds for as long as the world runs");
        if (!value.is_number()) throw std::invalid_argument(key + " needs a number");
        values[key] = rule->clamp(value.get<double>());
    }
    if (const auto problems = rules::problems(values); !problems.empty()) return {{"problems", problems}};
    const rules::Values changed = rules::changed(values);
    rules::apply(changed);
    world.rules_changed();
    if (on_rules) on_rules();
    Json now = Json::object();
    for (const auto& [key, value] : asked.items()) now[key] = values.at(key);  // as clamped
    return {{"problems", Json::array()}, {"set", now}, {"changed_from_defaults", changed.size()}, {"turn", world.turn()}};
}

Json Probe::change_settings(Simulation& world, const Json& asked) const {
    if (!asked.is_object()) throw std::invalid_argument("expected an object of settings");
    const auto percent = [](const Json& value, const std::string& key) {
        if (!value.is_number() || value.get<double>() < 0 || value.get<double>() > 100) throw std::invalid_argument(key + " needs a percent, 0 to 100");
        return value.get<double>();
    };
    for (const auto& [key, value] : asked.items()) {  // all checked before any is changed
        if (key == "mind_mutation" || key == "body_mutation") percent(value, key);
        else if (key == "population_cap") {
            if (!value.is_null() && (!value.is_number_integer() || value.get<int>() < 1)) throw std::invalid_argument("population_cap needs a whole number from 1, or null for none");
        } else if (key == "width" || key == "height" || key == "ocean" || key == "year_length") {
            throw std::invalid_argument(key + " is fixed once a world is made");
        } else {
            throw std::invalid_argument("no setting " + key + " can be changed");
        }
    }
    if (asked.contains("mind_mutation")) world.set_mind_mutation(asked["mind_mutation"].get<double>());
    if (asked.contains("body_mutation")) world.set_body_mutation(asked["body_mutation"].get<double>());
    if (asked.contains("population_cap")) {
        const Json& cap = asked["population_cap"];
        world.set_population_cap(cap.is_null() ? std::nullopt : std::optional<int>(cap.get<int>()));
    }
    return settings(world);
}

Json Probe::settings(Simulation& world) const {
    return {{"turn", world.turn()},
            {"width", world.width()},
            {"height", world.height()},
            {"year_length", YEAR_LENGTH},
            {"population_cap", world.population_cap() ? Json(*world.population_cap()) : Json(nullptr)},
            {"mind_mutation", world.mind_mutation()},
            {"body_mutation", world.body_mutation()},
            {"ended", world.ended()},
            {"deaths", world.deaths()},
            {"next_identifier", world.next_identifier()},
            {"on_gpu", world.on_gpu()},
            {"gpu_status", world.gpu_status()},
            {"grass_regrowth", world.grass_regrowth()},
            {"ocean", world.ocean()},
            {"sea_squares", std::count(world.sea_map().begin(), world.sea_map().end(), 1)}};
}

Json Probe::climate(Simulation& world) const {
    // Each row's animals: how many, how many in a shelter and resting there, how many out of their home temperature
    // (colder or hotter), and the mean steps from home they feel; how many stand on a road and have gone by road, and
    // their mean road memory. Road memory by species too: how many have gone by road, and how many to the full.
    struct Dwellers { int animals = 0, sheltered = 0, resting_inside = 0, colder = 0, hotter = 0, on_road = 0, road_known = 0; double steps = 0.0, road_memory = 0.0; };
    std::map<std::string, std::array<int, 3>> road_love;  // animals, gone by road, full memory
    std::vector<Dwellers> dwellers(static_cast<std::size_t>(world.height()));
    for (const auto& agent : world.agents()) {
        if (!agent->alive() || agent->species == Species::Plant || agent->y < 0 || agent->y >= world.height()) continue;
        Dwellers& row = dwellers[static_cast<std::size_t>(agent->y)];
        const double here = world.temperature(agent->y);
        ++row.animals;
        row.sheltered += world.shelter_at(agent->x, agent->y);
        row.resting_inside += world.safe_inside(*agent);
        row.colder += here > agent->climate.temperature;
        row.hotter += here < agent->climate.temperature;
        row.steps += agent->climate_steps(here);
        row.on_road += world.road_at(agent->x, agent->y);
        auto& love = road_love[std::string(species_name(agent->species))];
        ++love[0];
        if (agent->road_known > 0) {
            ++row.road_known;
            row.road_memory += agent->road_known;
            ++love[1];
            love[2] += agent->road_known >= 1.0;
        }
    }
    Json rows = Json::array();
    for (int y = 0; y < world.height(); ++y) {
        int grass = 0, sea = 0, shelters = 0, roads = 0, roads_begun = 0;
        for (int x = 0; x < world.width(); ++x) {
            grass += world.grass_at(x, y);
            sea += world.sea(x, y);
            shelters += world.shelter_at(x, y);
            roads += world.road_at(x, y);
            roads_begun += world.road_work_at(x, y) > 0;
        }
        const Dwellers& row = dwellers[static_cast<std::size_t>(y)];
        rows.push_back({{"y", y}, {"temperature", world.temperature(y)}, {"zone", zone_temperature(y, world.height())},
                        {"growth", world.growth(y)}, {"grass", grass}, {"sea", sea}, {"watered", world.watered_in_row(y)},
                        {"shelters", shelters}, {"animals", row.animals}, {"sheltered", row.sheltered}, {"resting_inside", row.resting_inside},
                        {"colder_than_home", row.colder}, {"hotter_than_home", row.hotter},
                        {"mean_steps_from_home", row.animals ? Json(row.steps / row.animals) : Json(nullptr)},
                        {"roads", roads}, {"roads_begun", roads_begun}, {"on_road", row.on_road}, {"gone_by_road", row.road_known},
                        {"mean_road_memory", row.road_known ? Json(row.road_memory / row.road_known) : Json(nullptr)}});
    }
    Json love = Json::object();
    for (const auto& [species, counts] : road_love) love[species] = {{"animals", counts[0]}, {"gone_by_road", counts[1]}, {"full_road_memory", counts[2]}};
    return {{"turn", world.turn()}, {"season", std::string(SEASONS[static_cast<std::size_t>(season(world.turn()))])}, {"road_love", love}, {"rows", rows}};
}

Json Probe::grass(Simulation& world, bool map) const {
    Json rows = Json::array(), cells = Json::array(), sea = Json::array();
    for (int y = 0; y < world.height(); ++y) {
        int total = 0;
        Json row = Json::array();
        std::string shore;  // the row's sea, a character a square: 1 sea, 0 land
        for (int x = 0; x < world.width(); ++x) {
            const int tufts = world.grass_at(x, y);
            total += tufts;
            if (map) row.push_back(tufts);
            if (map && world.has_sea()) shore += world.sea(x, y) ? '1' : '0';
        }
        rows.push_back(total);
        if (map) cells.push_back(std::move(row));
        if (map && world.has_sea()) sea.push_back(std::move(shore));
    }
    Json result = {{"turn", world.turn()}, {"tufts", world.grass_tufts()}, {"by_row", rows}};
    if (map) result["map"] = cells;
    if (map && world.has_sea()) result["sea"] = sea;
    return result;
}

Json Probe::cell(Simulation& world, int x, int y) const {
    if (x < 0 || x >= world.width() || y < 0 || y >= world.height()) throw std::invalid_argument("no such cell");
    Json living = Json::array(), dead = Json::array(), seeds = Json::array();
    for (const auto& agent : world.agents()) {
        if (agent->x != x || agent->y != y) continue;
        (agent->alive() ? living : dead).push_back(brief(*agent));
    }
    for (const Simulation::Seed& seed : world.seeds()) {
        if (seed.x == x && seed.y == y) seeds.push_back({{"generation", seed.generation}, {"sown", seed.sown}});
    }
    return {{"turn", world.turn()}, {"x", x}, {"y", y}, {"sea", world.sea(x, y)}, {"grass", world.grass_at(x, y)}, {"temperature", world.temperature(y)},
            {"living", living}, {"dead", dead}, {"seeds", seeds}};
}

Json Probe::bodies(Simulation& world, std::size_t limit) const {
    Json found = Json::array();
    std::size_t count = 0;
    for (const auto& agent : world.agents()) {
        if (agent->alive() || agent->species == Species::Plant) continue;
        ++count;
        if (found.size() >= limit) continue;
        Json body = brief(*agent);
        body["died_turn"] = agent->died_turn ? Json(*agent->died_turn) : Json(nullptr);
        body["meat"] = agent->meat;
        body["portions"] = agent->portions;
        body["fresh"] = world.fresh(*agent);
        found.push_back(std::move(body));
    }
    return {{"turn", world.turn()}, {"count", count}, {"bodies", found}};
}

Json Probe::seeds(Simulation& world, std::size_t limit) const {
    Json found = Json::array();
    for (const Simulation::Seed& seed : world.seeds()) {
        if (found.size() >= limit) break;
        found.push_back({{"x", seed.x}, {"y", seed.y}, {"generation", seed.generation}, {"sown", seed.sown}});
    }
    return {{"turn", world.turn()}, {"count", world.seeds().size()}, {"seeds", found}};
}

Json Probe::deaths(Simulation& world, int since, const std::string& species, const std::string& cause, std::size_t limit) const {
    const std::optional<Species> kind = species.empty() ? std::nullopt : species_named(species);
    if (!species.empty() && !kind) throw std::invalid_argument("no species " + species);
    const std::vector<Death> all = world.deaths_so_far();  // in no order
    std::vector<const Death*> matched;
    for (const Death& death : all) {
        if (death.turn < since || (kind && death.species != *kind) || (!cause.empty() && death.cause != cause)) continue;
        matched.push_back(&death);
    }
    std::stable_sort(matched.begin(), matched.end(), [](const Death* one, const Death* other) { return one->turn > other->turn; });
    Json found = Json::array();
    for (const Death* death : matched) {  // the latest first
        if (found.size() >= limit) break;
        Json entry = {{"turn", death->turn}, {"species", std::string(species_name(death->species))}, {"cause", death->cause}};
        if (death->killer >= 0) {
            entry["killer"] = death->killer;
            entry["killer_species"] = std::string(species_name(death->killer_species));
            entry["activity"] = death->activity;
        }
        found.push_back(std::move(entry));
    }
    Json totals = Json::object();  // every death since the world began, by species and cause
    for (std::size_t index = 0; index < SPECIES.size(); ++index) {
        Json causes = Json::object();
        for (const auto& [name, count] : world.death_causes()[index]) causes[name] = count;
        totals[std::string(SPECIES[index])] = causes;
    }
    return {{"turn", world.turn()}, {"matched", matched.size()}, {"deaths", found}, {"since_the_start", totals}};
}

Json Probe::history(Simulation& world, std::size_t points) const {
    const auto& snapshots = world.census().snapshots();
    const std::size_t stride = std::max<std::size_t>(1, (snapshots.size() + std::max<std::size_t>(points, 1) - 1) / std::max<std::size_t>(points, 1));
    Json series = Json::array();
    for (std::size_t at = 0; at < snapshots.size(); at += stride) {
        std::array<int, 4> counts{};
        for (const int identifier : snapshots[at].identifiers) {
            if (const Bitzkey* agent = world.find_agent(identifier)) {
                counts[static_cast<std::size_t>(agent->species)] += 1;
            } else if (world.remembered(identifier)) {
                counts[static_cast<std::size_t>(decode_body(world.lineage(identifier))[SpeciesTrait])] += 1;
            }
        }
        Json alive = Json::object();
        for (std::size_t index = 0; index < SPECIES.size(); ++index) alive[std::string(SPECIES[index])] = counts[index];
        series.push_back({{"turn", snapshots[at].turn}, {"alive", alive}});
    }
    return {{"turn", world.turn()}, {"points", series.size()}, {"history", series}};
}

Json Probe::insights(Simulation& world) const {
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        Json actions = Json::object();
        for (int action = 0; action < ACTION_COUNT; ++action) {
            const Insights::Rate rate = world.insights().rate(action, species);
            if (rate.offered <= 0) continue;
            actions[std::string(ACTIONS[static_cast<std::size_t>(action)])] = {{"offered", rate.offered},
                                                                                {"taken", rate.share ? Json(*rate.share) : Json(nullptr)}};
        }
        result[std::string(species_name(species))] = actions;
    }
    return {{"turn", world.turn()}, {"insights", result}};
}

Json Probe::call_meanings(Simulation& world) const {
    // What each call means to those who make it: over up to MEANING_SAMPLE of each kind whose last call it was, the
    // senses that most raised it over silence, on average, and what they foresaw it would do beside keeping quiet.
    constexpr std::size_t MEANING_SAMPLE = 300;
    world.sync_brains();
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        Json calls = Json::object();
        std::map<int, std::map<int, double>> by_call;  // each call's mean raise by sense, for what sets it apart
        for (int call = AlertCall; call < CALL_OPTIONS; ++call) {
            std::map<int, double> raised;
            std::array<double, 4> expects{};
            double margin = 0;
            std::size_t callers = 0;
            for (const Bitzkey* agent : world.living()) {
                if (callers >= MEANING_SAMPLE) break;
                if (agent->species != species || !agent->brain || !agent->has_last_senses || agent->last_call != call) continue;
                const CallIntent intent = call_intent(*agent->brain, agent->last_senses, call, 12);
                for (const auto& [sense, by] : intent.drivers) raised[sense] += by;
                for (std::size_t thing = 0; thing < expects.size(); ++thing) expects[thing] += intent.expects[thing];
                margin += intent.margin;
                ++callers;
            }
            if (!callers) continue;
            std::vector<std::pair<int, double>> ranked(raised.begin(), raised.end());
            std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            Json drivers = Json::array();
            for (std::size_t index = 0; index < std::min<std::size_t>(8, ranked.size()); ++index) {
                drivers.push_back({{"sense", std::string(SENSES[static_cast<std::size_t>(ranked[index].first)])}, {"raised", ranked[index].second / callers}});
            }
            const double n = static_cast<double>(callers);
            for (const auto& [sense, by] : raised) by_call[call][sense] = by / n;
            calls[call == AlertCall ? std::string("alert") : "call_" + std::to_string(call - FirstCall + 1)] = {
                {"callers", callers}, {"over_silence", margin / n}, {"drivers", drivers},
                {"expects", {{"hunger", expects[0] / n}, {"health", expects[1] / n}, {"stamina", expects[2] / n}, {"food", expects[3] / n}}}};
        }
        // What sets each call apart: the senses that raise it more than they raise its kind's other calls, on average.
        for (const auto& [call, raised] : by_call) {
            std::vector<std::pair<int, double>> apart;
            for (const auto& [sense, by] : raised) {
                double others = 0;
                for (const auto& [other, its] : by_call) {
                    if (other == call) continue;
                    if (const auto found = its.find(sense); found != its.end()) others += found->second;
                }
                const double mean = by_call.size() > 1 ? others / static_cast<double>(by_call.size() - 1) : 0.0;
                if (by - mean > 0) apart.emplace_back(sense, by - mean);
            }
            std::sort(apart.begin(), apart.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            Json distinctive = Json::array();
            for (std::size_t index = 0; index < std::min<std::size_t>(6, apart.size()); ++index) {
                distinctive.push_back({{"sense", std::string(SENSES[static_cast<std::size_t>(apart[index].first)])}, {"beyond_other_calls", apart[index].second}});
            }
            calls[call == AlertCall ? std::string("alert") : "call_" + std::to_string(call - FirstCall + 1)]["distinctive"] = distinctive;
        }
        result[std::string(species_name(species))] = calls;
    }
    return {{"turn", world.turn()}, {"sample", MEANING_SAMPLE}, {"meanings", result}};
}

Json Probe::calls(Simulation& world) const {
    // Each animal's last choice, as it sensed the world then: the call it made, whether a hunter was in sight, what it
    // heard, and what it did.
    const auto moved = [](int action) { return action >= GoNorth && action <= WalkWest; };
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        struct Count {
            long long with = 0, without = 0;  // made with a hunter in sight, and without
        };
        std::array<Count, 2 + CALL_COUNT> made{};  // by call: silent, the alert, then the five
        long long threatened = 0, calm = 0;
        struct Heard {
            long long heard = 0, acted = 0;
        };
        std::array<Heard, CALL_COUNT> threat_heard{}, threat_heard_kin{}, calm_heard{};
        Heard threat_none, calm_none;
        struct News {
            long long heard = 0, caller_hunter = 0, hunter_news = 0, hunter_news_alarmed = 0, caller_food = 0, food_news = 0, food_news_hungry = 0;
        } news;
        // The ceiling: every caller of its kind whose last free call is held (see call_senses), with its reach; a listener
        // counts if any of them, within reach of where it stands now, had news it lacked, whichever call it heeded.
        struct Caller {
            const Bitzkey* who;
            int reach;
        };
        std::vector<Caller> callers_now;
        for (const Bitzkey* other : world.living()) {
            if (other->species != species || !other->call_held) continue;
            const int first = other->call_outputs[0];
            if (first < call_output(FirstCall) || first >= call_output(FirstCall + CALL_COUNT)) continue;
            callers_now.push_back({other, call_reach(*other)});
        }
        struct Ceiling {
            long long listeners = 0, callers_in_reach = 0, any_hunter_news = 0, any_food_news_hungry = 0, any_news = 0;
        } ceiling;
        const auto sees_food_now = [](const Senses& s) {
            return s[SenseGrassSeen] > 0 || s[SensePlantCloseness] > 0 || s[SensePreyCloseness] > 0 || s[SenseCarrionCloseness] > 0;
        };
        // What a call says, with no meaning given it: how much the free call made tells of the caller's situation (a
        // hunter in sight, hungry, food in sight, kin alongside, goods it could trade: 32 in all), and how much the loudest call heard tells of
        // what the listener did (fled, moved, rested, other), in bits.
        std::array<std::array<long long, 32>, CALL_COUNT> said{};
        std::array<std::array<long long, 4>, CALL_COUNT> answered{}, answered_kin{}, answered_others{};  // and by the caller: its own kind or another
        Heard fled_kin, fled_others;  // with a hunter in sight, having heard its own kind loudest, or another kind
        // The same of whole calls of several sounds: by the whole call ("2-5-1" a row of its own), and, for calls of two
        // sounds or more, by their last sound alone; and what a listener did by the whole call it heard loudest, and by its
        // ending (row 0 a single sound, then the last sound).
        std::map<std::string, std::size_t> whole_at, heard_whole_at;
        std::vector<std::array<long long, 32>> said_whole;
        std::vector<std::array<long long, 4>> answered_whole;
        std::array<std::array<long long, 32>, CALL_COUNT> said_ending{};
        std::array<std::array<long long, 4>, 1 + CALL_COUNT> answered_ending{};
        const auto row_of = [](auto& at, auto& table, const std::string& key) -> auto& {
            const auto [found, added] = at.try_emplace(key, table.size());
            if (added) table.emplace_back();
            return table[found->second];
        };
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species || !agent->has_last_senses) continue;
            const Senses& senses = agent->last_senses;
            const bool hunter = senses[SenseThreatCloseness] > 0;
            (hunter ? threatened : calm) += 1;
            if (agent->last_call >= 0 && agent->last_call < static_cast<int>(made.size())) {
                (hunter ? made[static_cast<std::size_t>(agent->last_call)].with : made[static_cast<std::size_t>(agent->last_call)].without) += 1;
            }
            const bool acted = hunter ? agent->last_choice == Flee : moved(agent->last_choice);
            if (agent->last_call >= FirstCall && agent->last_call < FirstCall + CALL_COUNT) {
                const bool food = senses[SenseGrassSeen] > 0 || senses[SensePlantCloseness] > 0 || senses[SensePreyCloseness] > 0 || senses[SenseCarrionCloseness] > 0;
                const int situation = (hunter ? 1 : 0) | (senses[SenseHunger] >= 0.5 ? 2 : 0) | (food ? 4 : 0) | (senses[SenseKinNear] > 0 ? 8 : 0);
                bool wares = false;  // something it could offer in trade, as a vendor might cry its wares
                for (int good = 0; good < GOODS && !wares; ++good) wares = Simulation::holds(*agent, good);
                const int offered = situation | (wares ? 16 : 0);
                ++said[static_cast<std::size_t>(agent->last_call - FirstCall)][static_cast<std::size_t>(offered)];
                std::string whole = std::to_string(agent->last_call - FirstCall + 1);
                int ending = -1;
                for (const int sound : agent->last_sounds) {
                    if (sound < 0) break;
                    whole += "-" + std::to_string(sound + 1);
                    ending = sound;
                }
                ++row_of(whole_at, said_whole, whole)[static_cast<std::size_t>(offered)];
                if (ending >= 0) ++said_ending[static_cast<std::size_t>(ending)][static_cast<std::size_t>(offered)];
            }
            int loudest = -1;
            for (int call = FirstCall; call < FirstCall + CALL_COUNT; ++call) {
                if (senses[heard_sense(call, HeardLoudness)] > (loudest < 0 ? 0.0 : senses[heard_sense(loudest, HeardLoudness)])) loudest = call;
            }
            if (loudest >= 0) {
                const int answer = agent->last_choice == Flee ? 0 : moved(agent->last_choice) ? 1 : agent->last_choice == Rest ? 2 : 3;
                ++answered[static_cast<std::size_t>(loudest - FirstCall)][static_cast<std::size_t>(answer)];
                std::string whole;  // the loudest call it heard, sound by sound
                int ending = -1;
                for (int place = 0; place < MAX_SOUNDS; ++place) {
                    for (int sound = 0; sound < CALL_COUNT; ++sound) {
                        if (senses[utterance_sense(place, sound)] <= 0) continue;
                        whole += (whole.empty() ? "" : "-") + std::to_string(sound + 1);
                        if (place > 0) ending = sound;
                    }
                }
                if (!whole.empty()) {
                    ++row_of(heard_whole_at, answered_whole, whole)[static_cast<std::size_t>(answer)];
                    ++answered_ending[static_cast<std::size_t>(ending + 1)][static_cast<std::size_t>(answer)];
                }
                const bool kin = senses[heard_sense(loudest, HeardKin)] > 0;
                ++(kin ? answered_kin : answered_others)[static_cast<std::size_t>(loudest - FirstCall)][static_cast<std::size_t>(answer)];
                if (hunter) {
                    Heard& fled = kin ? fled_kin : fled_others;
                    fled.heard += 1;
                    fled.acted += agent->last_choice == Flee;
                }
            }
            bool any = false;
            for (int call = FirstCall; call < FirstCall + CALL_COUNT; ++call) {
                if (senses[heard_sense(call, HeardLoudness)] <= 0) continue;
                any = true;
                const auto at = static_cast<std::size_t>(call - FirstCall);
                Heard& heard = hunter ? threat_heard[at] : calm_heard[at];
                heard.heard += 1;
                heard.acted += acted;
                if (hunter && senses[heard_sense(call, HeardKin)] > 0) {
                    threat_heard_kin[at].heard += 1;
                    threat_heard_kin[at].acted += acted;
                }
            }
            if (!any) {
                Heard& none = hunter ? threat_none : calm_none;
                none.heard += 1;
                none.acted += acted;
            }
            if (any) {  // the ceiling, over every caller in reach
                ++ceiling.listeners;
                bool hunter_news = false, food_news = false;
                const bool hungry = senses[SenseHunger] >= 0.5, lacks_food = !sees_food_now(senses);
                for (const Caller& caller : callers_now) {
                    if (caller.who == agent) continue;
                    if (std::abs(caller.who->x - agent->x) + std::abs(caller.who->y - agent->y) > caller.reach) continue;
                    ++ceiling.callers_in_reach;
                    const Senses& theirs = caller.who->call_senses;
                    hunter_news = hunter_news || (theirs[SenseThreatCloseness] > 0 && !hunter && senses[SenseAlarm] <= 0);
                    food_news = food_news || (hungry && lacks_food && sees_food_now(theirs));
                }
                ceiling.any_hunter_news += hunter_news;
                ceiling.any_food_news_hungry += food_news;
                ceiling.any_news += hunter_news || food_news;
            }
            // News: did the call it heard (from its own kind, as it last chose) carry something the caller sensed and it
            // did not? The caller's senses as it called are those its call lesson holds (call_senses).
            if (agent->call_heeded >= 0) {
                const Bitzkey* caller = world.find_agent(agent->call_heeded);
                if (caller && caller->alive() && caller->call_held) {
                    const Senses& theirs = caller->call_senses;
                    const auto sees_food = [](const Senses& s) {
                        return s[SenseGrassSeen] > 0 || s[SensePlantCloseness] > 0 || s[SensePreyCloseness] > 0 || s[SenseCarrionCloseness] > 0;
                    };
                    ++news.heard;
                    const bool caller_hunter = theirs[SenseThreatCloseness] > 0;
                    news.caller_hunter += caller_hunter;
                    news.hunter_news += caller_hunter && !hunter && senses[SenseAlarm] <= 0;
                    news.hunter_news_alarmed += caller_hunter && !hunter && senses[SenseAlarm] > 0;
                    const bool caller_food = sees_food(theirs);
                    news.caller_food += caller_food;
                    news.food_news += caller_food && !sees_food(senses);
                    news.food_news_hungry += caller_food && !sees_food(senses) && senses[SenseHunger] >= 0.5;
                }
            }
        }
        const auto share = [](long long part, long long whole) { return whole > 0 ? Json(static_cast<double>(part) / whole) : Json(nullptr); };
        Json calls = Json::object();
        for (int call = AlertCall; call < FirstCall + CALL_COUNT; ++call) {
            const Count& count = made[static_cast<std::size_t>(call)];
            const std::string name = call == AlertCall ? "alert" : "call_" + std::to_string(call - FirstCall + 1);
            Json entry = {{"made_with_hunter", share(count.with, threatened)}, {"made_without", share(count.without, calm)}};
            if (call >= FirstCall) {
                const auto at = static_cast<std::size_t>(call - FirstCall);
                entry["hunter_in_sight"] = {{"heard", threat_heard[at].heard}, {"fled_having_heard", share(threat_heard[at].acted, threat_heard[at].heard)},
                                            {"fled_having_heard_kin", share(threat_heard_kin[at].acted, threat_heard_kin[at].heard)}};
                entry["no_hunter"] = {{"heard", calm_heard[at].heard}, {"moved_having_heard", share(calm_heard[at].acted, calm_heard[at].heard)}};
                const auto& helped = world.call_payoffs()[static_cast<std::size_t>(species)][at];  // since the world began, or was loaded
                entry["helped"] = {{"escapes", helped[0]}, {"meals", helped[1]}, {"understood", helped[2]}};
            }
            calls[name] = entry;
        }
        const auto information = [](const auto& table) {  // the bits shared, the samples, and the bits chance alone gives so few
            if (table.empty()) return Json{{"bits", nullptr}, {"by_chance", 0.0}, {"samples", 0}};
            long long total = 0;
            std::vector<double> rows, columns(table[0].size(), 0.0);
            for (const auto& row : table) {
                double sum = 0;
                for (std::size_t at = 0; at < row.size(); ++at) { sum += static_cast<double>(row[at]); columns[at] += static_cast<double>(row[at]); }
                rows.push_back(sum);
                total += static_cast<long long>(sum);
            }
            double bits = 0;
            for (std::size_t r = 0; r < table.size(); ++r) {
                for (std::size_t c = 0; c < table[r].size(); ++c) {
                    const double n = static_cast<double>(table[r][c]);
                    if (n > 0) bits += n / total * std::log2(n * total / (rows[r] * columns[c]));
                }
            }
            const auto used = [](const std::vector<double>& sums) { return static_cast<double>(std::count_if(sums.begin(), sums.end(), [](double s) { return s > 0; })); };
            const double chance = total > 0 ? std::max(0.0, used(rows) - 1) * std::max(0.0, used(columns) - 1) / (2.0 * total * std::log(2.0)) : 0.0;
            return Json{{"bits", total > 0 ? Json(bits) : Json(nullptr)}, {"by_chance", chance}, {"samples", total}};
        };
        result[std::string(species_name(species))] = {
            {"call_tells_situation", information(said)}, {"heard_call_tells_action", information(answered)},
            {"whole_call_tells_situation", information(said_whole)}, {"ending_tells_situation", information(said_ending)},
            {"heard_whole_call_tells_action", information(answered_whole)}, {"heard_ending_tells_action", information(answered_ending)},
            {"after_ending", [&] {  // what listeners did after each ending, as shares: fled, moved, rested, other
                 Json endings = Json::object();
                 for (std::size_t row = 0; row < answered_ending.size(); ++row) {
                     long long heard = 0;
                     for (const long long count : answered_ending[row]) heard += count;
                     if (!heard) continue;
                     endings[row == 0 ? std::string("single") : "ends_" + std::to_string(row)] = {
                         {"heard", heard}, {"fled", static_cast<double>(answered_ending[row][0]) / heard}, {"moved", static_cast<double>(answered_ending[row][1]) / heard},
                         {"rested", static_cast<double>(answered_ending[row][2]) / heard}, {"other", static_cast<double>(answered_ending[row][3]) / heard}};
                 }
                 return endings;
             }()},
            {"heard_own_kind", {{"tells_action", information(answered_kin)}, {"hunter_in_sight", fled_kin.heard}, {"fled", share(fled_kin.acted, fled_kin.heard)}}},
            {"heard_other_kinds", {{"tells_action", information(answered_others)}, {"hunter_in_sight", fled_others.heard}, {"fled", share(fled_others.acted, fled_others.heard)}}},
            {"choices", threatened + calm}, {"with_hunter", threatened}, {"calls", calls},
            {"fled_hearing_nothing", share(threat_none.acted, threat_none.heard)}, {"moved_hearing_nothing", share(calm_none.acted, calm_none.heard)},
            // Of the calls of its own kind heard as it chose: how often the caller had a hunter or food in sight, and how
            // often the hearer did not (news), the hunter one also without an alarm of its own, the food one also hungry.
            {"news", {{"heard", news.heard}, {"caller_saw_hunter", share(news.caller_hunter, news.heard)},
                      {"hunter_news", share(news.hunter_news, news.heard)}, {"hunter_news_but_alarmed", share(news.hunter_news_alarmed, news.heard)},
                      {"caller_saw_food", share(news.caller_food, news.heard)}, {"food_news", share(news.food_news, news.heard)},
                      {"food_news_to_the_hungry", share(news.food_news_hungry, news.heard)}}},
            // Of those that heard any call: how many callers of their kind were in reach, and how often at least one of
            // them had hunter news, or food news for a hungry one, whichever call was heeded (the most calls could carry).
            {"news_ceiling", {{"listeners", ceiling.listeners},
                              {"callers_in_reach_mean", ceiling.listeners > 0 ? Json(static_cast<double>(ceiling.callers_in_reach) / ceiling.listeners) : Json(nullptr)},
                              {"any_hunter_news", share(ceiling.any_hunter_news, ceiling.listeners)},
                              {"any_food_news_to_the_hungry", share(ceiling.any_food_news_hungry, ceiling.listeners)},
                              {"any_news", share(ceiling.any_news, ceiling.listeners)}}}};
    }
    return {{"turn", world.turn()}, {"calls", result}};
}

Json Probe::tellings(Simulation& world) const {
    // Each call made as animals last chose, one row each: its maker, species (0 plant .. 3 predator), first sound (0-4, or
    // -1 the alert), second and third (-1 none), the thing that most surprised it (an index of OUTSIDE_SENSES, -1 none),
    // what it did (an action), and 1 if it told in surprise (its itch lifting it). A reading only, to gather over turns.
    Json rows = Json::array();
    for (const Bitzkey* agent : world.living()) {
        if (agent->last_call < AlertCall || agent->call_turn < world.turn() - 1) continue;
        rows.push_back({agent->identifier, static_cast<int>(agent->species), agent->last_call == AlertCall ? -1 : agent->last_call - FirstCall,
                        agent->last_sounds[0], agent->last_sounds[1], agent->startled, agent->last_choice,
                        agent->named >= 0 && agent->named_turn == agent->call_turn ? 1 : 0});
    }
    return {{"turn", world.turn()}, {"columns", {"id", "species", "first", "second", "third", "startled", "did", "told"}}, {"calls", rows}};
}

Json Probe::intent(Simulation& world, bool start, bool stop) {
    if (start) {
        world.gather_intent(true);
        intent_since_ = world.turn();
    }
    if (stop) world.gather_intent(false);
    const auto group = [](const Simulation::IntentTally& tally) {
        double chance = 0.0;  // as often as each intent came, times as often as each deed was done, among these
        Json done = Json::object();
        for (int wish = 0; wish < WISHES; ++wish) {
            const auto at = static_cast<std::size_t>(wish);
            done[std::string(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5))] = tally.done[at];
            if (tally.hearers > 0) chance += static_cast<double>(tally.intended[at]) * static_cast<double>(tally.done[at]) / (static_cast<double>(tally.hearers) * static_cast<double>(tally.hearers));
        }
        const double met = tally.hearers > 0 ? static_cast<double>(tally.met) / static_cast<double>(tally.hearers) : 0.0;
        return Json{{"count", tally.hearers}, {"met", tally.hearers > 0 ? Json(met) : Json(nullptr)},
                    {"standard_error", tally.hearers > 0 ? Json(std::sqrt(met * (1 - met) / static_cast<double>(tally.hearers))) : Json(nullptr)},
                    {"by_chance", tally.hearers > 0 ? Json(chance) : Json(nullptr)}, {"done", done}};
    };
    Json species_json = Json::object();
    for (std::size_t species = 1; species < 4; ++species) {
        const Simulation::IntentWindow& window = world.intent_window()[species];
        Json intended = Json::object();
        for (int wish = 0; wish < WISHES; ++wish) intended[std::string(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5))] = window.heard.intended[static_cast<std::size_t>(wish)];
        Json entry = {{"hearers", group(window.heard)}, {"bystanders_unheard", group(window.unheard)},
                      {"bystanders_heard_another", group(window.other)}, {"intended", intended}};
        // By the caller's first sound: what its hearers did against bystanders who heard another's call, and for each
        // intent, how often each did it (met) and the difference (lift, hearers less bystanders).
        Json by_sound = Json::object();
        for (int sound = 0; sound < CALL_COUNT; ++sound) {
            const Simulation::IntentTally& heard = window.heard_by_sound[static_cast<std::size_t>(sound)];
            const Simulation::IntentTally& other = window.other_by_sound[static_cast<std::size_t>(sound)];
            if (heard.hearers == 0) continue;
            Json by_intent = Json::object();
            for (int wish = 0; wish < WISHES; ++wish) {
                const auto at = static_cast<std::size_t>(wish);
                if (heard.intended[at] == 0) continue;
                const double heard_met = static_cast<double>(heard.met_by[at]) / static_cast<double>(heard.intended[at]);
                Json row = {{"hearers", heard.intended[at]}, {"hearers_met", heard_met}, {"bystanders", other.intended[at]}};
                if (other.intended[at] > 0) {
                    const double other_met = static_cast<double>(other.met_by[at]) / static_cast<double>(other.intended[at]);
                    row["bystanders_met"] = other_met;
                    row["lift"] = heard_met - other_met;
                }
                by_intent[std::string(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5))] = row;
            }
            by_sound["call_" + std::to_string(sound + 1)] = {{"hearers", group(heard)}, {"bystanders_heard_another", group(other)}, {"by_intent", by_intent}};
        }
        entry["by_sound"] = by_sound;
        // By distance from the caller as they chose: hearers against bystanders who heard another's call at the same
        // distance; and, over the bands both reach, the lift in doing the intent and in each deed, weighed by hearers.
        constexpr std::array<const char*, 5> BANDS = {"within_1", "within_2", "within_4", "within_8", "beyond_8"};
        Json by_distance = Json::object();
        double weight = 0.0, matched = 0.0;
        std::array<double, WISHES> matched_deeds{};
        for (std::size_t band = 0; band < BANDS.size(); ++band) {
            const Simulation::IntentTally& heard = window.heard_by_band[band];
            const Simulation::IntentTally& other = window.other_by_band[band];
            if (heard.hearers == 0 && other.hearers == 0) continue;
            Json row = {{"hearers", group(heard)}, {"bystanders_heard_another", group(other)}};
            if (heard.hearers > 0 && other.hearers > 0) {
                const double lift = static_cast<double>(heard.met) / static_cast<double>(heard.hearers) - static_cast<double>(other.met) / static_cast<double>(other.hearers);
                row["lift"] = lift;
                const double w = static_cast<double>(heard.hearers);
                weight += w;
                matched += w * lift;
                for (int wish = 0; wish < WISHES; ++wish) {
                    const auto at = static_cast<std::size_t>(wish);
                    matched_deeds[at] += w * (static_cast<double>(heard.done[at]) / static_cast<double>(heard.hearers) - static_cast<double>(other.done[at]) / static_cast<double>(other.hearers));
                }
            }
            by_distance[BANDS[band]] = row;
        }
        entry["by_distance"] = by_distance;
        if (weight > 0) {
            Json deeds = Json::object();
            for (int wish = 0; wish < WISHES; ++wish) deeds[std::string(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5))] = matched_deeds[static_cast<std::size_t>(wish)] / weight;
            entry["distance_matched"] = {{"lift", matched / weight}, {"deeds", deeds}, {"hearers_matched", weight}};
        }
        // The same matching within those who saw a hunter as they chose, and those who saw none: if a call's pull
        // were only a shared danger, it would vanish among hearers and bystanders who alike saw (or missed) a hunter.
        const auto match = [&](const std::array<Simulation::IntentTally, 5>& heard_bands, const std::array<Simulation::IntentTally, 5>& other_bands) {
            double w_sum = 0.0, lift_sum = 0.0;
            long long hearers = 0, bystanders = 0;
            std::array<double, WISHES> deed_sum{};
            for (std::size_t band = 0; band < heard_bands.size(); ++band) {
                const Simulation::IntentTally& heard = heard_bands[band];
                const Simulation::IntentTally& other = other_bands[band];
                hearers += heard.hearers;
                bystanders += other.hearers;
                if (heard.hearers == 0 || other.hearers == 0) continue;
                const double w = static_cast<double>(heard.hearers);
                w_sum += w;
                lift_sum += w * (static_cast<double>(heard.met) / static_cast<double>(heard.hearers) - static_cast<double>(other.met) / static_cast<double>(other.hearers));
                for (int wish = 0; wish < WISHES; ++wish) {
                    const auto at = static_cast<std::size_t>(wish);
                    deed_sum[at] += w * (static_cast<double>(heard.done[at]) / static_cast<double>(heard.hearers) - static_cast<double>(other.done[at]) / static_cast<double>(other.hearers));
                }
            }
            Json row = {{"hearers", hearers}, {"bystanders_heard_another", bystanders}};
            if (w_sum > 0) {
                Json deeds = Json::object();
                for (int wish = 0; wish < WISHES; ++wish) deeds[std::string(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5))] = deed_sum[static_cast<std::size_t>(wish)] / w_sum;
                row["distance_matched"] = {{"lift", lift_sum / w_sum}, {"deeds", deeds}, {"hearers_matched", w_sum}};
            }
            return row;
        };
        entry["by_hunter"] = {{"hunter_in_sight", match(window.heard_by_hunter[1], window.other_by_hunter[1])},
                              {"no_hunter", match(window.heard_by_hunter[0], window.other_by_hunter[0])}};
        if (window.heard.hearers > 0 && window.unheard.hearers > 0) {
            entry["lift_over_unheard"] = static_cast<double>(window.heard.met) / static_cast<double>(window.heard.hearers) -
                                         static_cast<double>(window.unheard.met) / static_cast<double>(window.unheard.hearers);
        }
        species_json[std::string(species_name(static_cast<Species>(species)))] = entry;
    }
    return {{"gathering", world.gathering_intent()}, {"since", intent_since_}, {"turn", world.turn()}, {"species", species_json}};
}

Json Probe::informed(Simulation& world, bool start, bool stop) {
    std::lock_guard lock(informed_mutex_);
    if (start) {
        informing_ = true;
        informed_since_ = world.turn();
        informed_turn_ = -1;
        informed_last_.clear();
        for (auto& species : informed_)
            for (auto& bin : species)
                for (Tally& tally : bin) tally = {};
    }
    if (stop) informing_ = false;
    // Per species: the mean fall in surprise for the told and the untold, and the told's fall beyond the untold's at the
    // same surprise (each bin weighted by its told), with its standard error. Positive: hearing a telling helped.
    static const char* NAMES[] = {"plant", "grazer", "omnivore", "predator"};
    Json result = Json::object();
    for (int species = 1; species <= 3; ++species) {
        long long told = 0, untold = 0;
        double told_drop = 0, untold_drop = 0, beyond = 0, variance = 0;
        Json bins = Json::array();
        for (int bin = 0; bin < INFORMED_BINS; ++bin) {
            const Tally& t = informed_[species][bin][1];
            const Tally& u = informed_[species][bin][0];
            told += t.n;
            untold += u.n;
            told_drop += t.drop;
            untold_drop += u.drop;
            if (t.n > 0) bins.push_back({{"from", bin * 0.025}, {"told", t.n}, {"told_fall", t.drop / t.n}, {"untold", u.n},
                                         {"untold_fall", u.n ? u.drop / u.n : 0.0}});
            if (t.n < 2 || u.n < 2) continue;
            const double mt = t.drop / t.n, mu = u.drop / u.n;
            const double vt = std::max(0.0, t.drop2 / t.n - mt * mt) / (t.n - 1), vu = std::max(0.0, u.drop2 / u.n - mu * mu) / (u.n - 1);
            beyond += t.n * (mt - mu);
            variance += static_cast<double>(t.n) * t.n * (vt + vu);
        }
        long long matched = 0;
        for (int bin = 0; bin < INFORMED_BINS; ++bin)
            if (informed_[species][bin][1].n >= 2 && informed_[species][bin][0].n >= 2) matched += informed_[species][bin][1].n;
        result[NAMES[species]] = {
            {"told", told}, {"untold", untold},
            {"told_fall", told ? told_drop / told : 0.0}, {"untold_fall", untold ? untold_drop / untold : 0.0},
            {"fall_beyond_untold", matched ? beyond / matched : 0.0},
            {"standard_error", matched ? std::sqrt(variance) / matched : 0.0},
            {"bins", bins}};
    }
    return {{"turn", world.turn()}, {"gathering", informing_}, {"since", informed_since_}, {"species", result}};
}

Json Probe::eavesdrop(Simulation& world) const {
    // For each hunting kind, this turn's choices: of those that heard another kind's call (the loudest such sound, by the
    // senses it chose by), how many then went or walked towards it, away from it, or across, hunted, or did something else;
    // and of those that heard no call at all, how many moved (any way) or hunted. A reading only: nothing is taught.
    Json result = Json::object();
    for (const Species species : {Species::Predator, Species::Omnivore}) {
        long long heard = 0, toward = 0, away = 0, across = 0, hunted = 0, other = 0;
        long long quiet = 0, quiet_moved = 0, quiet_hunted = 0;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species || !agent->has_last_senses || agent->last_forced) continue;
            const Senses& senses = agent->last_senses;
            int loudest = -1;
            bool any = false;
            for (int call = FirstCall; call < CALL_OPTIONS; ++call) {
                const double loud = senses[static_cast<std::size_t>(heard_sense(call, HeardLoudness))];
                if (loud <= 0) continue;
                any = true;
                if (senses[static_cast<std::size_t>(heard_sense(call, HeardKin))] > 0) continue;
                if (loudest < 0 || loud > senses[static_cast<std::size_t>(heard_sense(loudest, HeardLoudness))]) loudest = call;
            }
            const int choice = agent->last_choice;
            const bool moved = choice >= GoNorth && choice <= WalkWest;
            if (loudest < 0) {
                if (any) continue;  // heard only its own kind
                ++quiet;
                quiet_moved += moved;
                quiet_hunted += choice == Hunt;
                continue;
            }
            ++heard;
            const double east = senses[static_cast<std::size_t>(heard_sense(loudest, HeardEast))];
            const double south = senses[static_cast<std::size_t>(heard_sense(loudest, HeardSouth))];
            int to = -1, from = -1;  // the way towards it and away, by its larger bearing
            if (std::abs(east) >= std::abs(south)) { to = east > 0 ? GoEast : GoWest; from = east > 0 ? GoWest : GoEast; }
            else { to = south > 0 ? GoSouth : GoNorth; from = south > 0 ? GoNorth : GoSouth; }
            const auto as_go = [](int action) { return action >= WalkNorth && action <= WalkWest ? action - (WalkNorth - GoNorth) : action; };
            if (choice == Hunt) ++hunted;
            else if (!moved) ++other;
            else if (as_go(choice) == to) ++toward;
            else if (as_go(choice) == from) ++away;
            else ++across;
        }
        result[std::string(species_name(species))] = {
            {"heard_other_kind", {{"count", heard}, {"toward", toward}, {"away", away}, {"across", across}, {"hunted", hunted}, {"other", other}}},
            {"heard_nothing", {{"count", quiet}, {"moved", quiet_moved}, {"hunted", quiet_hunted}}}};
    }
    return {{"turn", world.turn()}, {"species", result}};
}

// Terrain (see TERRAIN_RIDGES): the share of the land that is ridge and thicket, and the caves; windfalls (see
// WINDFALL_DAYS) dropped, lying, and of those gone, the share anyone ate from, eaters each, and the share of eaters that
// came by a told place; and places told (see TOLD_MEMORY), and of them, windfalls.
// How told places ended (see Simulation::FollowTally), as shares of those ended.
static Json followed(const Simulation::FollowTally& tally) {
    const auto share = [](long long part, long long whole) { return whole > 0 ? static_cast<double>(part) / static_cast<double>(whole) : 0.0; };
    return {{"ended", tally.ended}, {"arrived_share", share(tally.arrived, tally.ended)}, {"pile_gone_first_share", share(tally.gone_first, tally.ended)},
            {"forgot_share", share(tally.lapsed, tally.ended)}, {"told_elsewhere_share", share(tally.replaced, tally.ended)},
            {"died_share", share(tally.died, tally.ended)}, {"came_nearer_share", share(tally.came_nearer, tally.ended)},
            {"mean_steps_when_told", share(tally.from_steps, tally.ended)}, {"mean_nearest_steps", share(tally.closest_steps, tally.ended)},
            {"windfalls", {{"ended", tally.windfall_ended}, {"arrived_share", share(tally.windfall_arrived, tally.windfall_ended)},
                           {"came_nearer_share", share(tally.windfall_came_nearer, tally.windfall_ended)}}}};
}

Json Probe::terrain(Simulation& world) const {
    long long land = 0, ridges = 0, thickets = 0, caves = 0;
    for (int y = 0; y < world.height(); ++y) {
        for (int x = 0; x < world.width(); ++x) {
            if (world.sea(x, y)) continue;
            ++land;
            ridges += world.ridge_at(x, y);
            thickets += world.thicket_at(x, y);
            caves += world.ridge_at(x, y) && world.shelter_at(x, y);
        }
    }
    const Simulation::WindfallTally& tally = world.windfall_tally();
    const auto share = [](double part, double whole) { return whole > 0 ? part / whole : 0.0; };
    return {{"turn", world.turn()}, {"land", land}, {"ridge_share", share(static_cast<double>(ridges), static_cast<double>(land))},
            {"thicket_share", share(static_cast<double>(thickets), static_cast<double>(land))}, {"caves", caves}, {"line_of_sight", LINE_OF_SIGHT},
            {"windfalls", {{"made", tally.made}, {"lying", world.windfalls_lying()}, {"gone", tally.gone},
                           {"found_share", share(static_cast<double>(tally.found), static_cast<double>(tally.gone))},
                           {"eaters_per_found", share(static_cast<double>(tally.eaters), static_cast<double>(tally.found))},
                           {"told_eaters_share", share(static_cast<double>(tally.told_eaters), static_cast<double>(tally.eaters))}}},
            {"told", {{"places", tally.told}, {"of_windfalls", tally.told_of_windfalls}, {"followed", followed(world.follow_tally())}}}};
}

namespace {
Json disaster_json(const Simulation::Disaster& d) {
    Json out{{"kind", d.kind}, {"turn", d.turn}, {"by_chance", d.chance}, {"animals_lost", d.lost}};
    if (d.kind == "crevasse") {
        out["x"] = d.x;
        out["y"] = d.y;
        out["rows"] = d.length;
        out["squares"] = d.squares;
        out["plants_lost"] = d.plants;
    } else {
        out["share"] = d.share;
        out[d.kind == "drought" ? "plants_withered" : "plants_uprooted"] = d.plants;
        if (d.kind == "tremor") out["squares_closed"] = d.closed;
    }
    return out;
}
}  // namespace

Json Probe::disasters(Simulation& world) const {
    long long crevasse = 0, river = 0;
    for (int y = 0; y < world.height() && world.rift_squares() > 0; ++y) {
        for (int x = 0; x < world.width(); ++x) {
            crevasse += world.crevasse_at(x, y);
            river += world.river_at(x, y);
        }
    }
    Json log = Json::array();
    for (const Simulation::Disaster& d : world.disasters()) log.push_back(disaster_json(d));
    return {{"turn", world.turn()}, {"year_length", YEAR_LENGTH},
            {"drought", {{"now", world.in_drought()}, {"ends", world.in_drought() ? Json(world.drought_ends()) : Json(nullptr)}, {"plants_still_doomed", world.drought_doomed()}}},
            {"crevasse_squares", crevasse}, {"river_squares", river},
            {"chance_years", {{"drought", DROUGHT_YEARS}, {"crevasse", CREVASSE_YEARS}, {"tremor", TREMOR_YEARS}}},
            {"disasters", std::move(log)}};
}

Json Probe::start_disaster(Simulation& world, const Json& asked) const {
    if (!asked.is_object() || !asked.contains("kind") || !asked["kind"].is_string())
        throw std::invalid_argument("expected {\"kind\": \"drought\"|\"crevasse\"|\"tremor\", ...}");
    const std::string kind = asked["kind"].get<std::string>();
    const auto number = [&](const char* name) -> std::optional<double> {
        if (!asked.contains(name) || asked[name].is_null()) return std::nullopt;
        if (!asked[name].is_number()) throw std::invalid_argument(std::string(name) + " must be a number");
        return asked[name].get<double>();
    };
    const auto whole = [&](const char* name) -> std::optional<int> {
        const auto value = number(name);
        return value ? std::optional<int>(static_cast<int>(std::lround(*value))) : std::nullopt;
    };
    const Simulation::Disaster* begun = nullptr;
    if (kind == "drought") begun = &world.start_drought(number("share"));
    else if (kind == "crevasse") begun = &world.open_crevasse(whole("x"), whole("y"), whole("length"));
    else if (kind == "tremor") begun = &world.tremor(number("share"));
    else throw std::invalid_argument("kind must be drought, crevasse or tremor");
    return {{"begun", disaster_json(*begun)}};
}

namespace {
// A mean against nothing: how many, the mean, and how many standard errors from 0 it lies (z).
// Its schema where its focus moved (see FocusShiftTally): the moves, the share its schema foresaw, the moves it foresaw,
// and the share of those that came. Repeating can't score. The control: the share of moves the schema of another of its
// kind, paired by chance, foresaw; above it, the schema knows its own focus, not only where its kind's goes.
// Hits on real moves and calls that came true, joined: 2PR/(P+R), null with nothing to judge.
Json f1(long long hit, long long moves, long long right, long long calls) {
    if (moves == 0 || calls == 0) return nullptr;
    const double recall = static_cast<double>(hit) / moves, precision = static_cast<double>(right) / calls;
    return recall + precision > 0 ? 2 * recall * precision / (recall + precision) : 0.0;
}
Json shift_json(const Simulation::FocusShiftTally::ByIntellect& s) {
    const auto share = [](long long part, long long whole) { return whole > 0 ? static_cast<double>(part) / static_cast<double>(whole) : 0.0; };
    return Json{{"shifts", s.shifts}, {"shift_foreseen", share(s.shift_foreseen, s.shifts)},
                {"predicted", s.predicted}, {"predicted_right", share(s.predicted_right, s.predicted)},
                {"control_foreseen", share(s.control_foreseen, s.control_shifts)},
                {"control_predicted_right", share(s.control_predicted_right, s.control_predicted)},
                {"fair", f1(s.shift_foreseen, s.shifts, s.predicted_right, s.predicted)},
                {"control_fair", f1(s.control_foreseen, s.control_shifts, s.control_predicted_right, s.control_predicted)}};
}
Json moments_json(const Simulation::Moments& m) {
    const double n = static_cast<double>(m.n);
    const double mean = n > 0 ? m.sum / n : 0.0;
    const double spread = n > 1 ? std::sqrt(std::max(0.0, (m.sq - n * mean * mean) / (n - 1))) : 0.0;
    return {{"judged", m.n}, {"mean", mean}, {"z", spread > 0 ? mean / (spread / std::sqrt(n)) : 0.0}};
}
// How two go together: how many, their correlation r, and Fisher's z for it against none.
Json paired_json(const Simulation::Paired& p) {
    const double n = static_cast<double>(p.n);
    double r = 0.0;
    if (n > 1) {
        const double vx = p.xx - p.x * p.x / n, vy = p.yy - p.y * p.y / n;
        if (vx > 0 && vy > 0) r = std::clamp((p.xy - p.x * p.y / n) / std::sqrt(vx * vy), -0.999999, 0.999999);
    }
    return {{"n", p.n}, {"r", r}, {"z", n > 3 ? std::atanh(r) * std::sqrt(n - 3) : 0.0}, {"mean_x", n > 0 ? p.x / n : 0.0},
            {"mean_y", n > 0 ? p.y / n : 0.0}};
}
}  // namespace

Json Probe::self_model(Simulation& world) const {
    // Nothing here is rewarded or steered: each reading is of what the animals' brains already do, against a control.
    Json result = {{"turn", world.turn()}};
    world.sync_brains();  // every brain as it now is, for the weights shared by self and other
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        const Simulation::SelfTally& got = world.self_tally()[static_cast<std::size_t>(species)];
        Json out = Json::object();
        // Self and other in the same weights (stage 3): of each living brain, how alike (cosine) the output foreseeing
        // each bit of its own choice is to the one foreseeing the same bit of another's, against a different bit's.
        {
            const auto cosine = [](const std::vector<double>& a, const std::vector<double>& b) {
                double ab = 0.0, aa = 0.0, bb = 0.0;
                for (std::size_t at = 0; at < a.size() && at < b.size(); ++at) ab += a[at] * b[at], aa += a[at] * a[at], bb += b[at] * b[at];
                return aa > 0 && bb > 0 ? ab / std::sqrt(aa * bb) : 0.0;
            };
            Simulation::Moments matched, unmatched;
            for (const Bitzkey* agent : world.living()) {
                if (agent->species != species || !agent->brain) continue;
                const auto& rows = agent->brain->output_weights;
                for (int bit = 0; bit < IMAGINED_BITS; ++bit) {
                    matched.add(cosine(rows[static_cast<std::size_t>(OWN_CHOICE + bit)], rows[static_cast<std::size_t>(OTHER_CHOICE + bit)]));
                    unmatched.add(cosine(rows[static_cast<std::size_t>(OWN_CHOICE + bit)], rows[static_cast<std::size_t>(OTHER_CHOICE + (bit + 1) % IMAGINED_BITS)]));
                }
            }
            out["self_other_weights"] = {{"same_bit", moments_json(matched)}, {"other_bit", moments_json(unmatched)}};
        }
        // M1: does its foresight of its own state know what its own deeds do? Error foreseeing with another option
        // pictured (or none), less the error with the choice it made pictured: above 0, its own deed told it more.
        out["agency"] = {{"vs_other_option", moments_json(got.agency_other)}, {"vs_nothing_pictured", moments_json(got.agency_plain)}};
        // M3: its surprise last turn against what it did next (r above 0: the more surprised, the more it did that).
        out["surprise_and"] = {{"rested", paired_json(got.surprise_acts[0])}, {"attended", paired_json(got.surprise_acts[1])},
                               {"learnt", paired_json(got.surprise_acts[2])}, {"odds_spread", paired_json(got.surprise_acts[3])}};
        // M2: how far hearing moved its choice (against thinking again deaf), its own whisper heard (inner) against a call
        // of its kind (outer), by the first sound, and in all.
        {
            Json voice = Json::object();
            Simulation::Moments inner_all, outer_all;
            for (int sound = 0; sound < CALL_COUNT; ++sound) {
                const auto& inner = got.inner_moved[static_cast<std::size_t>(sound)];
                const auto& outer = got.outer_moved[static_cast<std::size_t>(sound)];
                voice["sound_" + std::to_string(sound + 1)] = {{"inner", moments_json(inner)}, {"outer", moments_json(outer)}};
                inner_all.n += inner.n, inner_all.sum += inner.sum, inner_all.sq += inner.sq;
                outer_all.n += outer.n, outer_all.sum += outer.sum, outer_all.sq += outer.sq;
            }
            voice["all"] = {{"inner", moments_json(inner_all)}, {"outer", moments_json(outer_all)}};
            out["own_voice"] = std::move(voice);
        }
        // Foreseeing a choice, its own or the nearest it knows' (stages 1 and 3): of the bits of the choice's number, the
        // share right (chance a half); the choice exactly; and, the control, how often the choice was the one before it.
        const auto guesses = [](const Simulation::SelfTally::Guesses& g) {
            const double n = static_cast<double>(g.judged);
            return Json{{"judged", g.judged}, {"bits_right", n > 0 ? g.bits / (n * IMAGINED_BITS) : 0.0},
                        {"exact", n > 0 ? g.exact / n : 0.0}, {"same_as_before", n > 0 ? g.repeated / n : 0.0}};
        };
        out["own_choice"] = guesses(got.own);
        out["other_choice"] = guesses(got.other);
        // Felt certainty (stage 2): how surprised it foresaw it would be, against how surprised it was; the control, against
        // another's surprise. And, as for surprise, what it then did by how unsure it was.
        out["certainty"] = {{"foreseen_vs_felt", paired_json(got.certainty)}, {"control", paired_json(got.certainty_control)}};
        {  // how unsure it foresaw it would be, against what it then did (r above 0: the more unsure, the more it did that);
           // in all its choices, and only when calm, so that knowing it doesn't know is told from having just been startled
            const Simulation::UnsureTally& unsure = world.unsure_tally()[static_cast<std::size_t>(species)];
            const auto acts = [](const std::array<Simulation::Paired, 5>& a) {
                return Json{{"rested", paired_json(a[0])}, {"attended", paired_json(a[1])}, {"learnt", paired_json(a[2])},
                            {"odds_spread", paired_json(a[3])}, {"fled", paired_json(a[4])}};
            };
            out["unsure_and"] = {{"all", acts(unsure.acts)}, {"when_calm", acts(unsure.calm)}};
        }
        // Its focus (stage 4): how often it turned to each kind, and its schema, its foresight of its focus: how often its
        // likeliest was the focus it took, against the focus being the one it took before.
        {
            long long focused = 0;
            for (const long long count : got.focus) focused += count;
            const char* kinds[FOCUS_KINDS] = {"danger", "food", "company", "things"};
            Json share = Json::object();
            for (int kind = 0; kind < FOCUS_KINDS; ++kind)
                share[kinds[kind]] = focused > 0 ? static_cast<double>(got.focus[static_cast<std::size_t>(kind)]) / static_cast<double>(focused) : 0.0;
            const double n = static_cast<double>(got.schema.judged);
            // Its brain's value of each kind before tiring, its tiredness of each, and how often each was valued highest
            // (see FocusValueTally).
            const auto& valued = world.focus_value_tally()[static_cast<std::size_t>(species)];
            Json value = Json::object(), tired = Json::object(), top = Json::object();
            const double v = static_cast<double>(valued.turns);
            for (std::size_t kind = 0; kind < 4; ++kind) {
                value[kinds[kind]] = v > 0 ? valued.value[kind] / v : 0.0;
                tired[kinds[kind]] = v > 0 ? valued.tired[kind] / v : 0.0;
                top[kinds[kind]] = v > 0 ? static_cast<double>(valued.top[kind]) / v : 0.0;
            }
            out["focus_values"] = {{"turns", valued.turns}, {"value", value}, {"tired", tired}, {"top", top}};
            // The gauge, scored on moves as the schema is (see GaugeTally): above it, the schema knows more than the gauge.
            const auto& gauge = world.gauge_tally()[static_cast<std::size_t>(species)];
            const auto part = [](long long of, long long whole) { return whole > 0 ? static_cast<double>(of) / static_cast<double>(whole) : 0.0; };
            out["focus_gauge"] = {{"shifts", gauge.shifts}, {"shift_foreseen", part(gauge.shift_foreseen, gauge.shifts)},
                                  {"predicted", gauge.predicted}, {"predicted_right", part(gauge.predicted_right, gauge.predicted)},
                                  {"fair", f1(gauge.shift_foreseen, gauge.shifts, gauge.predicted_right, gauge.predicted)}};
            const auto& capture = world.capture_tally()[static_cast<std::size_t>(species)];  // see CAPTURE_RATE
            out["capture"] = {{"turns", capture.turns}, {"held", part(capture.held, capture.turns)},
                              {"taken", part(capture.taken, capture.turns)}, {"resisted", part(capture.resisted, capture.turns)},
                              {"takings_judged", capture.judged_takings},
                              {"takings_schema_right", part(capture.schema_right, capture.judged_takings)},
                              {"takings_gauge_right", part(capture.gauge_right, capture.judged_takings)},
                              {"own_moves_judged", capture.judged_own},
                              {"own_schema_right", part(capture.own_schema_right, capture.judged_own)},
                              {"own_gauge_right", part(capture.own_gauge_right, capture.judged_own)}};
            out["focus"] = {{"turns", focused}, {"share", share},
                            {"schema", {{"judged", got.schema.judged}, {"right", n > 0 ? got.schema.exact / n : 0.0},
                                        {"same_as_before", n > 0 ? got.schema.repeated / n : 0.0},
                                        {"on_moves", [&] {
                                             Simulation::FocusShiftTally::ByIntellect all;
                                             for (const auto& s : world.focus_shift_tally()[static_cast<std::size_t>(species)].by)
                                                 all.shifts += s.shifts, all.shift_foreseen += s.shift_foreseen, all.predicted += s.predicted,
                                                     all.predicted_right += s.predicted_right, all.control_shifts += s.control_shifts,
                                                     all.control_foreseen += s.control_foreseen, all.control_predicted += s.control_predicted,
                                                     all.control_predicted_right += s.control_predicted_right;
                                             return shift_json(all);
                                         }()}}}};
        }
        result[std::string(species_name(species))] = std::move(out);
    }
    return result;
}

namespace {
// Gaze (see GAZE_SENSE, GazeTally): as the striker, blows, the share the struck saw coming, and the share that missed for
// it; as the watched, a hunter's gaze on it or elsewhere and the share it fled of each; and its foresight of the gazer's
// focus, right against the control (the focus it saw that one on, said again).
Json gaze_json(const Simulation::GazeTally::ByIntellect& g) {
    const auto share = [](long long part, long long whole) -> Json { return whole > 0 ? Json(static_cast<double>(part) / whole) : Json(nullptr); };
    return {{"strikes", g.strikes}, {"seen_coming", share(g.strikes_seen, g.strikes)}, {"missed_when_seen", share(g.warned_misses, g.strikes_seen)},
            {"hunter_gazing", g.hunter_gazing}, {"fled_when_gazed", share(g.fled_gazing, g.hunter_gazing)},
            {"hunter_not_gazing", g.hunter_not_gazing}, {"fled_when_not_gazed", share(g.fled_not_gazing, g.hunter_not_gazing)},
            {"other_focus", {{"judged", g.other_judged}, {"right", share(g.other_right, g.other_judged)},
                             {"same_as_seen", share(g.other_same_as_seen, g.other_judged)}}},
            {"reflections", g.reflections}, {"fled_reflection_gazing", share(g.reflection_fled, g.reflection_gazing)},
            {"reflection_focus", {{"judged", g.reflection_judged}, {"right", share(g.reflection_right, g.reflection_judged)},
                                  {"same_as_seen", share(g.reflection_same, g.reflection_judged)}}}};
}
}  // namespace

Json Probe::gaze(Simulation& world) const {
    // Gaze, body language (the user's design; see GAZE_SENSE): by species, all and by inborn intellect. A falling
    // seen_coming means strikers learn to hide their gaze; fled_when_gazed above fled_when_not_gazed means the watched read
    // it; other_focus right above same_as_seen means it foresees another's attention, not only repeats what it saw.
    Json out = {{"turn", world.turn()}, {"gaze_sense", GAZE_SENSE}, {"gaze_range", GAZE_RANGE}, {"gaze_warning", GAZE_WARNING},
                {"other_focus_foresight", OTHER_FOCUS_FORESIGHT}};
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        const auto& tally = world.gaze_tally()[static_cast<std::size_t>(species)];
        Simulation::GazeTally::ByIntellect all;
        Json rows = Json::array();
        for (std::size_t intellect = 0; intellect < tally.by.size(); ++intellect) {
            const auto& g = tally.by[intellect];
            all.strikes += g.strikes, all.strikes_seen += g.strikes_seen, all.warned_misses += g.warned_misses;
            all.hunter_gazing += g.hunter_gazing, all.fled_gazing += g.fled_gazing;
            all.hunter_not_gazing += g.hunter_not_gazing, all.fled_not_gazing += g.fled_not_gazing;
            all.other_judged += g.other_judged, all.other_right += g.other_right, all.other_same_as_seen += g.other_same_as_seen;
            all.reflections += g.reflections, all.reflection_gazing += g.reflection_gazing, all.reflection_fled += g.reflection_fled;
            all.reflection_judged += g.reflection_judged, all.reflection_right += g.reflection_right, all.reflection_same += g.reflection_same;
            Json row = gaze_json(g);
            row["intellect"] = static_cast<int>(intellect);
            rows.push_back(std::move(row));
        }
        Json entry = gaze_json(all);
        entry["by_intellect"] = std::move(rows);
        out[std::string(species_name(species))] = std::move(entry);
    }
    return out;
}

Json Probe::caches(Simulation& world) const {
    // Hidden stores (see CACHE_SPOIL), by the maker's species, all and by inborn intellect. Made watched below the share
    // its kind is watched at all, dug by watchers, and moved after being seen, mean it reckons with what others know of it.
    const auto share = [](long long part, long long whole) -> Json { return whole > 0 ? Json(static_cast<double>(part) / whole) : Json(nullptr); };
    const auto row_json = [&](const Simulation::CacheTally::ByIntellect& c) -> Json {
        const long long dug = c.dug_own + c.dug_watcher + c.dug_other;
        return {{"made", c.made}, {"made_watched", share(c.made_watched, c.made)}, {"dug_own", c.dug_own},
                {"dug_own_of_watched", share(c.dug_own_watched, c.made_watched)}, {"dug_watcher", c.dug_watcher},
                {"dug_other", c.dug_other}, {"raided", share(c.dug_watcher + c.dug_other, dug)}, {"spoiled", c.spoiled},
                {"moved", c.moved}, {"moved_of_watched_dug", share(c.moved, c.dug_own_watched)}};
    };
    Json out = {{"turn", world.turn()}, {"cache_spoil", CACHE_SPOIL}, {"hidden_now", static_cast<long long>(world.hidden_caches())}};
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        const auto& tally = world.cache_tally()[static_cast<std::size_t>(species)];
        Simulation::CacheTally::ByIntellect all;
        Json rows = Json::array();
        for (std::size_t intellect = 0; intellect < tally.by.size(); ++intellect) {
            const auto& c = tally.by[intellect];
            all.made += c.made, all.made_watched += c.made_watched, all.dug_own += c.dug_own, all.dug_own_watched += c.dug_own_watched;
            all.dug_watcher += c.dug_watcher, all.dug_other += c.dug_other, all.dug_other_watched += c.dug_other_watched;
            all.spoiled += c.spoiled, all.moved += c.moved;
            if (c.made == 0) continue;
            Json row = row_json(c);
            row["intellect"] = static_cast<int>(intellect);
            rows.push_back(std::move(row));
        }
        Json entry = row_json(all);
        entry["by_intellect"] = std::move(rows);
        out[std::string(species_name(species))] = std::move(entry);
    }
    return out;
}

Json Probe::drive(Simulation& world) const {
    // Initiative over habit (see REWARD_ADAPTATION, PROGRESS_JOY, SURGE_THRESHOLD), by species, all and by inborn
    // intellect, per turn judged: choices new (not made in BOREDOM_HORIZON) and the same as the last, surges and
    // choices a surge kept, pleasure worn off by habit, joy in errors falling, and reward in the 10 turns after a surge
    // against all turns.
    const auto per = [](double part, long long whole) -> Json { return whole > 0 ? Json(part / static_cast<double>(whole)) : Json(nullptr); };
    const auto row_json = [&](const Simulation::DriveTally::ByIntellect& c) -> Json {
        return {{"turns", c.turns}, {"new_choice", per(static_cast<double>(c.new_actions), c.turns)},
                {"same_choice", per(static_cast<double>(c.repeated), c.turns)}, {"surges", per(static_cast<double>(c.surges), c.turns)},
                {"surge_mean", per(c.surge_sum, c.turns)}, {"kept_by_surge", per(static_cast<double>(c.kept), c.turns)},
                {"worn_off", per(c.adapted, c.turns)}, {"progress", per(c.progress, c.turns)}, {"habit_top", per(c.habit_top, c.turns)},
                {"reward", per(c.reward, c.turns)}, {"reward_after_surge", per(c.after_reward, c.after_turns)}, {"after_turns", c.after_turns}};
    };
    Json out = {{"turn", world.turn()}, {"reward_adaptation", REWARD_ADAPTATION}, {"progress_joy", PROGRESS_JOY}, {"surge_threshold", SURGE_THRESHOLD}};
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        const auto& tally = world.drive_tally()[static_cast<std::size_t>(species)];
        Simulation::DriveTally::ByIntellect all;
        Json rows = Json::array();
        for (std::size_t intellect = 0; intellect < tally.by.size(); ++intellect) {
            const auto& c = tally.by[intellect];
            all.turns += c.turns, all.new_actions += c.new_actions, all.repeated += c.repeated, all.surges += c.surges, all.kept += c.kept;
            all.after_turns += c.after_turns, all.adapted += c.adapted, all.progress += c.progress, all.surge_sum += c.surge_sum;
            all.reward += c.reward, all.after_reward += c.after_reward, all.habit_top += c.habit_top;
            if (c.turns == 0) continue;
            Json row = row_json(c);
            row["intellect"] = static_cast<int>(intellect);
            rows.push_back(std::move(row));
        }
        Json entry = row_json(all);
        entry["by_intellect"] = std::move(rows);
        out[std::string(species_name(species))] = std::move(entry);
    }
    return out;
}

Json Probe::self_knowledge(Simulation& world) const {
    // The four pressures where knowing itself pays (the user's design): words given kept or broken (PROMISE_TURNS), and
    // whether those who keep their word are trusted the more (word_trust_r: across speakers, its record against the mean
    // trust its hearers hold in it); its record of winning fights (FIGHT_DEFEAT); its own store remembered (STASH_MEMORY);
    // and how unsure it is (UNSURE_HEED). Measuring only.
    std::map<int, std::pair<double, int>> trust_held;  // speaker: summed trust its hearers hold, and how many
    for (const auto& one : world.agents()) {
        if (!one->alive()) continue;
        for (std::size_t slot = 0; slot < one->trust_who.size(); ++slot) {
            if (one->trust_who[slot] < 0 || one->trust_seen[slot] <= 0) continue;
            auto& [sum, count] = trust_held[one->trust_who[slot]];
            sum += one->trust[slot];
            ++count;
        }
    }
    Json result = {{"turn", world.turn()}};
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        long long alive = 0, stashing = 0;
        double kept_sum = 0, won_sum = 0, unsure_sum = 0;
        double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
        long long n = 0;
        for (const auto& one : world.agents()) {
            if (!one->alive() || one->species != species) continue;
            ++alive;
            kept_sum += one->word_kept;
            won_sum += one->fights_won;
            unsure_sum += one->unsure;
            stashing += one->told_from < 0 && one->told_kind >= 0 && one->told_until >= world.turn();
            if (const auto found = trust_held.find(one->identifier); found != trust_held.end()) {
                const double x = one->word_kept, y = found->second.first / found->second.second;
                sx += x; sy += y; sxx += x * x; syy += y * y; sxy += x * y;
                ++n;
            }
        }
        const Simulation::PromiseTally& tally = world.promise_tally()[static_cast<std::size_t>(species)];
        const double denominator = std::sqrt(std::max(0.0, (n * sxx - sx * sx) * (n * syy - sy * sy)));
        const double share = alive ? 1.0 / static_cast<double>(alive) : 0.0;
        result[std::string(species_name(species))] = {
            {"alive", alive},
            {"words", {{"kept", tally.kept}, {"broken", tally.broken}, {"judged", tally.judged},
                       {"kept_share", tally.kept + tally.broken ? static_cast<double>(tally.kept) / static_cast<double>(tally.kept + tally.broken) : 0.0}}},
            {"mean_word_kept", kept_sum * share},
            {"word_trust_r", denominator > 0 ? (n * sxy - sx * sy) / denominator : 0.0},
            {"word_trust_n", n},
            {"mean_fights_won", won_sum * share},
            {"remembering_a_pile", stashing},
            {"mean_unsure", unsure_sum * share}};
    }
    return result;
}

Json Probe::gear_compare(Simulation& world) const {
    // Of up to GEAR_SAMPLE living animals of each kind, each with senses of its last choice: its brain asked again with its
    // own weapon and the claimed-from's set to each of none, a weapon and a stone axe (0, a half, 1), all else as it sensed.
    // A brain that only learnt "a rich one is worth robbing" moves alike for every step of theirs; one that compares moves
    // most as theirs passes its own. comparison: the mean change at the steps that pass its own, less the mean at those
    // that do not, for Steal and for Demand. envy_slope: Steal with envy sensed 1 against 0, the control's own measure.
    constexpr int GEAR_SAMPLE = 200;
    constexpr std::array<double, 3> LEVELS = {0.0, 0.5, 1.0};
    const auto comparison = [](const std::array<std::array<double, 3>, 3>& g) {  // g[mine][theirs]
        const double passing = ((g[0][1] - g[0][0]) + (g[1][2] - g[1][1])) / 2;
        const double not_passing = ((g[1][1] - g[1][0]) + (g[2][1] - g[2][0]) + (g[2][2] - g[2][1])) / 3;
        return passing - not_passing;
    };
    Json result = {{"turn", world.turn()}, {"gear_sense", GEAR_SENSE},
                   {"gear_sense_means", GEAR_SENSE == 0 ? "envy" : GEAR_SENSE == 1 ? "raw" : "neither"}};
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        std::vector<Bitzkey*> sample;
        for (const auto& one : world.agents()) {
            if (one->alive() && one->species == species && one->has_last_senses) sample.push_back(one.get());
        }
        const std::size_t step = std::max<std::size_t>(1, sample.size() / GEAR_SAMPLE);
        std::array<std::array<double, 3>, 3> steal{}, demand{};
        std::array<double, TRAIT_MAX + 1> by_wits{};
        std::array<long long, TRAIT_MAX + 1> wits_n{};
        double envy_slope = 0.0;
        long long asked = 0;
        for (std::size_t at = 0; at < sample.size(); at += step) {
            Bitzkey& agent = *sample[at];
            world.sync_brain(agent);
            std::array<std::array<double, 3>, 3> mine_steal{};
            for (int m = 0; m < 3; ++m) {
                for (int t = 0; t < 3; ++t) {
                    Senses senses = agent.last_senses;
                    senses[SenseMyWeapon] = LEVELS[static_cast<std::size_t>(m)];
                    senses[SenseTheirWeapon] = LEVELS[static_cast<std::size_t>(t)];
                    const Values values = agent.brain->values(senses);
                    mine_steal[static_cast<std::size_t>(m)][static_cast<std::size_t>(t)] = values[Steal];
                    steal[static_cast<std::size_t>(m)][static_cast<std::size_t>(t)] += values[Steal];
                    demand[static_cast<std::size_t>(m)][static_cast<std::size_t>(t)] += values[Demand];
                }
            }
            Senses envied = agent.last_senses, calm = agent.last_senses;
            envied[SenseEnvy] = 1.0;
            calm[SenseEnvy] = 0.0;
            envy_slope += agent.brain->values(envied)[Steal] - agent.brain->values(calm)[Steal];
            const int wits = std::clamp(static_cast<int>(agent.inborn[Intellect]), 0, TRAIT_MAX);
            by_wits[static_cast<std::size_t>(wits)] += comparison(mine_steal);
            wits_n[static_cast<std::size_t>(wits)] += 1;
            ++asked;
        }
        const double n = static_cast<double>(std::max<long long>(1, asked));
        for (auto& row : steal) for (double& v : row) v /= n;
        for (auto& row : demand) for (double& v : row) v /= n;
        Json wits_rows = Json::array();
        for (int wits = 0; wits <= TRAIT_MAX; ++wits) {
            const auto w = static_cast<std::size_t>(wits);
            if (wits_n[w]) wits_rows.push_back({{"intellect", wits}, {"asked", wits_n[w]}, {"comparison_steal", by_wits[w] / static_cast<double>(wits_n[w])}});
        }
        const Simulation::GearTally& tally = world.gear_tally()[static_cast<std::size_t>(species)];
        Json rates = Json::array();
        for (std::size_t k = 0; k < 3; ++k) {
            const double might = static_cast<double>(std::max<long long>(1, tally.might[k]));
            rates.push_back({{"theirs", k == 0 ? "worse" : k == 1 ? "alike" : "better"}, {"might", tally.might[k]},
                             {"demanded", tally.demanded[k]}, {"stole", tally.stole[k]},
                             {"demand_rate", static_cast<double>(tally.demanded[k]) / might}, {"steal_rate", static_cast<double>(tally.stole[k]) / might}});
        }
        result[std::string(species_name(species))] = {
            {"asked", asked}, {"steal_grid", steal}, {"demand_grid", demand}, {"comparison_steal", comparison(steal)},
            {"comparison_demand", comparison(demand)}, {"envy_slope", envy_slope / n}, {"by_intellect", std::move(wits_rows)},
            {"by_weapon_standing", std::move(rates)}};
    }
    return result;
}

Json Probe::by_intellect(Simulation& world) const {
    // Minds by their size: of each inborn intellect, which sets the brain's layers and width and what it costs in hunger,
    // the living (how many, their brain, how old, how many young so far), the dead (days lived, young had in all), and the
    // self-model's measures (own choice foreseen exactly, against it being the same as before; felt certainty, r). Nothing
    // is steered: whether a bigger mind pays, and whether it knows itself better, are read here.
    Json result = {{"turn", world.turn()}, {"brain_cost", BRAIN_COST}, {"predator_brain_cost", PREDATOR_BRAIN_COST},
                   {"brain_childhood", BRAIN_CHILDHOOD}, {"child_plasticity", CHILD_PLASTICITY}, {"brain_gestation", BRAIN_GESTATION},
                   {"brain_litter", BRAIN_LITTER}, {"brain_gene_mutation", BRAIN_GENE_MUTATION}};
    struct Living {
        long long alive = 0, days = 0, young = 0, infants = 0, skips = 0, skips_days = 0, skips_young = 0;
        double infancy = 0;
        int depth = 0, width = 0;
    };
    std::array<std::array<Living, TRAIT_MAX + 1>, 4> living{};
    // By its brain's shape (the open ceiling: intellect's shape moved by the brain genes): the living of each depth and
    // width, their mean days and young, and the mean of their genes; and over the species, the mean genes.
    struct Shaped {
        long long alive = 0, days = 0, young = 0, depth_genes = 0, width_genes = 0;
    };
    std::array<std::map<std::pair<int, int>, Shaped>, 4> shaped;
    std::array<Shaped, 4> genes{};
    // Skip brains (BRAIN_SKIPS) against the plain: how many of the living have skips; and of the living and the dead with
    // skips and without, the mean days lived and young had, and own choice foreseen exactly, against the same as before.
    const auto skips = [](const Living& now, const Simulation::MindsTally::ByIntellect& all, const Simulation::SkipsTally::ByIntellect& with) {
        const auto mean = [](long long sum, long long count) { return count > 0 ? static_cast<double>(sum) / static_cast<double>(count) : 0.0; };
        const auto side = [&](long long alive, long long alive_days, long long alive_young, long long died, long long days, long long young,
                              long long judged, long long exact, long long repeated) {
            return Json{{"alive", alive}, {"alive_mean_days", mean(alive_days, alive)}, {"alive_mean_young", mean(alive_young, alive)},
                        {"died", died}, {"died_mean_days", mean(days, died)}, {"died_mean_young", mean(young, died)},
                        {"own_choice", {{"judged", judged}, {"exact", mean(exact, judged)}, {"same_as_before", mean(repeated, judged)}}}};
        };
        return Json{{"share_alive", mean(now.skips, now.alive)},
                    {"with", side(now.skips, now.skips_days, now.skips_young, with.died, with.days, with.young, with.judged, with.exact, with.repeated)},
                    {"without", side(now.alive - now.skips, now.days - now.skips_days, now.young - now.skips_young, all.died - with.died,
                                     all.days - with.days, all.young - with.young, all.judged - with.judged, all.exact - with.exact,
                                     all.repeated - with.repeated)}};
    };
    // Its childhood: how long the living's infancy lasts, in days; how many are infants now; the share of the dead that
    // died infants; and its own choice foreseen while an infant and once grown, against it being the same as before.
    const auto childhood = [](long long alive, long long infants, double infancy, const Simulation::ChildhoodTally::ByIntellect& by) {
        const auto foresight = [](long long judged, long long exact, long long repeated) {
            const double j = static_cast<double>(judged);
            return Json{{"judged", judged}, {"exact", j > 0 ? exact / j : 0.0}, {"same_as_before", j > 0 ? repeated / j : 0.0}};
        };
        return Json{{"infancy_days", alive > 0 ? infancy / static_cast<double>(alive) / DAY_LENGTH : 0.0}, {"infants", infants},
                    {"died_infant", by.died > 0 ? static_cast<double>(by.died_infant) / static_cast<double>(by.died) : 0.0},  // of its own count's dead
                    {"own_choice_infant", foresight(by.infant_judged, by.infant_exact, by.infant_repeated)},
                    {"own_choice_grown", foresight(by.grown_judged, by.grown_exact, by.grown_repeated)}};
    };
    for (const Bitzkey* agent : world.living()) {
        if (agent->species == Species::Plant) continue;
        Living& one = living[static_cast<std::size_t>(agent->species)][static_cast<std::size_t>(Simulation::inborn_intellect(*agent))];
        ++one.alive;
        one.days += agent->age / DAY_LENGTH;
        one.young += agent->children;
        one.infants += agent->infant();
        if (agent->brain && agent->brain->skips) ++one.skips, one.skips_days += agent->age / DAY_LENGTH, one.skips_young += agent->children;
        one.infancy += agent->infancy();
        if (agent->brain) one.depth = agent->brain->depth(), one.width = agent->brain->width();
        const auto [depth, width] = brain_shape(agent->dna);
        for (Shaped* count : {&shaped[static_cast<std::size_t>(agent->species)][{depth, width}], &genes[static_cast<std::size_t>(agent->species)]}) {
            ++count->alive, count->days += agent->age / DAY_LENGTH, count->young += agent->children;
            count->depth_genes += agent->dna.depth_gene, count->width_genes += agent->dna.width_gene;
        }
    }
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        const auto& got = world.minds_tally()[static_cast<std::size_t>(species)];
        const auto& grew = world.childhood_tally()[static_cast<std::size_t>(species)];
        const auto& skipped = world.skips_tally()[static_cast<std::size_t>(species)];
        const auto& selves = world.self_by_mind_tally()[static_cast<std::size_t>(species)];
        Json rows = Json::array();
        long long alive = 0, weighted = 0;
        for (int intellect = 0; intellect <= TRAIT_MAX; ++intellect) {
            const Living& now = living[static_cast<std::size_t>(species)][static_cast<std::size_t>(intellect)];
            const auto& by = got.by[static_cast<std::size_t>(intellect)];
            alive += now.alive, weighted += now.alive * intellect;
            const double a = static_cast<double>(now.alive), d = static_cast<double>(by.died), j = static_cast<double>(by.judged);
            rows.push_back({{"intellect", intellect},
                            {"alive", now.alive}, {"depth", now.depth}, {"width", now.width},
                            {"alive_mean_days", a > 0 ? now.days / a : 0.0}, {"alive_mean_young", a > 0 ? now.young / a : 0.0},
                            {"died", by.died}, {"died_mean_days", d > 0 ? by.days / d : 0.0}, {"died_mean_young", d > 0 ? by.young / d : 0.0},
                            {"own_choice", {{"judged", by.judged}, {"exact", j > 0 ? by.exact / j : 0.0}, {"same_as_before", j > 0 ? by.repeated / j : 0.0}}},
                            {"certainty", paired_json(by.certainty)},
                            {"agency", moments_json(selves.by[static_cast<std::size_t>(intellect)].agency)},
                            {"schema", [&] {
                                 const auto& mind = selves.by[static_cast<std::size_t>(intellect)];
                                 const double n = static_cast<double>(mind.schema_judged);
                                 return Json{{"judged", mind.schema_judged}, {"right", n > 0 ? mind.schema_right / n : 0.0},
                                             {"same_as_before", n > 0 ? mind.schema_repeated / n : 0.0}};
                             }()},
                            {"schema_on_moves", shift_json(world.focus_shift_tally()[static_cast<std::size_t>(species)].by[static_cast<std::size_t>(intellect)])},
                            {"gaze", gaze_json(world.gaze_tally()[static_cast<std::size_t>(species)].by[static_cast<std::size_t>(intellect)])},
                            {"unsure_and", {{"rested", paired_json(selves.by[static_cast<std::size_t>(intellect)].unsure_rested)},
                                            {"fled", paired_json(selves.by[static_cast<std::size_t>(intellect)].unsure_fled)},
                                            {"rested_when_calm", paired_json(selves.by[static_cast<std::size_t>(intellect)].calm_rested)},
                                            {"fled_when_calm", paired_json(selves.by[static_cast<std::size_t>(intellect)].calm_fled)}}},
                            {"childhood", childhood(now.alive, now.infants, now.infancy, grew.by[static_cast<std::size_t>(intellect)])},
                            {"skips", skips(now, by, skipped.by[static_cast<std::size_t>(intellect)])}});
        }
        const auto mean = [](long long sum, long long count) { return count > 0 ? static_cast<double>(sum) / static_cast<double>(count) : 0.0; };
        Json shapes = Json::array();
        for (const auto& [shape, count] : shaped[static_cast<std::size_t>(species)]) {
            shapes.push_back({{"depth", shape.first}, {"width", shape.second}, {"alive", count.alive},
                              {"alive_mean_days", mean(count.days, count.alive)}, {"alive_mean_young", mean(count.young, count.alive)},
                              {"mean_depth_gene", mean(count.depth_genes, count.alive)}, {"mean_width_gene", mean(count.width_genes, count.alive)}});
        }
        const Shaped& all = genes[static_cast<std::size_t>(species)];
        result[std::string(species_name(species))] = {
            {"alive", alive}, {"mean_intellect", alive > 0 ? static_cast<double>(weighted) / static_cast<double>(alive) : 0.0}, {"by_intellect", std::move(rows)},
            {"mean_depth_gene", mean(all.depth_genes, all.alive)}, {"mean_width_gene", mean(all.width_genes, all.alive)}, {"by_shape", std::move(shapes)}};
    }
    return result;
}

Json Probe::language(Simulation& world) const {
    // Meaning is never assigned, only looked for, each against what chance gives:
    // - each free call's profile: how much likelier each thing is when it is made than over all choices (lift 1 is none);
    // - what listeners do after each call, loudest heard, against those who heard nothing;
    // - conventions: whether callers within a call's reach of each other, and parents and their young, make the same call;
    // - dialects: whether colour groups' calls differ more than the same callers shuffled among the groups.
    constexpr std::array<const char*, 6> FEATURES = {"hunter", "hungry", "food", "kin", "goods", "night"};
    constexpr std::array<const char*, 4> ANSWERS = {"fled", "moved", "rested", "other"};
    const auto moved = [](int action) { return action >= GoNorth && action <= WalkWest; };
    const int width = world.width();
    const auto apart = [width](const Bitzkey& a, const Bitzkey& b) {
        const int dx = std::abs(a.x - b.x);
        return std::min(dx, width - dx) + std::abs(a.y - b.y);
    };
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        long long choices = 0, quiet_listeners = 0;
        std::array<long long, FEATURES.size()> base{};
        std::array<long long, CALL_COUNT> uses{};
        std::array<std::array<long long, FEATURES.size()>, CALL_COUNT> with{};
        std::array<std::array<long long, ANSWERS.size()>, CALL_COUNT> answers{};
        std::array<long long, ANSWERS.size()> quiet{};
        std::vector<std::pair<const Bitzkey*, int>> callers;
        struct Said {
            long long made = 0;
            std::array<long long, FEATURES.size()> with{};
        };
        double habit_pull = 0.0;  // how well calls kept to their callers' habits, beyond chance (Call habit)
        long long habit_calls = 0;
        double understood = 0.0;  // how much nearer what they saw their own calls brought callers' foresight (Speak as heard)
        long long understood_calls = 0;
        struct {  // calls said to one alone (see Address): how many, how many came beside that one, who heard one, and speak as heard
            long long calls = 0, reached = 0, hearers = 0, understood_calls = 0, broadcast_understood_calls = 0, said_back = 0, guessed = 0, retries = 0, compelled = 0, corrected = 0;
            double understood = 0.0, broadcast_understood = 0.0;
        } address;
        std::map<std::string, Said> utterances;  // whole calls, as "2-5-1"
        std::array<long long, MAX_SOUNDS> lengths{};
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species || !agent->has_last_senses) continue;
            const Senses& senses = agent->last_senses;
            bool goods = false;
            for (int good = 0; good < GOODS && !goods; ++good) goods = Simulation::holds(*agent, good);
            const std::array<bool, FEATURES.size()> feature = {
                senses[SenseThreatCloseness] > 0, senses[SenseHunger] >= 0.5,
                senses[SenseGrassSeen] > 0 || senses[SensePlantCloseness] > 0 || senses[SensePreyCloseness] > 0 || senses[SenseCarrionCloseness] > 0,
                senses[SenseKinNear] > 0, goods, senses[SenseNight] > 0};
            ++choices;
            for (std::size_t at = 0; at < FEATURES.size(); ++at) base[at] += feature[at];
            if (senses[SensePointed + Addressed] > 0) ++address.hearers;
            address.corrected += agent->corrected_gain > 0;  // a wrong guess corrected this turn (see LEARN_CORRECTED)
            if (agent->learn_turn == agent->call_turn && agent->learn_turn >= 0) {  // a word said back as it last chose (see Learn)
                ++address.said_back;
                address.guessed += agent->learn_correct;
            }
            if (agent->last_call >= FirstCall && agent->last_call < FirstCall + CALL_COUNT) {
                const auto call = static_cast<std::size_t>(agent->last_call - FirstCall);
                ++uses[call];
                const bool private_call = agent->spoke_alone();
                if (private_call) {
                    ++address.calls;
                    if (agent->word_turn == agent->call_turn && agent->word_tries > 0) {  // a word said again, unanswered
                        ++address.retries;
                        address.compelled += agent->last_forced;
                    }
                    if (agent->address_to >= 0) ++address.reached;
                }
                if (agent->call_understood != 0.0) {
                    (private_call ? address.understood : address.broadcast_understood) += agent->call_understood;
                    ++(private_call ? address.understood_calls : address.broadcast_understood_calls);
                }
                for (std::size_t at = 0; at < FEATURES.size(); ++at) with[call][at] += feature[at];
                callers.emplace_back(agent, static_cast<int>(call));
                std::string key = std::to_string(call + 1);
                int length = 1;
                for (const int sound : agent->last_sounds) {
                    if (sound < 0) break;
                    key += "-" + std::to_string(sound + 1);
                    ++length;
                }
                ++lengths[static_cast<std::size_t>(length - 1)];
                if (static_cast<int>(agent->habits.size()) > HABIT_NEIGHBOURS) {
                    habit_pull += agent->habit_pull;
                    ++habit_calls;
                }
                if (agent->call_understood != 0.0) {
                    understood += agent->call_understood;
                    ++understood_calls;
                }
                Said& said = utterances[key];
                ++said.made;
                for (std::size_t at = 0; at < FEATURES.size(); ++at) said.with[at] += feature[at];
            }
            int loudest = -1;
            for (int call = FirstCall; call < FirstCall + CALL_COUNT; ++call) {
                if (senses[heard_sense(call, HeardLoudness)] > (loudest < 0 ? 0.0 : senses[heard_sense(loudest, HeardLoudness)])) loudest = call;
            }
            const std::size_t answer = agent->last_choice == Flee ? 0 : moved(agent->last_choice) ? 1 : agent->last_choice == Rest ? 2 : 3;
            if (loudest >= 0) {
                ++answers[static_cast<std::size_t>(loudest - FirstCall)][answer];
            } else {
                ++quiet[answer];
                ++quiet_listeners;
            }
        }
        const auto ratio = [](double part, double whole) { return whole > 0 ? Json(part / whole) : Json(nullptr); };
        Json calls = Json::object();
        std::array<double, FEATURES.size()> least{}, most{};
        least.fill(1e9);
        int profiled = 0;
        for (std::size_t call = 0; call < CALL_COUNT; ++call) {
            Json lift = Json::object();
            for (std::size_t at = 0; at < FEATURES.size(); ++at) {
                const double everywhere = choices > 0 ? static_cast<double>(base[at]) / choices : 0.0;
                if (uses[call] == 0 || everywhere <= 0) {
                    lift[FEATURES[at]] = nullptr;
                    continue;
                }
                const double value = static_cast<double>(with[call][at]) / static_cast<double>(uses[call]) / everywhere;
                lift[FEATURES[at]] = value;
                if (uses[call] >= 10) {
                    least[at] = std::min(least[at], value);
                    most[at] = std::max(most[at], value);
                }
            }
            profiled += uses[call] >= 10;
            long long heard = 0;
            for (const long long count : answers[call]) heard += count;
            Json response = Json::object();
            for (std::size_t at = 0; at < ANSWERS.size(); ++at) {
                const double after = heard > 0 ? static_cast<double>(answers[call][at]) / static_cast<double>(heard) : 0.0;
                const double otherwise = quiet_listeners > 0 ? static_cast<double>(quiet[at]) / static_cast<double>(quiet_listeners) : 0.0;
                response[ANSWERS[at]] = heard > 0 && otherwise > 0 ? Json(after / otherwise) : Json(nullptr);
            }
            calls["call_" + std::to_string(call + 1)] = {{"made", uses[call]}, {"lift", lift}, {"heard_by", heard}, {"listeners_lift", response}};
        }
        Json spread = Json::object();  // per thing, the most a call leans to it less the least, among calls made 10 times or more
        for (std::size_t at = 0; at < FEATURES.size(); ++at) spread[FEATURES[at]] = profiled >= 2 ? Json(most[at] - least[at]) : Json(nullptr);
        // Conventions: two callers make the same call by chance as often as the sum of each call's share squared.
        long long made = 0;
        for (const long long count : uses) made += count;
        double same_by_chance = 0;
        for (const long long count : uses) same_by_chance += made > 0 ? std::pow(static_cast<double>(count) / static_cast<double>(made), 2) : 0.0;
        long long pairs = 0, same = 0, kin_pairs = 0, kin_same = 0;
        std::unordered_map<int, int> call_of;
        for (const auto& [agent, call] : callers) call_of[agent->identifier] = call;
        for (std::size_t a = 0; a < callers.size(); ++a) {
            for (std::size_t b = a + 1; b < callers.size(); ++b) {
                if (apart(*callers[a].first, *callers[b].first) > CALL_REACH) continue;
                ++pairs;
                same += callers[a].second == callers[b].second;
            }
            for (const int parent : {callers[a].first->mother, callers[a].first->father}) {
                const auto found = call_of.find(parent);
                if (found == call_of.end()) continue;
                ++kin_pairs;
                kin_same += found->second == callers[a].second;
            }
        }
        // Dialects: how far each colour group's calls stray from its species', weighted by callers, against shuffles.
        const auto dialect = [&](const std::vector<int>& groups) -> std::optional<double> {
            std::map<int, std::array<double, CALL_COUNT>> by_group;
            std::map<int, double> sizes;
            for (std::size_t at = 0; at < callers.size(); ++at) {
                if (groups[at] < 0) continue;
                by_group[groups[at]][static_cast<std::size_t>(callers[at].second)] += 1;
                sizes[groups[at]] += 1;
            }
            double total = 0, weight = 0;
            for (const auto& [group, counts] : by_group) {
                if (sizes[group] < 8) continue;
                double distance = 0;
                for (std::size_t call = 0; call < CALL_COUNT; ++call) distance += std::abs(counts[call] / sizes[group] - static_cast<double>(uses[call]) / static_cast<double>(made));
                total += sizes[group] * distance / 2;
                weight += sizes[group];
            }
            if (weight <= 0) return std::nullopt;
            return total / weight;
        };
        std::vector<int> groups;
        for (const auto& [agent, call] : callers) groups.push_back(agent->realm);
        const std::optional<double> spoken = dialect(groups);
        double shuffled = 0;
        std::mt19937 shuffle(static_cast<unsigned>(world.turn()));  // the probe's own, never the world's
        for (int round = 0; round < 20 && spoken; ++round) {
            std::vector<int> mixed = groups;
            std::shuffle(mixed.begin(), mixed.end(), shuffle);
            shuffled += dialect(mixed).value_or(0.0) / 20;
        }
        // Whole calls: each made 10 times or more, most made first, with what it leans to against all choices; and whether
        // a first sound keeps its leaning whatever follows it: the mean distance between the profiles of calls sharing a
        // first sound, against that between calls of different first sounds (below 1, the first sound holds its sense).
        const auto profile = [&](const Said& said) {
            std::array<double, FEATURES.size()> lifts{};
            for (std::size_t at = 0; at < FEATURES.size(); ++at) {
                const double everywhere = choices > 0 ? static_cast<double>(base[at]) / choices : 0.0;
                lifts[at] = everywhere > 0 && said.made > 0 ? static_cast<double>(said.with[at]) / static_cast<double>(said.made) / everywhere : 1.0;
            }
            return lifts;
        };
        std::vector<std::pair<std::string, const Said*>> common;
        for (const auto& [key, said] : utterances) {
            if (said.made >= 10) common.emplace_back(key, &said);
        }
        std::sort(common.begin(), common.end(), [](const auto& a, const auto& b) { return a.second->made != b.second->made ? a.second->made > b.second->made : a.first < b.first; });
        Json table = Json::array();
        for (std::size_t at = 0; at < std::min<std::size_t>(common.size(), 25); ++at) {
            Json lift = Json::object();
            const auto lifts = profile(*common[at].second);
            for (std::size_t feature = 0; feature < FEATURES.size(); ++feature) lift[FEATURES[feature]] = lifts[feature];
            table.push_back({{"said", common[at].first}, {"made", common[at].second->made}, {"lift", lift}});
        }
        double within = 0, between = 0;
        long long within_pairs = 0, between_pairs = 0;
        for (std::size_t a = 0; a < common.size(); ++a) {
            for (std::size_t b = a + 1; b < common.size(); ++b) {
                if (common[a].first.find('-') == std::string::npos || common[b].first.find('-') == std::string::npos) continue;  // longer calls only
                const auto one = profile(*common[a].second), two = profile(*common[b].second);
                double distance = 0;
                for (std::size_t feature = 0; feature < FEATURES.size(); ++feature) distance += std::abs(one[feature] - two[feature]);
                if (common[a].first[0] == common[b].first[0]) {
                    within += distance;
                    ++within_pairs;
                } else {
                    between += distance;
                    ++between_pairs;
                }
            }
        }
        const Json holds = within_pairs > 0 && between_pairs > 0 && between > 0
                               ? Json((within / static_cast<double>(within_pairs)) / (between / static_cast<double>(between_pairs)))
                               : Json(nullptr);
        // Cues (CUES 1): how this turn's calls came about, and how far those doing the same thing share its cue.
        std::array<long long, 6> kinds{};  // cries, instinct calls, instinct silences, chosen cues, chosen other calls, chosen silences
        std::map<int, std::array<long long, CALL_COUNT>> cue_of_action;
        long long taken = 0, slots = 0;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species || !agent->has_last_senses || agent->call_kind == 0) continue;
            const bool calling = agent->last_call >= FirstCall;
            const int cue = agent->cue(agent->last_choice);
            if (agent->call_kind == 1) ++kinds[0];
            else if (agent->call_kind == 2) ++kinds[calling ? 1 : 2];
            else ++kinds[!calling ? 5 : agent->last_call == cue ? 3 : 4];
            ++cue_of_action[agent->last_choice][static_cast<std::size_t>(cue - FirstCall)];
            ++slots;
            taken += agent->cues[static_cast<std::size_t>(agent->last_choice)] >= 0;
        }
        long long agreeing = 0, counted = 0;
        for (const auto& [action, counts] : cue_of_action) {
            long long sum = 0, most = 0;
            for (const long long count : counts) { sum += count; most = std::max(most, count); }
            if (sum < 2) continue;
            agreeing += most;
            counted += sum;
        }
        const Json cues = slots == 0 ? Json(nullptr) : Json{
            {"cries", kinds[0]}, {"instinct_calls", kinds[1]}, {"instinct_silences", kinds[2]},
            {"chosen_cues", kinds[3]}, {"chosen_other_calls", kinds[4]}, {"chosen_silences", kinds[5]},
            {"cue_taken_from_others", ratio(static_cast<double>(taken), static_cast<double>(slots))},
            {"same_cue_for_same_action", ratio(static_cast<double>(agreeing), static_cast<double>(counted))}};
        // Naming: how itchy they are, and whether the first sound of those telling tells what most surprised them, or what
        // they were doing (bits, against what so few tellings would show by chance). The probe's reading alone: the
        // animals are never told what they tell of.
        std::vector<std::array<long long, CALL_COUNT>> by_thing(OUTSIDE_SEEN, std::array<long long, CALL_COUNT>{});
        std::vector<std::array<long long, CALL_COUNT>> by_deed(ACTION_COUNT, std::array<long long, CALL_COUNT>{});
        long long tellings = 0, living_count = 0;
        double itch_sum = 0.0, surprise_sum = 0.0;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            ++living_count;
            itch_sum += agent->itch;
            surprise_sum += agent->outside_surprise;
            if (agent->named < 0 || agent->named >= OUTSIDE_SEEN || agent->named_turn < world.turn() - 1 || agent->last_call < FirstCall) continue;
            ++by_thing[static_cast<std::size_t>(agent->named)][static_cast<std::size_t>(agent->last_call - FirstCall)];
            if (agent->last_choice >= 0 && agent->last_choice < ACTION_COUNT) ++by_deed[static_cast<std::size_t>(agent->last_choice)][static_cast<std::size_t>(agent->last_call - FirstCall)];
            ++tellings;
        }
        // Bits the first sound carries of the rows, against chance, and the table by row name.
        const auto naming_table = [&](const std::vector<std::array<long long, CALL_COUNT>>& told, auto name) {
            std::vector<double> rows(told.size(), 0.0);
            std::array<double, CALL_COUNT> cols{};
            double total = 0.0;
            for (std::size_t r = 0; r < told.size(); ++r)
                for (int c = 0; c < CALL_COUNT; ++c) { rows[r] += told[r][c]; cols[c] += told[r][c]; total += told[r][c]; }
            double bits = 0.0;
            int used_rows = 0, used_cols = 0;
            for (const double row : rows) used_rows += row > 0;
            for (const double col : cols) used_cols += col > 0;
            Json sounds_by = Json::object();
            for (std::size_t r = 0; r < told.size(); ++r) {
                if (rows[r] <= 0) continue;
                Json sounds = Json::array();
                for (int c = 0; c < CALL_COUNT; ++c) {
                    sounds.push_back(told[r][c]);
                    if (told[r][c] > 0) bits += told[r][c] / total * std::log2(told[r][c] * total / (rows[r] * cols[c]));
                }
                sounds_by[name(static_cast<int>(r))] = sounds;
            }
            const double chance = total > 0 ? (used_rows - 1) * std::max(0, used_cols - 1) / (2.0 * total * std::log(2.0)) : 0.0;
            return std::tuple{sounds_by, bits, chance};
        };
        Json naming = nullptr;
        if (tellings > 0) {
            const auto [things, thing_bits, thing_chance] = naming_table(by_thing, [](int r) { return std::string(OUTPUTS[static_cast<std::size_t>(OUTSIDE + r)].substr(8)); });  // past "foresee_"
            const auto [deeds, deed_bits, deed_chance] = naming_table(by_deed, [](int r) { return std::string(ACTIONS[static_cast<std::size_t>(r)]); });
            naming = {{"mean_itch", itch_sum / static_cast<double>(std::max(1LL, living_count))},
                      {"mean_surprise", surprise_sum / static_cast<double>(std::max(1LL, living_count))}, {"tellings", tellings},
                      {"first_sound_by_surprise", things}, {"sound_tells_surprise_bits", thing_bits}, {"surprise_by_chance", thing_chance},
                      {"first_sound_by_action", deeds}, {"sound_tells_action_bits", deed_bits}, {"action_by_chance", deed_chance}};
        } else if (living_count > 0) {
            naming = {{"mean_itch", itch_sum / static_cast<double>(living_count)}, {"tellings", 0}};
        }
        // The lexicon (see LEXICON_SIZE): who holds words, how many, who said or heard one as they last chose, and how
        // far they agree: for each thing two or more hold a word for, the share holding its commonest word.
        Json lexicon = nullptr;
        Json names = nullptr;
        Json deeds = nullptr;
        {
            long long holders = 0, words = 0, spoke = 0, heard = 0, alive = 0, agreeing = 0, counted = 0;
            long long judged = 0, heeded = 0, acted_good = 0, acted_same = 0, knows_good = 0, knows_bad = 0;
            // By chance: those that heard no word they hold, sensed this turn as the judged were. For each thing, how
            // many came nearer it, and went the way their own life found good; for each deed, how many did it. Then
            // weighed by the things and deeds the judged were judged on.
            std::array<long long, OUTSIDE_SEEN> judged_things{}, base_nearer{}, base_good{};
            std::array<long long, ACTION_COUNT> judged_deeds{}, base_deeds{};
            long long base = 0, deeds_judged = 0;
            // And near a speaker: those that heard a call that was no word they hold, as near a caller as the judged were.
            std::array<long long, OUTSIDE_SEEN> near_nearer{}, near_good{};
            long long nearby = 0, nearby_same = 0;
            // Duty: its mean, and among the judged told by family or one regarded well, how many did the teller's deed,
            // all and by the dutiful (above 1) and the rebellious (below 1); and of those told by others.
            double duty_sum = 0.0;
            long long liked = 0, liked_same = 0, unliked = 0, unliked_same = 0, dutiful = 0, dutiful_same = 0, rebel = 0, rebel_same = 0;
            std::array<std::map<long long, long long>, OUTSIDE_SEEN> by_thing{};
            for (const Bitzkey* agent : world.living()) {
                if (agent->species != species) continue;
                ++alive;
                holders += !agent->lexicon.empty();
                words += static_cast<long long>(agent->lexicon.size());
                duty_sum += Simulation::duty(*agent);
                spoke += agent->lexicon_spoke_turn >= 0 && agent->lexicon_spoke_turn == agent->call_turn;
                heard += agent->has_last_senses && agent->last_senses[SenseMeant + Meant] > 0;
                if (agent->judged_turn >= 0 && agent->judged_turn == agent->call_turn) {  // judged on a word as it last chose
                    ++judged;
                    heeded += agent->heeded;
                    acted_good += agent->acted_good;
                    acted_same += agent->acted_same;
                    if (agent->judged_liked) {
                        ++liked;
                        liked_same += agent->acted_same;
                        const double duty = Simulation::duty(*agent);
                        if (duty > 1.0) ++dutiful, dutiful_same += agent->acted_same;
                        if (duty < 1.0) ++rebel, rebel_same += agent->acted_same;
                    } else {
                        ++unliked;
                        unliked_same += agent->acted_same;
                    }
                    if (agent->judged_thing >= 0 && agent->judged_thing < OUTSIDE_SEEN) ++judged_things[static_cast<std::size_t>(agent->judged_thing)];
                    if (agent->judged_deed >= 0 && agent->judged_deed < ACTION_COUNT) {
                        ++judged_deeds[static_cast<std::size_t>(agent->judged_deed)];
                        ++deeds_judged;
                    }
                } else if (agent->close_turn >= 0 && agent->close_turn == agent->call_turn) {
                    if (agent->unknown_judged_turn == agent->call_turn) {
                        ++nearby;
                        nearby_same += agent->unknown_same;
                        for (std::size_t seen = 0; seen < agent->moved.size(); ++seen) {
                            const double worth = agent->nearer_comfort[seen] - agent->farther_comfort[seen];
                            near_nearer[seen] += agent->moved[seen] > 0;
                            near_good[seen] += (worth > 0 && agent->moved[seen] > 0) || (worth < 0 && agent->moved[seen] < 0);
                        }
                    }
                    ++base;
                    for (std::size_t seen = 0; seen < agent->moved.size(); ++seen) {
                        const double worth = agent->nearer_comfort[seen] - agent->farther_comfort[seen];
                        base_nearer[seen] += agent->moved[seen] > 0;
                        base_good[seen] += (worth > 0 && agent->moved[seen] > 0) || (worth < 0 && agent->moved[seen] < 0);
                    }
                    if (agent->last_choice >= 0 && agent->last_choice < ACTION_COUNT) ++base_deeds[static_cast<std::size_t>(agent->last_choice)];
                }
                for (std::size_t seen = 0; seen < agent->nearer_comfort.size(); ++seen) {  // what its life has taught it of each thing
                    const double worth = agent->nearer_comfort[seen] - agent->farther_comfort[seen];
                    knows_good += worth > 0;
                    knows_bad += worth < 0;
                }
                for (const LexiconWord& word : agent->lexicon) {
                    if (word.thing < 0 || word.thing >= OUTSIDE_SEEN) continue;
                    ++by_thing[static_cast<std::size_t>(word.thing)][word.call * 100LL + (word.sounds[0] + 1) * 10 + word.sounds[1] + 1];
                }
            }
            Json agreement = Json::object();
            for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) {
                long long sum = 0, most = 0;
                for (const auto& [word, count] : by_thing[static_cast<std::size_t>(thing)]) { sum += count; most = std::max(most, count); }
                if (sum < 2) continue;
                agreeing += most;
                counted += sum;
                agreement[std::string(OUTPUTS[static_cast<std::size_t>(OUTSIDE + thing)].substr(8))] = {{"holders", sum}, {"commonest_share", static_cast<double>(most) / static_cast<double>(sum)},
                                                                                                       {"words", by_thing[static_cast<std::size_t>(thing)].size()}};
            }
            Json chance_nearer = nullptr, chance_good = nullptr, chance_same = nullptr;
            if (base > 0 && judged > 0) {
                double nearer_sum = 0.0, good_sum = 0.0, weight = 0.0;
                for (std::size_t seen = 0; seen < judged_things.size(); ++seen) {
                    nearer_sum += static_cast<double>(judged_things[seen]) * static_cast<double>(base_nearer[seen]) / static_cast<double>(base);
                    good_sum += static_cast<double>(judged_things[seen]) * static_cast<double>(base_good[seen]) / static_cast<double>(base);
                    weight += static_cast<double>(judged_things[seen]);
                }
                if (weight > 0) {
                    chance_nearer = nearer_sum / weight;
                    chance_good = good_sum / weight;
                }
                if (deeds_judged > 0) {
                    double same_sum = 0.0;
                    for (std::size_t deed = 0; deed < judged_deeds.size(); ++deed)
                        same_sum += static_cast<double>(judged_deeds[deed]) * static_cast<double>(base_deeds[deed]) / static_cast<double>(base);
                    chance_same = same_sum / static_cast<double>(deeds_judged);
                }
            }
            Json near_chance_nearer = nullptr, near_chance_good = nullptr;
            if (nearby > 0 && judged > 0) {
                double nearer_sum = 0.0, good_sum = 0.0, weight = 0.0;
                for (std::size_t seen = 0; seen < judged_things.size(); ++seen) {
                    nearer_sum += static_cast<double>(judged_things[seen]) * static_cast<double>(near_nearer[seen]) / static_cast<double>(nearby);
                    good_sum += static_cast<double>(judged_things[seen]) * static_cast<double>(near_good[seen]) / static_cast<double>(nearby);
                    weight += static_cast<double>(judged_things[seen]);
                }
                if (weight > 0) {
                    near_chance_nearer = nearer_sum / weight;
                    near_chance_good = good_sum / weight;
                }
            }
            // Names (see NAMES_SIZE): who holds any, how many, who has its own, and whether holders agree on a name with
            // the one named (its own name); said, heard, heard its own; and came nearer one named, next turn.
            {
                long long name_holders = 0, held_names = 0, own_named = 0, matched = 0, named_checked = 0, said = 0, heard_name = 0, heard_own = 0;
                long long name_judged = 0, name_heeded = 0;
                for (const Bitzkey* agent : world.living()) {
                    if (agent->species != species) continue;
                    name_holders += !agent->names.empty();
                    held_names += static_cast<long long>(agent->names.size());
                    own_named += agent->own_call >= 0;
                    said += agent->name_spoke_turn >= 0 && agent->name_spoke_turn == agent->call_turn;
                    heard_name += agent->has_last_senses && agent->last_senses[SenseNamed + Named] > 0;
                    heard_own += agent->has_last_senses && agent->last_senses[SenseNamed + NamedMe] > 0;
                    if (agent->name_judged_turn >= 0 && agent->name_judged_turn == agent->call_turn) {
                        ++name_judged;
                        name_heeded += agent->name_heeded;
                    }
                    for (const LexiconWord& name : agent->names) {
                        const Bitzkey* named = world.find_agent(name.thing);
                        if (!named || !named->alive() || named->own_call < 0) continue;
                        ++named_checked;
                        matched += named->own_call == name.call && named->own_sounds == name.sounds;
                    }
                }
                const Simulation::LexiconTally& got = world.name_tally()[static_cast<std::size_t>(species)];
                names = {{"holders_share", ratio(static_cast<double>(name_holders), static_cast<double>(alive))},
                         {"mean_names", ratio(static_cast<double>(held_names), static_cast<double>(alive))},
                         {"own_named_share", ratio(static_cast<double>(own_named), static_cast<double>(alive))},
                         {"agree_with_own_share", ratio(static_cast<double>(matched), static_cast<double>(named_checked))},
                         {"spoke_name_share", ratio(static_cast<double>(said), static_cast<double>(alive))},
                         {"heard_name_share", ratio(static_cast<double>(heard_name), static_cast<double>(alive))},
                         {"heard_own_share", ratio(static_cast<double>(heard_own), static_cast<double>(alive))},
                         {"judged", name_judged}, {"came_nearer_share", ratio(static_cast<double>(name_heeded), static_cast<double>(name_judged))},
                         {"named_at_birth", got.named_at_birth}, {"agreed", got.agreed}, {"witnessed", got.witnessed},
                         {"inherited", got.inherited}, {"confirmed", got.confirmed}, {"overridden", got.overridden}, {"refused", got.refused}};
            }
            {  // Deed-words (see DEEDS_SIZE): who holds any, how many, said and heard; whether holders agree on the word
               // for each deed (the share holding its commonest word); and, judged on a deed-word, how many did the deed.
                long long deed_holders = 0, held_deeds = 0, said = 0, heard_deed = 0, echoed = 0, deed_judged = 0, did = 0;
                long long liked_judged = 0, liked_did = 0, named_judged = 0, named_did = 0, second_words = 0, callers = 0;
                std::array<std::map<long long, long long>, ACTION_COUNT> words_for{};
                for (const Bitzkey* agent : world.living()) {
                    if (agent->species != species) continue;
                    deed_holders += !agent->deeds.empty();
                    if (agent->call_turn >= 0 && agent->last_call >= FirstCall) {  // its last call: of two words?
                        ++callers;
                        second_words += agent->last_call2 >= FirstCall;
                    }
                    held_deeds += static_cast<long long>(agent->deeds.size());
                    said += agent->deed_spoke_turn >= 0 && agent->deed_spoke_turn == agent->call_turn;
                    echoed += agent->echo_turn >= 0 && agent->echo_turn == agent->call_turn;
                    if (agent->has_last_senses) {
                        for (int deed = 0; deed < ACTION_COUNT; ++deed) {
                            if (agent->last_senses[SenseMeantDeed + deed] > 0) {
                                ++heard_deed;
                                break;
                            }
                        }
                    }
                    if (agent->judged_turn >= 0 && agent->judged_turn == agent->call_turn && agent->judged_by_deed) {
                        ++deed_judged;
                        did += agent->acted_same;
                        if (agent->judged_liked) {
                            ++liked_judged;
                            liked_did += agent->acted_same;
                        }
                        if (agent->judged_for_me) {  // an order: its own name with the deed-word
                            ++named_judged;
                            named_did += agent->acted_same;
                        }
                    }
                    for (const LexiconWord& word : agent->deeds) {
                        if (word.thing < 0 || word.thing >= ACTION_COUNT) continue;
                        const long long key = static_cast<long long>(word.call) * 100 + (word.sounds[0] + 1) * 10 + (word.sounds[1] + 1);
                        ++words_for[static_cast<std::size_t>(word.thing)][key];
                    }
                }
                long long commonest = 0, counted_words = 0;
                Json by_deed = Json::object();
                for (int deed = 0; deed < ACTION_COUNT; ++deed) {
                    long long most = 0, all = 0;
                    for (const auto& [key, count] : words_for[static_cast<std::size_t>(deed)]) {
                        most = std::max(most, count);
                        all += count;
                    }
                    commonest += most;
                    counted_words += all;
                    if (all > 0) by_deed[std::string(ACTIONS[static_cast<std::size_t>(deed)])] = {{"holders", all}, {"agreement", static_cast<double>(most) / static_cast<double>(all)}};
                }
                const Simulation::LexiconTally& got = world.deed_tally()[static_cast<std::size_t>(species)];
                deeds = {{"holders_share", ratio(static_cast<double>(deed_holders), static_cast<double>(alive))},
                         {"mean_words", ratio(static_cast<double>(held_deeds), static_cast<double>(alive))},
                         {"spoke_word_share", ratio(static_cast<double>(said), static_cast<double>(alive))},
                         {"said_back_share", ratio(static_cast<double>(echoed), static_cast<double>(alive))},
                         {"heard_word_share", ratio(static_cast<double>(heard_deed), static_cast<double>(alive))},
                         {"agreement", ratio(static_cast<double>(commonest), static_cast<double>(counted_words))}, {"by_deed", by_deed},
                         {"judged", deed_judged}, {"did_meant_share", ratio(static_cast<double>(did), static_cast<double>(deed_judged))},
                         {"did_meant_liked_share", ratio(static_cast<double>(liked_did), static_cast<double>(liked_judged))},
                         {"orders_judged", named_judged}, {"did_ordered_share", ratio(static_cast<double>(named_did), static_cast<double>(named_judged))},
                         {"two_word_call_share", ratio(static_cast<double>(second_words), static_cast<double>(callers))},
                         {"agreed", got.agreed}, {"witnessed", got.witnessed}, {"inherited", got.inherited},
                         {"confirmed", got.confirmed}, {"overridden", got.overridden}, {"refused", got.refused}};
            }
            const Simulation::LexiconTally& made = world.lexicon_tally()[static_cast<std::size_t>(species)];
            lexicon = {{"holders_share", ratio(static_cast<double>(holders), static_cast<double>(alive))},
                       {"mean_words", ratio(static_cast<double>(words), static_cast<double>(alive))},
                       {"spoke_word_share", ratio(static_cast<double>(spoke), static_cast<double>(alive))},
                       {"heard_known_share", ratio(static_cast<double>(heard), static_cast<double>(alive))},
                       {"agreement", ratio(static_cast<double>(agreeing), static_cast<double>(counted))}, {"by_thing", agreement},
                       {"judged", judged}, {"heeded_share", ratio(static_cast<double>(heeded), static_cast<double>(judged))},
                       {"acted_good_share", ratio(static_cast<double>(acted_good), static_cast<double>(judged))},
                       {"acted_same_share", ratio(static_cast<double>(acted_same), static_cast<double>(judged))},
                       {"heeded_by_chance_near", near_chance_nearer}, {"acted_good_by_chance_near", near_chance_good},
                       {"acted_same_by_chance_near", nearby > 0 ? Json(static_cast<double>(nearby_same) / static_cast<double>(nearby)) : Json(nullptr)},
                       {"heeded_by_chance", chance_nearer}, {"acted_good_by_chance", chance_good}, {"acted_same_by_chance", chance_same},
                       {"duty_mean", ratio(duty_sum, static_cast<double>(alive))}, {"told_by_liked", liked},
                       {"obeyed_liked_share", ratio(static_cast<double>(liked_same), static_cast<double>(liked))},
                       {"obeyed_others_share", ratio(static_cast<double>(unliked_same), static_cast<double>(unliked))},
                       {"obeyed_dutiful_share", ratio(static_cast<double>(dutiful_same), static_cast<double>(dutiful))},
                       {"obeyed_rebel_share", ratio(static_cast<double>(rebel_same), static_cast<double>(rebel))},
                       {"things_found_good", ratio(static_cast<double>(knows_good), static_cast<double>(alive))},
                       {"things_found_bad", ratio(static_cast<double>(knows_bad), static_cast<double>(alive))},
                       {"agreed", made.agreed}, {"witnessed", made.witnessed}, {"inherited", made.inherited},
                       {"confirmed", made.confirmed}, {"overridden", made.overridden}, {"refused", made.refused}};
        }
        result[std::string(species_name(species))] = {
            {"messages", [&] {  // since loaded (see MESSAGE_UNITS): how long, of what, in what order, and whether order matters
                 const Simulation::MessageTally& got = world.message_tally()[static_cast<std::size_t>(species)];
                 static constexpr std::array<const char*, UNIT_CHOICES> UNITS = {"stop", "sound_1", "sound_2", "sound_3", "sound_4", "sound_5", "thing_word", "deed_word", "name", "concept_word"};
                 static constexpr std::array<const char*, 4> WORDS = {"thing_word", "deed_word", "name", "concept_word"};
                 Json units = Json::object();
                 for (int unit = 0; unit < UNIT_CHOICES; ++unit) units[UNITS[static_cast<std::size_t>(unit)]] = got.by_unit[static_cast<std::size_t>(unit)];
                 // How much a unit tells of the next: their mutual information, in bits, against none by chance.
                 double total = 0.0;
                 std::array<double, UNIT_KINDS> rows{}, cols{};
                 for (int a = 0; a < UNIT_KINDS; ++a) {
                     for (int b = 0; b < UNIT_KINDS; ++b) {
                         const double n = static_cast<double>(got.pairs[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)]);
                         total += n;
                         rows[static_cast<std::size_t>(a)] += n;
                         cols[static_cast<std::size_t>(b)] += n;
                     }
                 }
                 double bits = 0.0;
                 for (int a = 0; a < UNIT_KINDS && total > 0; ++a) {
                     for (int b = 0; b < UNIT_KINDS; ++b) {
                         const double n = static_cast<double>(got.pairs[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)]);
                         if (n > 0) bits += n / total * std::log2(n * total / (rows[static_cast<std::size_t>(a)] * cols[static_cast<std::size_t>(b)]));
                     }
                 }
                 // The same, leaving out a unit followed by its own kind again: what is left is change, not repetition.
                 const auto changed_bits = [&](bool by_chance) {
                     double n_all = 0.0;
                     std::array<double, UNIT_KINDS> r{}, c{};
                     for (int x = 0; x < UNIT_KINDS; ++x) {
                         for (int y = 0; y < UNIT_KINDS; ++y) {
                             if (x == y) continue;
                             const double n = static_cast<double>(got.pairs[static_cast<std::size_t>(x)][static_cast<std::size_t>(y)]);
                             n_all += n;
                             r[static_cast<std::size_t>(x)] += n;
                             c[static_cast<std::size_t>(y)] += n;
                         }
                     }
                     if (n_all <= 0) return 0.0;
                     if (by_chance) {  // Miller-Madow, as above, over the cells that may be filled
                         int used_r = 0, used_c = 0;
                         for (int k = 0; k < UNIT_KINDS; ++k) {
                             used_r += r[static_cast<std::size_t>(k)] > 0;
                             used_c += c[static_cast<std::size_t>(k)] > 0;
                         }
                         return std::max(0, used_r - 1) * std::max(0, used_c - 1) / (2.0 * n_all * std::log(2.0));
                     }
                     double mi = 0.0;
                     for (int x = 0; x < UNIT_KINDS; ++x) {
                         for (int y = 0; y < UNIT_KINDS; ++y) {
                             const double n = static_cast<double>(got.pairs[static_cast<std::size_t>(x)][static_cast<std::size_t>(y)]);
                             if (x != y && n > 0) mi += n / n_all * std::log2(n * n_all / (r[static_cast<std::size_t>(x)] * c[static_cast<std::size_t>(y)]));
                         }
                     }
                     return mi;
                 };
                 long long repeats = 0;
                 for (int k = 0; k < UNIT_KINDS; ++k) repeats += got.pairs[static_cast<std::size_t>(k)][static_cast<std::size_t>(k)];
                 Json orders = Json::array();
                 for (int a = 0; a < 4; ++a) {
                     for (int b = 0; b < 4; ++b) {
                         const long long n = got.word_pairs[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)];
                         if (n > 0) orders.push_back({{"first", WORDS[static_cast<std::size_t>(a)]}, {"then", WORDS[static_cast<std::size_t>(b)]}, {"count", n}});
                     }
                 }
                 return Json{{"calls", got.calls}, {"with_units_share", ratio(static_cast<double>(got.with_units), static_cast<double>(got.calls))},
                             {"units_per_call", ratio(static_cast<double>(got.units), static_cast<double>(got.calls))}, {"units", units},
                             {"unit_pairs", static_cast<long long>(total)}, {"next_unit_bits", bits},
                             {"next_unit_bits_by_chance", [&] {  // what so few pairs would show of none (Miller-Madow)
                                  int used_rows = 0, used_cols = 0;
                                  for (int k = 0; k < UNIT_KINDS; ++k) {
                                      used_rows += rows[static_cast<std::size_t>(k)] > 0;
                                      used_cols += cols[static_cast<std::size_t>(k)] > 0;
                                  }
                                  return total > 0 ? std::max(0, used_rows - 1) * std::max(0, used_cols - 1) / (2.0 * total * std::log(2.0)) : 0.0;
                              }()},
                             {"repeat_share", ratio(static_cast<double>(repeats), total)}, {"next_unit_bits_without_repeats", changed_bits(false)},
                             {"next_unit_bits_without_repeats_by_chance", changed_bits(true)},
                             {"word_orders", orders}, {"order_judged", got.order_judged},
                             {"order_influence", ratio(got.order_moved, static_cast<double>(got.order_judged))},
                             {"agreement", {{"judged", got.agree_judged}, {"agreed_share", ratio(static_cast<double>(got.agreed), static_cast<double>(got.agree_judged))},
                                            {"disagreed_share", ratio(static_cast<double>(got.disagreed), static_cast<double>(got.agree_judged))},
                                            {"credited", got.agree_credited}, {"mean_credit", ratio(got.agree_credit, static_cast<double>(got.agree_credited))}}},
                             {"order_by_who", [&] {  // whether one order holds within a speaker, a realm, or mother and young
                                  // The share of a pair said its more usual way, against that share by chance (each way
                                  // equally likely: the expected majority of n fair coin tosses), so a habit that differs
                                  // from speaker to speaker or realm to realm shows even when the species totals are even.
                                  const auto chance_majority = [](int n) {
                                      double expected = 0.0, p = std::pow(0.5, n);  // binomial(n, k) / 2^n, from k = 0
                                      for (int k = 0; k <= n; ++k) {
                                          expected += p * std::max(k, n - k) / n;
                                          p = p * (n - k) / (k + 1);
                                      }
                                      return expected;
                                  };
                                  std::vector<const Bitzkey*> speakers;
                                  for (const auto& agent : world.agents()) {
                                      if (agent->species == species && agent->alive()) speakers.push_back(agent.get());
                                  }
                                  Json pairs = Json::array();
                                  for (int a = 0; a < 4; ++a) {
                                      for (int b = a + 1; b < 4; ++b) {
                                          const auto way = [&](const Bitzkey& one) {
                                              return std::pair<long long, long long>{one.word_orders[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)],
                                                                                     one.word_orders[static_cast<std::size_t>(b)][static_cast<std::size_t>(a)]};
                                          };
                                          const auto judge = [&](const std::vector<std::pair<long long, long long>>& counts, long long least) {
                                              double seen = 0.0, chance = 0.0;
                                              int judged = 0, leaning = 0;
                                              for (const auto& [ab, ba] : counts) {
                                                  const long long n = ab + ba;
                                                  if (n < least) continue;
                                                  ++judged;
                                                  seen += static_cast<double>(std::max(ab, ba)) / static_cast<double>(n);
                                                  chance += n <= 1000 ? chance_majority(static_cast<int>(n)) : 0.5 + 0.3989 / std::sqrt(static_cast<double>(n));
                                                  leaning += std::abs(static_cast<double>(ab - ba)) / std::sqrt(static_cast<double>(n)) > 1.96;
                                              }
                                              return Json{{"judged", judged}, {"majority_share", judged ? seen / judged : 0.0},
                                                          {"by_chance", judged ? chance / judged : 0.0}, {"leaning_share", judged ? static_cast<double>(leaning) / judged : 0.0},
                                                          {"leaning_by_chance", 0.05}};
                                          };
                                          std::vector<std::pair<long long, long long>> by_speaker;
                                          std::map<int, std::pair<long long, long long>> realms;
                                          long long total = 0, ab_all = 0;
                                          for (const Bitzkey* one : speakers) {
                                              const auto [ab, ba] = way(*one);
                                              if (ab + ba == 0) continue;
                                              by_speaker.push_back({ab, ba});
                                              total += ab + ba;
                                              ab_all += ab;
                                              if (one->realm >= 0) {
                                                  realms[one->realm].first += ab;
                                                  realms[one->realm].second += ba;
                                              }
                                          }
                                          if (total == 0) continue;
                                          std::vector<std::pair<long long, long long>> by_realm;
                                          for (const auto& [realm, counts] : realms) by_realm.push_back(counts);
                                          // Mother and young, both living and each with the pair said at least 5 times: whether
                                          // the young leans the way its mother does, against a half by chance.
                                          int families = 0, same = 0;
                                          for (const Bitzkey* one : speakers) {
                                              const auto [ab, ba] = way(*one);
                                              if (ab + ba < 5 || ab == ba || one->mother < 0) continue;
                                              const Bitzkey* mother = world.find_agent(one->mother);
                                              if (mother == nullptr || !mother->alive()) continue;
                                              const auto [mab, mba] = way(*mother);
                                              if (mab + mba < 5 || mab == mba) continue;
                                              ++families;
                                              same += (ab > ba) == (mab > mba);
                                          }
                                          pairs.push_back({{"words", std::string(WORDS[static_cast<std::size_t>(a)]) + "+" + WORDS[static_cast<std::size_t>(b)]},
                                                           {"said", total}, {"first_way_share", static_cast<double>(ab_all) / static_cast<double>(total)},
                                                           {"by_speaker", judge(by_speaker, 8)}, {"by_realm", judge(by_realm, 30)},
                                                           {"mother_and_young", {{"judged", families}, {"same_way_share", families ? static_cast<double>(same) / families : 0.0}, {"by_chance", 0.5}}}});
                                      }
                                  }
                                  return pairs;
                              }()}};
             }()},
            {"influence", [&] {  // since loaded (see INFLUENCE_JOY): how far calls moved what their hearers chose
                 const Simulation::InfluenceTally& got = world.influence_tally()[static_cast<std::size_t>(species)];
                 static constexpr std::array<const char*, 5> KINDS = {"no_word", "thing_word", "deed_word", "name", "concept_word"};
                 Json by_kind = Json::object(), by_sound = Json::array();
                 for (std::size_t kind = 0; kind < 5; ++kind) {
                     by_kind[KINDS[kind]] = {{"hearers", got.kind_count[kind]}, {"mean", ratio(got.kind_sum[kind], static_cast<double>(got.kind_count[kind]))}};
                     by_sound.push_back({{"hearers", got.sound_count[kind]}, {"mean", ratio(got.sound_sum[kind], static_cast<double>(got.sound_count[kind]))}});
                 }
                 return Json{{"deaf", DEAF != 0}, {"hearers_credited", got.credited}, {"mean_influence", ratio(got.sum, static_cast<double>(got.credited))},
                             {"moved_share", ratio(static_cast<double>(got.moved), static_cast<double>(got.credited))},
                             {"by_what_the_call_held", by_kind}, {"by_first_sound", by_sound}};
             }()},
            {"comprehension", [&] {  // since loaded, measuring only: did the call's content, not its finger, make hearers expect what was pointed at
                 Json out = Json::object();
                 for (int finger = 0; finger < 2; ++finger) {
                     const Simulation::ComprehensionTally& got = world.comprehension_tally()[static_cast<std::size_t>(species)][static_cast<std::size_t>(finger)];
                     const double n = static_cast<double>(got.judged);
                     const double lift = n > 0 ? (got.pointed - got.others) / n : 0.0;  // none judged yet: none, not a null as a number
                     const double spread = n > 1 ? std::sqrt(std::max(0.0, got.lift_sq / n - lift * lift)) : 0.0;
                     out[finger ? "finger_seen" : "finger_unseen"] = {{"judged", got.judged}, {"pointed_thing_change", ratio(got.pointed, n)},
                         {"other_things_change", ratio(got.others, n)}, {"lift", lift}, {"lift_se", n > 1 ? spread / std::sqrt(n) : 0.0},
                         {"mean_abs_change", ratio(got.shift, n)}, {"choice_moved", ratio(got.moved, n)}};
                 }
                 return out;
             }()},
            {"volume", [&] {  // see VOLUME: calls (since counted) by how they were voiced and how loud, with shares
                 const Simulation::VolumeTally& got = world.volume_tally()[static_cast<std::size_t>(species)];
                 const char* voices[4] = {"brain", "word", "instinct", "forced"};
                 const char* volumes[4] = {"whisper", "speak", "shout", "scream"};
                 Json out = Json::object();
                 std::array<long long, 4> all{};
                 const auto row = [&](const std::array<long long, 4>& n) {
                     long long total = 0;
                     for (const long long c : n) total += c;
                     Json r = {{"calls", total}};
                     for (std::size_t v = 0; v < 4; ++v) r[volumes[v]] = ratio(static_cast<double>(n[v]), static_cast<double>(total));
                     return r;
                 };
                 for (std::size_t voice = 0; voice < 4; ++voice) {
                     out[voices[voice]] = row(got[voice]);
                     for (std::size_t v = 0; v < 4; ++v) all[v] += got[voice][v];
                 }
                 out["all"] = row(all);
                 return out;
             }()},
            {"wish_words", [&] {  // see WISH_WORDS: of the living, how many hold a word for each wish, and how many hold the commonest
                 const Simulation::WishWordTally& got = world.wish_word_tally()[static_cast<std::size_t>(species)];
                 Json by_wish = Json::object();
                 for (int wish = 0; wish < WISHES; ++wish) {
                     std::map<int, long long> words;
                     std::map<int, std::map<int, long long>> herd_words;  // by group (realm): its holders' words
                     long long holders = 0;
                     for (const Bitzkey* one : world.living()) {
                         if (one->species != species || one->wish_sure[static_cast<std::size_t>(wish)] < 0.2) continue;
                         ++holders;
                         ++words[one->wish_word[static_cast<std::size_t>(wish)]];
                         if (one->realm >= 0) ++herd_words[one->realm][one->wish_word[static_cast<std::size_t>(wish)]];
                     }
                     // Herd agreement: in each group with two or more holders, the share holding that group's commonest
                     // word, pooled; and how many different words those groups' commonest are. High agreement within
                     // herds with many herd words is dialects; low agreement within herds is the words wearing away.
                     long long in_herds = 0, herd_top = 0, herds = 0;
                     std::set<int> herd_commonest;
                     for (const auto& [group, held] : herd_words) {
                         long long n = 0, most = 0;
                         int best = -1;
                         for (const auto& [word, count] : held) { n += count; if (count > most) { most = count; best = word; } }
                         if (n < 2) continue;
                         ++herds;
                         in_herds += n;
                         herd_top += most;
                         herd_commonest.insert(best);
                     }
                     long long top = 0;
                     int top_word = -1;
                     for (const auto& [word, count] : words) if (count > top) { top = count; top_word = word; }
                     std::string said;
                     if (top_word >= 0) {  // another species' word (see LexiconWord::voice) named by its voice
                         const int voice = top_word / Simulation::WORD_KEYS, sounds = top_word % Simulation::WORD_KEYS;
                         if (voice > 0) said = std::string(voice == static_cast<int>(Species::Predator) ? "predator:" : voice == static_cast<int>(Species::Omnivore) ? "omnivore:" : "grazer:");
                         said += std::to_string(sounds / 36 + 1);
                         const int a = sounds / 6 % 6, b = sounds % 6;
                         if (a > 0) said += "-" + std::to_string(a);
                         if (a > 0 && b > 0) said += "-" + std::to_string(b);
                     }
                     by_wish[std::string(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5))] = {
                         {"holders", holders}, {"words", words.size()}, {"commonest", said},
                         {"commonest_share", ratio(static_cast<double>(top), static_cast<double>(holders))},
                         {"herds", {{"herds", herds}, {"holders", in_herds}, {"agreement", ratio(static_cast<double>(herd_top), static_cast<double>(in_herds))},
                                    {"words", herd_commonest.size()}}},
                         {"recognised", {{"hearers", got.by_recognised[static_cast<std::size_t>(wish)]},
                                         {"met_share", ratio(static_cast<double>(got.by_recognised_met[static_cast<std::size_t>(wish)]), static_cast<double>(got.by_recognised[static_cast<std::size_t>(wish)]))}}},
                         {"not_recognised", {{"hearers", got.by_unrecognised[static_cast<std::size_t>(wish)]},
                                             {"met_share", ratio(static_cast<double>(got.by_unrecognised_met[static_cast<std::size_t>(wish)]), static_cast<double>(got.by_unrecognised[static_cast<std::size_t>(wish)]))}}}};
                 }
                 return Json{{"on", WISH_WORDS > 0}, {"met_in_window", got.met},
                             {"recognised", {{"hearers", got.recognised}, {"met_share", ratio(static_cast<double>(got.recognised_met), static_cast<double>(got.recognised))}}},
                             {"not_recognised", {{"hearers", got.unrecognised}, {"met_share", ratio(static_cast<double>(got.unrecognised_met), static_cast<double>(got.unrecognised))}}},
                             {"by_wish", by_wish},
                             {"pairs", [&] {  // since loaded (see WISH_THING): wish-and-thing pairs said, and how their hearers did
                                  auto cell = [&](int known, int recognised) {
                                      const auto k = static_cast<std::size_t>(known), r = static_cast<std::size_t>(recognised);
                                      return Json{{"hearers", got.pair_hearers[k][r]}, {"met_share", ratio(static_cast<double>(got.pair_met[k][r]), static_cast<double>(got.pair_hearers[k][r]))}};
                                  };
                                  return Json{{"said", got.pairs_said}, {"thing_words_taught", got.pair_words_taught},
                                              {"knew_both", cell(1, 1)}, {"knew_wish_only", cell(0, 1)}, {"knew_thing_only", cell(1, 0)}, {"knew_neither", cell(0, 0)}};
                              }()},
                             {"by_voice", [&] {  // since loaded: hearers judged on the first turn, by how the caller voiced its call
                                  Json voices = Json::object();
                                  const char* names[4] = {"brain", "word", "instinct", "forced"};
                                  for (std::size_t v = 0; v < 4; ++v) {
                                      auto part = [&](const std::array<long long, WISHES>& n, const std::array<long long, WISHES>& m, int only) {
                                          long long hearers = 0, met = 0;
                                          for (int w = 0; w < WISHES; ++w) if (only < 0 || w == only) { hearers += n[static_cast<std::size_t>(w)]; met += m[static_cast<std::size_t>(w)]; }
                                          return Json{{"hearers", hearers}, {"met_share", ratio(static_cast<double>(met), static_cast<double>(hearers))}};
                                      };
                                      voices[names[v]] = {
                                          {"recognised", part(got.voice_recognised[v], got.voice_recognised_met[v], -1)},
                                          {"not_recognised", part(got.voice_unrecognised[v], got.voice_unrecognised_met[v], -1)},
                                          {"breed", {{"recognised", part(got.voice_recognised[v], got.voice_recognised_met[v], WishBreed)},
                                                     {"not_recognised", part(got.voice_unrecognised[v], got.voice_unrecognised_met[v], WishBreed)}}}};
                                  }
                                  return voices;
                              }()},
                             {"trust", [&] {  // see TRUST_WEIGHT: the living's trust in speakers, and hearers since loaded by their trust in the caller
                                  long long judged = 0, trusted = 0, distrusted = 0, holders = 0, alive = 0;
                                  double total = 0.0;
                                  for (const Bitzkey* one : world.living()) {
                                      if (one->species != species) continue;
                                      ++alive;
                                      bool any = false;
                                      for (std::size_t slot = 0; slot < one->trust_who.size(); ++slot) {
                                          if (one->trust_who[slot] < 0) continue;
                                          any = true;
                                          ++judged;
                                          total += one->trust[slot];
                                          trusted += one->trust[slot] > 0.6;
                                          distrusted += one->trust[slot] < 0.4;
                                      }
                                      holders += any;
                                  }
                                  Json bands = Json::object();
                                  const char* band_names[3] = {"distrusted", "neutral", "trusted"};
                                  for (std::size_t band = 0; band < 3; ++band) {
                                      auto part = [&](std::size_t recognised) {
                                          return Json{{"hearers", got.trust_hearers[recognised][band]},
                                                      {"met_share", ratio(static_cast<double>(got.trust_met[recognised][band]), static_cast<double>(got.trust_hearers[recognised][band]))}};
                                      };
                                      bands[band_names[band]] = {{"recognised", part(1)}, {"not_recognised", part(0)}};
                                  }
                                  return Json{{"judging_share", ratio(static_cast<double>(holders), static_cast<double>(alive))},
                                              {"speakers_judged", judged}, {"mean_trust", ratio(total, static_cast<double>(judged))},
                                              {"trusted_share", ratio(static_cast<double>(trusted), static_cast<double>(judged))},
                                              {"distrusted_share", ratio(static_cast<double>(distrusted), static_cast<double>(judged))},
                                              {"by_trust", bands}};
                              }()},
                             {"by_caller", [&] {  // since loaded: hearers judged on the first turn, by whether the caller was its own species
                                  Json kinds = Json::object();
                                  // own_species is own dialect and other dialects together (see DIALECT_DIFFERENCE)
                                  const char* names[4] = {"own_dialect", "other_dialect", "other_species", "own_species"};
                                  for (std::size_t k = 0; k < 4; ++k) {
                                      auto sum = [&](const auto& rows) {  // own_species: the first two rows together
                                          if (k < 3) return rows[k];
                                          std::array<long long, WISHES> both{};
                                          for (std::size_t w = 0; w < both.size(); ++w) both[w] = rows[0][w] + rows[1][w];
                                          return both;
                                      };
                                      auto part = [&](const std::array<long long, WISHES>& n, const std::array<long long, WISHES>& m, int only) {
                                          long long hearers = 0, met = 0;
                                          for (int w = 0; w < WISHES; ++w) if (only < 0 || w == only) { hearers += n[static_cast<std::size_t>(w)]; met += m[static_cast<std::size_t>(w)]; }
                                          return Json{{"hearers", hearers}, {"met_share", ratio(static_cast<double>(met), static_cast<double>(hearers))}};
                                      };
                                      Json wishes = Json::object();
                                      for (int w = 0; w < WISHES; ++w) {
                                          wishes[std::string(OUTPUTS[static_cast<std::size_t>(WISH + w)].substr(5))] = {
                                              {"recognised", part(sum(got.kin_recognised), sum(got.kin_recognised_met), w)},
                                              {"not_recognised", part(sum(got.kin_unrecognised), sum(got.kin_unrecognised_met), w)}};
                                      }
                                      kinds[names[k]] = {{"recognised", part(sum(got.kin_recognised), sum(got.kin_recognised_met), -1)},
                                                         {"not_recognised", part(sum(got.kin_unrecognised), sum(got.kin_unrecognised_met), -1)},
                                                         {"by_wish", wishes}};
                                  }
                                  return kinds;
                              }()}};
             }()},
            {"mating_call", [&] {  // since loaded, the living, the dead and those gone alike (see BLIND_BREEDING)
                 Simulation::MatingTally all = world.mating_departed()[static_cast<std::size_t>(species)];
                 for (const auto& held : world.agents()) {
                     if (held->species == species) all.add(*held);
                 }
                 const auto& tries = all.tries;
                 const auto& bred = all.bred;
                 const auto& wishes = all.wishes;
                 const auto& sounds = all.sounds;
                 std::array<long long, 2> calls{};
                 for (std::size_t k = 0; k < 2; ++k)
                     for (std::size_t s = 0; s < 5; ++s) calls[k] += sounds[k][s];
                 // How much a call's first sound tells whether its caller was ready to breed, in bits, and that by chance
                 // (the bias of a table this size with no tie at all, about (cells - 1) / (2 n ln 2)).
                 double bits = 0.0;
                 const double n = static_cast<double>(calls[0] + calls[1]);
                 for (std::size_t k = 0; k < 2; ++k)
                     for (std::size_t s = 0; s < 5; ++s) {
                         const double cell = static_cast<double>(sounds[k][s]);
                         double col = 0.0;
                         for (std::size_t r = 0; r < 2; ++r) col += static_cast<double>(sounds[r][s]);
                         if (cell > 0) bits += cell / n * std::log2(cell * n / (static_cast<double>(calls[k]) * col));
                     }
                 Json first_sounds = Json::object();
                 for (std::size_t k = 0; k < 2; ++k) {
                     Json row = Json::array();
                     for (std::size_t s = 0; s < 5; ++s) row.push_back(sounds[k][s]);
                     first_sounds[k ? "ready" : "not_ready"] = row;
                 }
                 return Json{{"blind_breeding", BLIND_BREEDING > 0},
                             {"wished_matings", {{"taught_callers", all.wished_matings}, {"taught_hearers", all.wished_comings}}},  // see WISHED_MATING_JOY
                             {"tries", {{"after_a_call_from_the_one_asked", tries[1]}, {"unprompted", tries[0]}}},
                             {"success_share", {{"after_a_call_from_the_one_asked", ratio(static_cast<double>(bred[1]), static_cast<double>(tries[1]))},
                                                {"unprompted", ratio(static_cast<double>(bred[0]), static_cast<double>(tries[0]))}}},
                             {"calls", {{"ready", calls[1]}, {"not_ready", calls[0]}}},
                             {"breed_wish_share", {{"ready", ratio(static_cast<double>(wishes[1]), static_cast<double>(calls[1]))},
                                                   {"not_ready", ratio(static_cast<double>(wishes[0]), static_cast<double>(calls[0]))}}},
                             {"first_sound_by_readiness", first_sounds},
                             {"sound_tells_readiness_bits", n > 0 ? Json(bits) : Json(nullptr)},
                             {"by_chance_bits", n > 0 ? Json(4.0 / (2.0 * n * std::log(2.0))) : Json(nullptr)}};
             }()},
            {"cue_desire", [&] {  // since loaded (see CUE_DESIRE): choices made having heard a sound, wanting, doing it, paid
                 const Simulation::CueTally& got = world.cue_tally()[static_cast<std::size_t>(species)];
                 const double heard = static_cast<double>(got.heard);
                 return Json{{"on", CUE_DESIRE > 0}, {"blind", CUE_BLIND > 0}, {"heard", got.heard}, {"wanting_share", ratio(static_cast<double>(got.wanted), heard)},
                             {"did_wanted_share", ratio(static_cast<double>(got.done), static_cast<double>(got.wanted))},
                             {"paid_share_of_done", ratio(static_cast<double>(got.paid), static_cast<double>(got.done))}};
             }()},
            {"initiative", [&] {  // see BABBLE and ANSWERED_JOY
                 const Simulation::InitiativeTally& got = world.initiative_tally()[static_cast<std::size_t>(species)];
                 return Json{{"calls", got.calls}, {"babbled", got.babbled}, {"babble_share", ratio(static_cast<double>(got.babbled), static_cast<double>(got.calls))},
                             {"babble_addressed", got.babble_addressed}, {"answered_back", got.answered_back}, {"answered_heeded", got.answered_heeded},
                             {"answered_per_call", ratio(static_cast<double>(got.answered_back + got.answered_heeded), static_cast<double>(got.calls))}};
             }()},
            {"choices", choices}, {"cues", cues}, {"lexicon", lexicon}, {"names", names}, {"deeds", deeds}, {"naming", naming}, {"calling_share", ratio(static_cast<double>(made), static_cast<double>(choices))}, {"calls", calls}, {"lift_spread", spread},
            {"call_lengths", {{"one", lengths[0]}, {"two", lengths[1]}, {"three", lengths[2]}}}, {"utterances", table},
            {"first_sound_holds", holds}, {"habit_pull", habit_calls > 0 ? Json(habit_pull / static_cast<double>(habit_calls)) : Json(nullptr)},
            {"speak_as_heard", understood_calls > 0 ? Json(understood / static_cast<double>(understood_calls)) : Json(nullptr)},
            {"addressing", {{"calls", address.calls}, {"share_of_calls", ratio(static_cast<double>(address.calls), static_cast<double>(made))},
                            {"reached_share", ratio(static_cast<double>(address.reached), static_cast<double>(address.calls))},
                            {"hearers_addressed_share", ratio(static_cast<double>(address.hearers), static_cast<double>(choices))},
                            {"words_said_back", address.said_back}, {"said_back_share_of_addressed", ratio(static_cast<double>(address.said_back), static_cast<double>(address.hearers))},
                            {"guessed_right_share", ratio(static_cast<double>(address.guessed), static_cast<double>(address.said_back))},
                            {"wrong_guesses_corrected", address.corrected}, {"retries", address.retries}, {"retry_share_of_addressed", ratio(static_cast<double>(address.retries), static_cast<double>(address.calls))},
                            {"retries_compelled_share", ratio(static_cast<double>(address.compelled), static_cast<double>(address.retries))},
                            {"understood_addressed", address.understood_calls > 0 ? Json(address.understood / static_cast<double>(address.understood_calls)) : Json(nullptr)},
                            {"understood_broadcast", address.broadcast_understood_calls > 0 ? Json(address.broadcast_understood / static_cast<double>(address.broadcast_understood_calls)) : Json(nullptr)}}},
            {"conventions", {{"neighbour_pairs", pairs}, {"neighbours_same", ratio(static_cast<double>(same), static_cast<double>(pairs))},
                             {"parent_young_pairs", kin_pairs}, {"parent_young_same", ratio(static_cast<double>(kin_same), static_cast<double>(kin_pairs))},
                             {"same_by_chance", made > 0 ? Json(same_by_chance) : Json(nullptr)}}},
            {"dialects", {{"groups_differ", spoken ? Json(*spoken) : Json(nullptr)}, {"by_chance", spoken ? Json(shuffled) : Json(nullptr)}}}};
        // Intent, since the world began or was loaded: of those who heard a call with an intent, the share who then did
        // what their caller most wished, against chance (as often as each intent came, times as often as each deed was done).
        const Simulation::IntentTally& tally = world.intent_tally()[static_cast<std::size_t>(species)];
        Json intended = Json::object(), done = Json::object();
        double intent_chance = 0.0;
        for (int wish = 0; wish < WISHES; ++wish) {
            const std::string name(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5));  // past "wish_"
            intended[name] = tally.intended[static_cast<std::size_t>(wish)];
            done[name] = tally.done[static_cast<std::size_t>(wish)];
            if (tally.hearers > 0) {
                intent_chance += static_cast<double>(tally.intended[static_cast<std::size_t>(wish)]) / static_cast<double>(tally.hearers) *
                                 static_cast<double>(tally.done[static_cast<std::size_t>(wish)]) / static_cast<double>(tally.hearers);
            }
        }
        result[std::string(species_name(species))]["intent"] = {
            {"hearers", tally.hearers}, {"met", ratio(static_cast<double>(tally.met), static_cast<double>(tally.hearers))},
            {"by_chance", tally.hearers > 0 ? Json(intent_chance) : Json(nullptr)}, {"intended", intended}, {"done", done},
            {"by_wish", [&] {  // of hearers of a caller with each wish, the share who did it, against the share who did it of all hearers
                 Json out = Json::object();
                 for (int wish = 0; wish < WISHES; ++wish) {
                     const auto at = static_cast<std::size_t>(wish);
                     out[std::string(OUTPUTS[static_cast<std::size_t>(WISH + wish)].substr(5))] = {
                         {"hearers", tally.intended[at]}, {"met_share", ratio(static_cast<double>(tally.met_by[at]), static_cast<double>(tally.intended[at]))},
                         {"by_chance", ratio(static_cast<double>(tally.done[at]), static_cast<double>(tally.hearers))}};
                 }
                 return out;
             }()}};
        // Pointing, since the world began or was loaded: at each thing, how often its callers pointed, how much less
        // surprised by it their hearers then were, and which first sounds went with it; and how much the first sound
        // tells of the thing pointed at (mutual information, bits), against what as many calls would show by chance.
        const Simulation::PointTally& points = world.point_tally()[static_cast<std::size_t>(species)];
        Json things = Json::object();
        long long with_sound = 0;
        std::array<long long, CALL_COUNT> point_by_sound{};
        std::array<long long, OUTSIDE_SEEN> point_by_thing{};
        int things_used = 0, sounds_used = 0;
        for (int thing = 0; thing < OUTSIDE_SEEN; ++thing) {
            const auto at = static_cast<std::size_t>(thing);
            for (int sound = 0; sound < CALL_COUNT; ++sound) {
                point_by_thing[at] += points.sounds[at][static_cast<std::size_t>(sound)];
                point_by_sound[static_cast<std::size_t>(sound)] += points.sounds[at][static_cast<std::size_t>(sound)];
            }
            with_sound += point_by_thing[at];
            things_used += point_by_thing[at] > 0;
            if (points.points[at] == 0) continue;
            Json sounds = Json::array();
            for (const long long count : points.sounds[at]) sounds.push_back(count);
            things[std::string(OUTPUTS[static_cast<std::size_t>(POINT + thing)].substr(6))] = {  // past "point_"
                {"points", points.points[at]}, {"judged", points.judged[at]},
                {"understood", points.judged[at] > 0 ? Json(points.understood[at] / static_cast<double>(points.judged[at])) : Json(nullptr)},
                {"first_sounds", sounds}};
        }
        for (const long long count : point_by_sound) sounds_used += count > 0;
        double information = 0.0;
        for (std::size_t thing = 0; thing < point_by_thing.size(); ++thing) {
            for (std::size_t sound = 0; sound < point_by_sound.size(); ++sound) {
                const double joint = static_cast<double>(points.sounds[thing][sound]);
                if (joint <= 0) continue;
                information += joint / static_cast<double>(with_sound) *
                               std::log2(joint * static_cast<double>(with_sound) / (static_cast<double>(point_by_thing[thing]) * static_cast<double>(point_by_sound[sound])));
            }
        }
        const double chance_information = with_sound > 0 ? (things_used - 1) * (sounds_used - 1) / (2.0 * static_cast<double>(with_sound) * std::log(2.0)) : 0.0;
        result[std::string(species_name(species))]["pointing"] = {
            {"calls", points.calls}, {"things", things},
            {"sound_tells_thing_bits", with_sound > 0 ? Json(information) : Json(nullptr)},
            {"by_chance_bits", with_sound > 0 ? Json(chance_information) : Json(nullptr)},
            {"attend_chances", points.attend_chances},
            {"attended_share", points.attend_chances > 0 ? Json(points.attended / static_cast<double>(points.attend_chances)) : Json(nullptr)},
            {"forced_attends", points.forced},
            {"known_judged", points.known_judged},
            {"known_understood", points.known_judged > 0 ? Json(points.known_understood / static_cast<double>(points.known_judged)) : Json(nullptr)},
            {"stranger_judged", points.stranger_judged},
            {"stranger_understood", points.stranger_judged > 0 ? Json(points.stranger_understood / static_cast<double>(points.stranger_judged)) : Json(nullptr)}};
    }
    return {{"turn", world.turn()}, {"species", result}};
}

Json Probe::towns(Simulation& world) const {
    // Steps from the sea (four ways, wrapping east and west) of every land square, then how the works, the animals and
    // the plants spread over those steps: 1 is the shore.
    const int width = world.width(), height = world.height();
    std::vector<int> steps(static_cast<std::size_t>(width) * height, -1);
    std::vector<std::pair<int, int>> frontier;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            if (world.sea(x, y)) { steps[static_cast<std::size_t>(y) * width + x] = 0; frontier.emplace_back(x, y); }
        }
    }
    for (std::size_t at = 0; at < frontier.size(); ++at) {
        const auto [x, y] = frontier[at];
        const int here = steps[static_cast<std::size_t>(y) * width + x];
        for (const auto [dx, dy] : {std::pair{1, 0}, {-1, 0}, {0, 1}, {0, -1}}) {
            const int nx = (x + dx + width) % width, ny = y + dy;
            if (ny < 0 || ny >= height) continue;
            int& there = steps[static_cast<std::size_t>(ny) * width + nx];
            if (there < 0) { there = here + 1; frontier.emplace_back(nx, ny); }
        }
    }
    const auto step_at = [&](int x, int y) { return steps[static_cast<std::size_t>(y) * width + x]; };
    struct Spread {
        long long count = 0, at_sea = 0, shore = 0, closer = 0, inland = 0, distant = 0;  // 0, 1, 2-3, 4-8, more
        double sum = 0;
        void add(int step) {
            ++count;
            if (step < 0) step = 99;  // no sea anywhere
            if (step == 0) ++at_sea; else if (step == 1) ++shore; else if (step <= 3) ++closer; else if (step <= 8) ++inland; else ++distant;
            if (step > 0) sum += step;
        }
        Json json() const {
            const auto share = [&](long long part) { return count > 0 ? Json(static_cast<double>(part) / count) : Json(nullptr); };
            const long long ashore = count - at_sea;
            return {{"count", count}, {"at_sea", share(at_sea)}, {"shore", share(shore)}, {"two_three", share(closer)},
                    {"four_eight", share(inland)}, {"further", share(distant)}, {"mean_steps_ashore", ashore > 0 ? Json(sum / ashore) : Json(nullptr)}};
        }
    };
    Spread land, shelters, sites, roads, sheltered, builders, plants;
    std::map<std::string, Spread> by_species, by_terrain;
    std::map<std::string, Spread> shelters_by_band;  // north edge, north, middle, south, south edge
    const auto band = [&](int y) { const double at = static_cast<double>(y) / height;
        return at < 0.1 ? "north_edge" : at < 0.4 ? "north" : at < 0.6 ? "middle" : at < 0.9 ? "south" : "south_edge"; };
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int step = step_at(x, y);
            if (step != 0) land.add(step);
            if (world.shelter_at(x, y)) { shelters.add(step); shelters_by_band[band(y)].add(step); }
            if (world.site_at(x, y) > 0) sites.add(step);
            if (world.road_at(x, y)) roads.add(step);
        }
    }
    for (const Bitzkey* agent : world.living()) {
        const int step = step_at(agent->x, agent->y);
        if (agent->species == Species::Plant) { plants.add(step); continue; }
        by_species[std::string(species_name(agent->species))].add(step);
        by_terrain[std::string(terrain_name(agent->terrain))].add(step);
        if (world.safe_inside(*agent)) sheltered.add(step);
        if (agent->last_action == "built" || agent->last_action == "finished a shelter") builders.add(step);
    }
    const auto all = [](const std::map<std::string, Spread>& spreads) { Json out = Json::object(); for (const auto& [name, spread] : spreads) out[name] = spread.json(); return out; };
    return {{"turn", world.turn()}, {"land", land.json()}, {"shelters", shelters.json()}, {"shelters_by_band", all(shelters_by_band)},
            {"sites", sites.json()}, {"roads", roads.json()}, {"sheltered_animals", sheltered.json()}, {"building_now", builders.json()},
            {"plants", plants.json()}, {"animals_by_species", all(by_species)}, {"animals_by_terrain", all(by_terrain)}};
}

Json Probe::brain(Simulation& world, int identifier, bool weights) const {
    Bitzkey* agent = world.find_agent(identifier);
    if (!agent) throw std::out_of_range("no Bitzkey " + std::to_string(identifier) + " in the world now");
    if (!agent->brain) throw std::out_of_range("Bitzkey " + std::to_string(identifier) + " has no brain");
    world.sync_brain(*agent);  // as it now is, from the GPUs if it thinks there
    Json result = {{"id", identifier}, {"depth", agent->brain->depth()}, {"width", agent->brain->width()}};
    if (agent->has_last_senses) {
        const Values values = agent->brain->values(agent->last_senses);
        Json valued = Json::object();
        for (int action = 0; action < ACTION_COUNT; ++action) valued[std::string(ACTIONS[static_cast<std::size_t>(action)])] = values[static_cast<std::size_t>(action)];
        result["values"] = valued;  // what it makes of what it last sensed, every action, open or not
    }
    if (weights) result["weights"] = Json::parse(agent->brain->to_record().dump());
    return result;
}

Json Probe::skills(Simulation& world) const {
    Json result = Json::object();
    std::unordered_set<int> liars;  // held a liar by any living one who knows it
    for (const Bitzkey* agent : world.living()) {
        for (const Acquaintance& known : agent->known) {
            if (known.liar) liars.insert(known.identifier);
        }
    }
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        // Possessions and what they stir: hides worn, how well each kind of wearer is regarded, the envious, fighters,
        // thieves and the thefts they've done, and those held liars.
        std::array<std::size_t, 4> hides{};
        std::array<double, 4> regarded{};
        std::array<double, 3> desired{};
        std::size_t counted = 0, spare_tools = 0, spare_hides = 0;
        std::size_t envious = 0, fighting = 0, thieves = 0, thefts = 0, held_liars = 0, leaning = 0, tasted = 0, loving = 0;
        std::size_t living = 0, infants_taught = 0, elders_taught = 0, elders = 0, archers = 0, shot = 0;
        double skill = 0.0;
        std::array<std::size_t, CRAFT_COUNT> known{}, tried{}, mastered{};
        std::array<std::array<std::size_t, 6>, CRAFT_COUNT> sources{};  // of those who know it, how many came to it each way
        std::array<int, CRAFT_COUNT> chain{};
        std::array<std::size_t, WEAPON_NAMES.size()> wielding{};
        std::array<std::size_t, ARMOUR_NAMES.size()> wearing{};
        double oldest = 0;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            ++living;
            infants_taught += agent->infant_taught;
            elders_taught += agent->taught_by >= 0;
            elders += agent->age > AGEING * agent->lifespan;  // old enough to teach
            if (agent->lifespan > 0) oldest = std::max(oldest, agent->age / agent->lifespan);
            for (std::size_t craft = 0; craft < CRAFT_COUNT; ++craft) {
                known[craft] += (agent->crafts >> craft & 1) != 0;
                tried[craft] += agent->craft_tries[craft] > 0;
                if (!(agent->crafts >> craft & 1)) continue;
                ++sources[craft][static_cast<std::size_t>(agent->craft_source[craft])];
                mastered[craft] += agent->craft_tries[craft] >= CRAFT_TRIES;
                chain[craft] = std::max(chain[craft], agent->craft_chain[craft]);
            }
            ++wielding[static_cast<std::size_t>(agent->weapon)];
            ++wearing[static_cast<std::size_t>(agent->armour)];
            archers += agent->bow;
            if (agent->archery > 0) {  // any who have ever shot
                ++shot;
                skill += agent->archery;
            }
            const auto hide = static_cast<std::size_t>(std::clamp(agent->hide, 0, 3));
            ++hides[hide];
            regarded[hide] += agent->regarded;
            envious += world.envy_of(*agent) > 0;
            for (std::size_t kind = 0; kind < desired.size(); ++kind) desired[kind] += agent->desire[kind];
            ++counted;
            spare_tools += agent->spare_tools.size();
            spare_hides += agent->spare_hides.size();
            fighting += world.fight_of(agent->identifier) != nullptr;
            thieves += agent->thefts > 0;
            thefts += static_cast<std::size_t>(agent->thefts);
            held_liars += liars.contains(agent->identifier);
            leaning += agent->meat_lean > 0;
            tasted += agent->cooked_known > 0;
            loving += agent->cooked_known >= 1.0;
        }
        Json worn = Json::object(), esteem = Json::object();
        for (std::size_t hide = 0; hide < hides.size(); ++hide) {
            const std::string name = hide ? std::string(SPECIES[hide]) : std::string("none");
            worn[name] = hides[hide];
            esteem[name] = hides[hide] ? Json(regarded[hide] / static_cast<double>(hides[hide])) : Json(nullptr);
        }
        const Json possessions = {{"hides", worn}, {"regarded_by_hide", esteem}, {"envious", envious}, {"in_a_fight", fighting},
                                  {"thieves", thieves}, {"thefts", thefts}, {"held_liars", held_liars}, {"leaning_to_meat", leaning},
                                  {"tasted_cooked", tasted}, {"love_cooked", loving},
                                  {"mean_desire", {{"weapon", counted ? desired[WeaponDesire] / counted : 0.0},
                                                   {"armour", counted ? desired[ArmourDesire] / counted : 0.0},
                                                   {"bow", counted ? desired[BowDesire] / counted : 0.0}}},
                                  {"spare_tools", spare_tools}, {"spare_hides", spare_hides}};
        Json crafts = Json::object(), weapons = Json::object(), armours = Json::object();
        for (std::size_t craft = 0; craft < CRAFT_COUNT; ++craft) {
            crafts[std::string(ACTIONS[MakeBoneAxe + craft])] = {{"known", known[craft]}, {"tried", tried[craft]}, {"mastered", mastered[craft]}, {"unrecorded", sources[craft][0]},
                                                                 {"discovered", sources[craft][1]}, {"by_parent", sources[craft][2]}, {"by_elder", sources[craft][3]}, {"watched", sources[craft][4]}, {"tutored", sources[craft][5]}, {"longest_chain", chain[craft]}};
        }
        for (std::size_t weapon = 0; weapon < WEAPON_NAMES.size(); ++weapon) weapons[WEAPON_NAMES[weapon]] = wielding[weapon];
        for (std::size_t armour = 0; armour < ARMOUR_NAMES.size(); ++armour) armours[ARMOUR_NAMES[armour]] = wearing[armour];
        result[std::string(species_name(species))] = {{"living", living}, {"infants_taught", infants_taught}, {"taught_by_elder", elders_taught},
                                                      {"elders", elders}, {"oldest_share", oldest}, {"crafts", crafts},
                                                      {"wielding", weapons}, {"wearing", armours}, {"possessions", possessions},
                                                      {"archery", {{"bows", archers}, {"have_shot", shot}, {"mean_skill_of_those", shot > 0 ? Json(skill / static_cast<double>(shot)) : Json(nullptr)}}}};
    }
    int fires = 0, shelters = 0, sites = 0, arable = 0, roads = 0, road_works = 0, fertilized = 0;
    for (int y = 0; y < world.height(); ++y) {
        for (int x = 0; x < world.width(); ++x) {
            roads += world.road_at(x, y);
            road_works += world.road_work_at(x, y) > 0;
            fertilized += world.fertilized_at(x, y);
            fires += world.fire_at(x, y) > world.turn();
            shelters += world.shelter_at(x, y);
            sites += world.site_at(x, y) > 0;
            arable += world.arable_at(x, y);
        }
    }
    return {{"turn", world.turn()}, {"skills", result}, {"fights", world.fights().size()}, {"works", {{"arable", arable}, {"fertilized", fertilized}, {"fires", fires}, {"shelters", shelters}, {"sites", sites}, {"roads", roads}, {"roads_begun", road_works}, {"wagons", world.wagons().size()},
                                              {"wagons_hitched", std::count_if(world.wagons().begin(), world.wagons().end(), [](const auto& wagon) { return wagon.hitched_to >= 0; })}}}};
}

Json Probe::regard(Simulation& world) const {
    // What regard is doing: how close animals stay to those they know, and, of each animal's last choice with a hunter
    // in sight, how often it fled having heard a friend, an enemy, or a caller it doesn't know. The counts are since
    // this run began, and blows at its own kind can be read against chance, the share of each among those in sight.
    const auto share = [](long long part, long long whole) { return whole > 0 ? Json(static_cast<double>(part) / whole) : Json(nullptr); };
    const auto mean = [](double sum, long long count) { return count > 0 ? Json(sum / count) : Json(nullptr); };
    Json species_results = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        struct Tie {
            long long known = 0, in_reach = 0;
            double steps = 0;
        };
        std::array<Tie, 3> ties{};  // enemies, the rest, friends
        struct Heard {
            long long heard = 0, fled = 0;
        };
        std::array<Heard, 4> callers{};  // enemies, the rest it knows, friends, unknown
        long long hostile = 0, friendly = 0, held = 0;  // factions
        Tie dangerous, skilled;  // those it holds at half or more of either
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            for (const Acquaintance& known : agent->known) {
                const std::size_t kind = known.regard <= -REGARD_STRONG ? 0 : known.regard >= REGARD_STRONG ? 2 : 1;
                ties[kind].known += 1;
                const Bitzkey* other = world.find_agent(known.identifier);
                if (!other || !other->alive()) continue;
                ties[kind].in_reach += 1;
                ties[kind].steps += std::abs(other->x - agent->x) + std::abs(other->y - agent->y);
                for (Tie* held_as : {known.danger >= 0.5 ? &dangerous : nullptr, known.skill >= 0.5 ? &skilled : nullptr}) {
                    if (!held_as) continue;
                    held_as->in_reach += 1;
                    held_as->steps += std::abs(other->x - agent->x) + std::abs(other->y - agent->y);
                }
            }
            for (const Faction& faction : agent->factions) {
                held += 1;
                hostile += faction.regard <= -REGARD_STRONG;
                friendly += faction.regard >= REGARD_STRONG;
            }
            if (!agent->has_last_senses || agent->last_senses[SenseThreatCloseness] <= 0) continue;
            const Senses& senses = agent->last_senses;
            bool heard_any = false;
            for (int call = FirstCall; call < FirstCall + CALL_COUNT; ++call) heard_any = heard_any || senses[heard_sense(call, HeardLoudness)] > 0;
            if (!heard_any) continue;
            const double caller = senses[SenseCallerRegard];
            Heard& heard = callers[senses[SenseCallerKnown] <= 0 ? 3 : caller <= -REGARD_STRONG ? 0 : caller >= REGARD_STRONG ? 2 : 1];
            heard.heard += 1;
            heard.fled += agent->last_choice == Flee;
        }
        const auto tie = [&](std::size_t kind) {
            return Json{{"remembered", ties[kind].known}, {"alive", ties[kind].in_reach}, {"mean_steps_away", mean(ties[kind].steps, ties[kind].in_reach)}};
        };
        const auto caller = [&](std::size_t kind) { return Json{{"heard", callers[kind].heard}, {"fled", share(callers[kind].fled, callers[kind].heard)}}; };
        species_results[std::string(species_name(species))] = {
            {"enemies", tie(0)}, {"others", tie(1)}, {"friends", tie(2)},
            {"dangerous", {{"alive", dangerous.in_reach}, {"mean_steps_away", mean(dangerous.steps, dangerous.in_reach)}}},
            {"skilled", {{"alive", skilled.in_reach}, {"mean_steps_away", mean(skilled.steps, skilled.in_reach)}}},
            {"factions", {{"held", held}, {"hostile", hostile}, {"friendly", friendly}}},
            {"with_hunter_in_sight", {{"heard_enemy", caller(0)}, {"heard_other_known", caller(1)}, {"heard_friend", caller(2)}, {"heard_unknown", caller(3)}}}};
    }
    const auto count = [&](Simulation::RegardCount which) { return world.regard_counts[which].load(); };
    return {{"turn", world.turn()}, {"species", species_results},
            {"blows_since_start", {{"at_enemies", count(Simulation::BlowsEnemy)}, {"at_friends", count(Simulation::BlowsFriend)},
                                   {"at_own_kind", count(Simulation::KinBlows)},
                                   {"own_kind_share_at_enemies", share(count(Simulation::KinBlowsEnemy), count(Simulation::KinBlows))},
                                   {"own_kind_share_at_friends", share(count(Simulation::KinBlowsFriend), count(Simulation::KinBlows))},
                                   {"chance_of_enemy", share(count(Simulation::EnemiesInSight), count(Simulation::KinInSight))},
                                   {"chance_of_friend", share(count(Simulation::FriendsInSight), count(Simulation::KinInSight))}}},
            {"alerts_since_start", {{"heeded_from_friends", count(Simulation::AlertsFromFriends)}, {"heeded_from_others", count(Simulation::AlertsFromOthers)},
                                    {"refused_from_enemies", count(Simulation::AlertsRefused)}}}};
}

Json Probe::society(Simulation& world) const {
    // Whether groups and leaders are forming, by species. Each closeness is in steps, to be read against `strangers`, the
    // mean distance of unrelated animals of the species: a group that means anything stands nearer than that.
    //   families: those living descended from one living mother, and how near mother and child stay.
    //   tribes: those joined by friendship both ways, directly or through others.
    //   factions: animals within Faction width of one colour, and whether they think better of their own than of others,
    //   keep near their own colour (territory) and hold as foes, or fight, those of their colour or of others.
    //   leaders: those the most hold as friends, or as skilled, and whether their followers stay near them.
    const auto steps = [](const Bitzkey& a, const Bitzkey& b) { return std::abs(a.x - b.x) + std::abs(a.y - b.y); };
    const auto mean = [](double sum, long long count) { return count > 0 ? Json(sum / count) : Json(nullptr); };
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        std::vector<const Bitzkey*> animals;
        std::unordered_map<int, std::size_t> index;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            index[agent->identifier] = animals.size();
            animals.push_back(agent);
        }
        const std::size_t count = animals.size();
        double apart = 0;
        for (std::size_t at = 0; at < count; ++at) apart += steps(*animals[at], *animals[(at + count / 2) % count]);

        // Unions of the living: `joined` is its own for families and tribes in turn.
        std::vector<std::size_t> joined(count);
        const auto root = [&](std::size_t at) {
            while (joined[at] != at) at = joined[at] = joined[joined[at]];
            return at;
        };
        const auto groups = [&](double spread_sum, long long spread_count) {
            std::unordered_map<std::size_t, long long> sizes;
            for (std::size_t at = 0; at < count; ++at) sizes[root(at)] += 1;
            long long largest = 0, of_three = 0, within = 0;
            for (const auto& [group, size] : sizes) {
                largest = std::max(largest, size);
                if (size >= 3) {
                    of_three += 1;
                    within += size;
                }
            }
            return Json{{"groups_of_three_or_more", of_three}, {"largest", largest}, {"share_in_a_group", count ? Json(static_cast<double>(within) / count) : Json(nullptr)},
                        {"mean_steps_apart", mean(spread_sum, spread_count)}};
        };

        std::iota(joined.begin(), joined.end(), std::size_t{0});
        double family_steps = 0;
        long long family_ties = 0;
        for (std::size_t at = 0; at < count; ++at) {
            const auto mother = index.find(animals[at]->mother);
            if (mother == index.end()) continue;
            joined[root(at)] = root(mother->second);
            family_steps += steps(*animals[at], *animals[mother->second]);
            family_ties += 1;
        }
        const Json families = groups(family_steps, family_ties);

        std::iota(joined.begin(), joined.end(), std::size_t{0});
        struct Follow {
            long long friends = 0, skilled = 0, dangerous = 0, hostile = 0, friends_of_its_colour = 0;
            double friend_steps = 0;
        };
        std::vector<Follow> follows(count);
        double tribe_steps = 0;
        long long tribe_ties = 0;
        for (std::size_t at = 0; at < count; ++at) {
            for (const Acquaintance& known : animals[at]->known) {
                const auto other = index.find(known.identifier);
                if (other == index.end()) continue;
                Follow& follow = follows[other->second];
                follow.skilled += known.skill >= 0.5;
                follow.dangerous += known.danger >= 0.5;
                follow.hostile += known.regard <= -REGARD_STRONG;
                if (known.regard < REGARD_STRONG) continue;
                follow.friends += 1;
                follow.friend_steps += steps(*animals[at], *animals[other->second]);
                follow.friends_of_its_colour += colour_difference(body_word(animals[at]->dna), body_word(animals[other->second]->dna)) <= FACTION_WIDTH;
                const auto& theirs = animals[other->second]->known;
                const bool mutual = std::any_of(theirs.begin(), theirs.end(), [&](const Acquaintance& one) {
                    return one.identifier == animals[at]->identifier && one.regard >= REGARD_STRONG;
                });
                if (!mutual) continue;
                joined[root(at)] = root(other->second);
                tribe_steps += steps(*animals[at], *animals[other->second]);
                tribe_ties += 1;
            }
        }
        const Json tribes = groups(tribe_steps, tribe_ties);
        std::unordered_map<std::size_t, long long> tribe_sizes;
        for (std::size_t at = 0; at < count; ++at) tribe_sizes[root(at)] += 1;

        // Colours, each the first animal met of it, in turn: too many to compare all against all, so the largest are kept.
        struct Colour {
            std::uint32_t ring = 0;
            long long members = 0, hostile = 0, friendly = 0;  // of all animals' views of it
        };
        std::vector<Colour> colours;
        for (const Bitzkey* agent : animals) {
            const std::uint32_t ring = body_word(agent->dna);
            const auto found = std::find_if(colours.begin(), colours.end(), [&](const Colour& one) { return colour_difference(one.ring, ring) <= FACTION_WIDTH; });
            if (found != colours.end()) found->members += 1;
            else if (colours.size() < 200) colours.push_back({ring, 1});
        }
        double own_regard = 0, other_regard = 0;
        long long own_views = 0, other_views = 0;
        for (const Bitzkey* agent : animals) {
            const std::uint32_t ring = body_word(agent->dna);
            for (const Faction& view : agent->factions) {
                const bool own = colour_difference(view.ring, ring) <= FACTION_WIDTH;
                (own ? own_regard : other_regard) += view.regard;
                (own ? own_views : other_views) += 1;
                for (Colour& colour : colours) {
                    if (colour_difference(colour.ring, view.ring) > FACTION_WIDTH) continue;
                    colour.hostile += view.regard <= -REGARD_STRONG;
                    colour.friendly += view.regard >= REGARD_STRONG;
                    break;
                }
            }
        }
        // Territory and enmity of colours: neighbours within TERRITORY steps against pairs drawn across the world, and foes
        // and fights within a colour or across. Kin (parent, child or sibling) share a colour and stay near, so the unrelated
        // are counted apart: colour that gathers strangers is chosen ground, not only family.
        constexpr int TERRITORY = 5;
        const auto alike = [](const Bitzkey& one, const Bitzkey& other) { return colour_difference(body_word(one.dna), body_word(other.dna)) <= FACTION_WIDTH; };
        long long near_pairs = 0, near_alike = 0, near_kin = 0, unrelated_alike = 0, far_pairs = 0, far_alike = 0, foes = 0, foes_alike = 0, unrelated_foes = 0,
                  unrelated_foes_alike = 0, fights_within = 0, fights_across = 0;
        for (std::size_t at = 0; at < count; ++at) {
            const Bitzkey& agent = *animals[at];
            for (const Bitzkey* other : world.around(agent, TERRITORY)) {
                if (!other->alive() || other->species != species) continue;
                near_pairs += 1;
                near_alike += alike(agent, *other);
                if (Simulation::family(agent, *other)) near_kin += 1;
                else unrelated_alike += alike(agent, *other);
            }
            for (const std::size_t step : {count / 2, count / 3, count / 5}) {
                if (step == 0) continue;
                far_pairs += 1;
                far_alike += alike(agent, *animals[(at + step) % count]);
            }
            for (const Acquaintance& known : agent.known) {
                if (known.regard > -REGARD_STRONG) continue;
                const auto other = index.find(known.identifier);
                if (other == index.end()) continue;
                foes += 1;
                foes_alike += alike(agent, *animals[other->second]);
                if (Simulation::family(agent, *animals[other->second])) continue;
                unrelated_foes += 1;
                unrelated_foes_alike += alike(agent, *animals[other->second]);
            }
        }
        for (const Simulation::Fight& fight : world.fights()) {
            const auto thief = index.find(fight.thief), victim = index.find(fight.victim);
            if (thief == index.end() || victim == index.end()) continue;
            (alike(*animals[thief->second], *animals[victim->second]) ? fights_within : fights_across) += 1;
        }
        const auto part = [](long long some, long long of) { return of > 0 ? Json(static_cast<double>(some) / of) : Json(nullptr); };
        const Json territory = {{"neighbours_of_their_colour", part(near_alike, near_pairs)}, {"by_chance_of_their_colour", part(far_alike, far_pairs)},
                                {"neighbours_kin", part(near_kin, near_pairs)}, {"unrelated_neighbours_of_their_colour", part(unrelated_alike, near_pairs - near_kin)},
                                {"foes", foes}, {"foes_of_their_colour", part(foes_alike, foes)},
                                {"unrelated_foes", unrelated_foes}, {"unrelated_foes_of_their_colour", part(unrelated_foes_alike, unrelated_foes)},
                                {"fights_within_a_colour", fights_within}, {"fights_across_colours", fights_across}};

        std::sort(colours.begin(), colours.end(), [](const Colour& a, const Colour& b) { return a.members > b.members; });
        Json largest_colours = Json::array();
        for (std::size_t at = 0; at < std::min<std::size_t>(colours.size(), 5); ++at) {
            char ring[9];
            std::snprintf(ring, sizeof ring, "%08x", colours[at].ring);
            largest_colours.push_back({{"ring", ring}, {"members", colours[at].members}, {"held_hostile_by", colours[at].hostile}, {"held_friendly_by", colours[at].friendly}});
        }

        std::vector<std::size_t> ranked(count);
        std::iota(ranked.begin(), ranked.end(), std::size_t{0});
        const auto standing = [&](std::size_t at) { return follows[at].friends + follows[at].skilled; };
        std::sort(ranked.begin(), ranked.end(), [&](std::size_t a, std::size_t b) { return standing(a) != standing(b) ? standing(a) > standing(b) : animals[a]->identifier < animals[b]->identifier; });
        Json leaders = Json::array();
        long long followed_by_three = 0, followers = 0, top_followers = 0;
        // Lineages: how a leader's living parents are regarded, and the top twenty's family ties to each other.
        const auto parents_regarded = [&](const Bitzkey& one) {
            Json held = Json::array();
            for (const int parent : {one.mother, one.father}) {
                const Bitzkey* found = parent >= 0 ? world.find_agent(parent) : nullptr;
                if (found && found->alive()) held.push_back(found->regarded);
            }
            return held;
        };
        std::vector<const Bitzkey*> top_twenty;
        for (std::size_t at = 0; at < std::min<std::size_t>(count, 20); ++at) {
            if (standing(ranked[at]) > 0) top_twenty.push_back(animals[ranked[at]]);
        }
        const auto kin_in_top = [&](const Bitzkey& one) {
            return std::count_if(top_twenty.begin(), top_twenty.end(), [&](const Bitzkey* other) { return other != &one && Simulation::family(one, *other); });
        };
        // Factions about leaders: whether the top twenty's friends share their colour more than friends do at large, and lead tribes.
        long long with_kin = 0, with_regarded_parent = 0, top_friends = 0, top_friends_of_colour = 0, all_friends = 0, all_friends_of_colour = 0, top_in_a_tribe = 0;
        for (const Follow& follow : follows) {
            all_friends += follow.friends;
            all_friends_of_colour += follow.friends_of_its_colour;
        }
        for (std::size_t at = 0; at < top_twenty.size(); ++at) {
            top_friends += follows[ranked[at]].friends;
            top_friends_of_colour += follows[ranked[at]].friends_of_its_colour;
            top_in_a_tribe += tribe_sizes[root(ranked[at])] >= 3;
        }
        for (const Bitzkey* one : top_twenty) {
            with_kin += kin_in_top(*one) > 0;
            const Json held = parents_regarded(*one);
            with_regarded_parent += std::any_of(held.begin(), held.end(), [](const Json& value) { return value.get<double>() >= 0.5; });
        }
        for (std::size_t at = 0; at < count; ++at) {
            const long long held = standing(ranked[at]);
            followers += held;
            followed_by_three += follows[ranked[at]].friends >= 3;
            if (at < 5) top_followers += held;
            if (at >= 5 || held == 0) continue;
            const Follow& follow = follows[ranked[at]];
            const Bitzkey& leader = *animals[ranked[at]];
            leaders.push_back({{"id", leader.identifier}, {"friends", follow.friends}, {"held_skilled_by", follow.skilled}, {"held_dangerous_by", follow.dangerous},
                               {"enemies", follow.hostile}, {"friends_mean_steps", mean(follow.friend_steps, follow.friends)},
                               {"age_share", static_cast<double>(leader.age) / std::max(1.0, static_cast<double>(leader.lifespan))}, {"elder", leader.age > AGEING * leader.lifespan},
                               {"regarded", leader.regarded}, {"mother", leader.mother}, {"father", leader.father},
                               {"parents_regarded", parents_regarded(leader)}, {"kin_in_top_twenty", kin_in_top(leader)},
                               {"friends_of_its_colour", follow.friends_of_its_colour}, {"its_tribe", tribe_sizes[root(ranked[at])]}});
        }
        Json recognised = Json::array();  // the leaders recognised at the last count, the most followed first
        long long following = 0;
        std::vector<const Bitzkey*> heads;
        for (const Bitzkey* one : animals) {
            following += one->follows >= 0;
            if (one->leader) heads.push_back(one);
        }
        std::sort(heads.begin(), heads.end(), [](const Bitzkey* a, const Bitzkey* b) { return a->followers > b->followers; });
        // Chains of leaders: a leader may follow another. Followed up from each, until one follows no leader (the top) or
        // the way comes round again (a loop); depth counts the leaders above it.
        std::unordered_map<int, const Bitzkey*> headAt;
        for (const Bitzkey* head : heads) headAt[head->identifier] = head;
        long long followingALeader = 0, mutual = 0, inLoops = 0, deepest = 0;
        std::map<long long, long long> byDepth;  // leaders at each depth below a top leader, 0 a top leader itself
        for (const Bitzkey* head : heads) {
            const auto above = headAt.find(head->follows);
            if (above != headAt.end()) {
                ++followingALeader;
                mutual += above->second->follows == head->identifier && head->identifier < above->second->identifier;
            }
            std::unordered_set<int> seen{head->identifier};
            long long depth = 0;
            bool loop = false;
            for (auto at = headAt.find(head->follows); at != headAt.end(); at = headAt.find(at->second->follows)) {
                if (!seen.insert(at->first).second) {
                    loop = true;
                    break;
                }
                ++depth;
            }
            if (loop) ++inLoops;
            else {
                ++byDepth[depth];
                deepest = std::max(deepest, depth);
            }
        }
        Json depths = Json::object();
        for (const auto& [depth, count] : byDepth) depths[std::to_string(depth)] = count;
        const Json chains = {{"leaders_following_a_leader", followingALeader}, {"mutual_pairs", mutual}, {"in_loops", inLoops},
                             {"deepest", deepest}, {"leaders_at_depth", depths}};
        std::array<long long, 4> kinFollowers{};  // all leaders' followers: their young, their parents, siblings, unrelated
        long long onlyYoung = 0;  // leaders followed by none but their own young
        for (const Bitzkey* head : heads) {
            int nearby = 0, young = 0, elders = 0, siblings = 0;
            double apartSum = 0.0;
            for (const Bitzkey* one : animals) {
                if (one->follows != head->identifier) continue;
                ++nearby;
                apartSum += steps(*one, *head);
                if (one->mother == head->identifier || one->father == head->identifier) ++young;  // its own young
                else if (head->mother == one->identifier || head->father == one->identifier) ++elders;  // its parent
                else if ((one->mother >= 0 && one->mother == head->mother) || (one->father >= 0 && one->father == head->father)) ++siblings;
            }
            kinFollowers[0] += young;
            kinFollowers[1] += elders;
            kinFollowers[2] += siblings;
            kinFollowers[3] += nearby - young - elders - siblings;
            onlyYoung += nearby > 0 && young == nearby;
            if (recognised.size() >= 20) continue;
            recognised.push_back({{"id", head->identifier}, {"followers", head->followers}, {"followers_now", nearby},
                                  {"followers_kin", {{"its_young", young}, {"its_parents", elders}, {"its_siblings", siblings}, {"unrelated", nearby - young - elders - siblings}}},
                                  {"followers_mean_steps", nearby ? Json(apartSum / nearby) : Json(nullptr)},
                                  {"age_share", static_cast<double>(head->age) / std::max(1.0, static_cast<double>(head->lifespan))},
                                  {"elder", head->age > AGEING * head->lifespan}, {"regarded", head->regarded}, {"realm", head->realm}, {"follows", head->follows},
                                  {"mark", head->mark == PrestigeMark ? "prestige" : head->mark == WarriorMark ? "warrior" : "none"},
                                  {"title", TITLES[static_cast<std::size_t>(std::clamp(head->rank, 0, MAX_RANK))]}});
        }
        result[std::string(species_name(species))] = {
            {"living", count}, {"strangers_mean_steps", mean(apart, static_cast<long long>(count))}, {"families", families}, {"tribes", tribes},
            {"factions", {{"colours", colours.size()}, {"largest", largest_colours}, {"regard_for_own_colour", mean(own_regard, own_views)}, {"regard_for_other_colours", mean(other_regard, other_views)}, {"territory", territory}}},
            {"leaders", {{"recognised", heads.size()}, {"following_a_leader", following},
                         {"titles", [&] {  // its leaders by rank
                              Json titles = Json::object();
                              for (int rank = 1; rank <= MAX_RANK; ++rank) {
                                  titles[std::string(TITLES[static_cast<std::size_t>(rank)])] =
                                      std::count_if(heads.begin(), heads.end(), [&](const Bitzkey* head) { return head->rank == rank; });
                              }
                              return titles;
                          }()},
                         {"followers_lost", [&] {  // since the world began or was loaded
                              const auto& lost = world.followers_lost()[static_cast<std::size_t>(species)];
                              return Json{{"leader_died", lost[0]}, {"left_its_group", lost[1]}, {"esteem_fell", lost[2]}, {"outshone", lost[3]}};
                          }()}, {"chains", chains}, {"followers_kin", {{"their_young", kinFollowers[0]}, {"their_parents", kinFollowers[1]}, {"their_siblings", kinFollowers[2]}, {"unrelated", kinFollowers[3]}}}, {"followed_only_by_their_young", onlyYoung}, {"recognised_leaders", recognised}, {"followed_by_three_or_more", followed_by_three}, {"top_five_share_of_standing", followers > 0 ? Json(static_cast<double>(top_followers) / followers) : Json(nullptr)}, {"top", leaders},
                         {"lineage", {{"top_twenty", top_twenty.size()}, {"with_kin_in_top_twenty", with_kin}, {"with_a_well_regarded_living_parent", with_regarded_parent}}},
                         {"factions", {{"top_twenty_friends_of_their_colour", top_friends ? Json(static_cast<double>(top_friends_of_colour) / top_friends) : Json(nullptr)},
                                       {"all_friends_of_their_colour", all_friends ? Json(static_cast<double>(all_friends_of_colour) / all_friends) : Json(nullptr)},
                                       {"top_twenty_in_a_tribe_of_three_or_more", top_in_a_tribe}}}}}};
    }
    return {{"turn", world.turn()}, {"species", result}};
}

Json Probe::values(Simulation& world) const {
    // Per species and for its largest colour groups: each value's inherited mean and spread, the taught mean and the
    // value as felt; liking felt by what woke it, per animal; and value lessons taken, per animal.
    static constexpr std::array<const char*, VALUE_KINDS> KINDS = {"trade", "help", "gift", "glory", "talk", "goal", "liking", "teachable"};
    static constexpr std::array<const char*, SPARK_CUES> CUES = {"none", "seen", "remembered", "seen_done", "heard"};
    const auto summary = [&](const std::vector<const Bitzkey*>& group) {
        Json kinds = Json::object();
        const double n = static_cast<double>(group.size());
        for (int kind = 0; kind < VALUE_KINDS; ++kind) {
            double inborn = 0.0, square = 0.0, taught = 0.0, felt = 0.0;
            for (const Bitzkey* agent : group) {
                const double v = agent->values[static_cast<std::size_t>(kind)];
                inborn += v;
                square += v * v;
                taught += agent->taught[static_cast<std::size_t>(kind)];
                felt += agent->value(kind);
            }
            const double mean = inborn / n;
            kinds[KINDS[static_cast<std::size_t>(kind)]] = {{"inborn", mean}, {"spread", std::sqrt(std::max(0.0, square / n - mean * mean))},
                                                             {"taught", taught / n}, {"felt", felt / n}};
        }
        return kinds;
    };
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        std::vector<const Bitzkey*> living;
        std::map<int, std::vector<const Bitzkey*>> groups;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            living.push_back(agent);
            if (agent->realm >= 0) groups[agent->realm].push_back(agent);
        }
        if (living.empty()) continue;
        std::array<double, SPARK_CUES> liked{};
        double lessons = 0.0, generation = 0.0;
        for (const Bitzkey* agent : living) {
            for (std::size_t cue = 0; cue < SPARK_CUES; ++cue) liked[cue] += agent->liked_by_cue[cue];
            lessons += agent->value_lessons;
            generation += agent->generation;
        }
        Json liking = Json::object();
        for (std::size_t cue = 1; cue < SPARK_CUES; ++cue) liking[CUES[cue]] = liked[cue] / living.size();
        std::vector<std::pair<int, const std::vector<const Bitzkey*>*>> largest;
        for (const auto& [id, members] : groups) largest.push_back({id, &members});
        std::sort(largest.begin(), largest.end(), [](const auto& a, const auto& b) {
            return a.second->size() != b.second->size() ? a.second->size() > b.second->size() : a.first < b.first;
        });
        Json by_group = Json::array();
        for (std::size_t at = 0; at < largest.size() && at < 5; ++at) {
            if (largest[at].second->size() < 10) break;
            by_group.push_back({{"group", largest[at].first}, {"members", static_cast<long long>(largest[at].second->size())}, {"values", summary(*largest[at].second)}});
        }
        result[std::string(species_name(species))] = {{"alive", static_cast<long long>(living.size())}, {"mean_generation", generation / living.size()},
                                                      {"values", summary(living)}, {"liking_felt_per_animal", liking},
                                                      {"value_lessons_per_animal", lessons / living.size()}, {"largest_groups", by_group}};
    }
    return {{"turn", world.turn()}, {"species", result}};
}

Json Probe::talk(Simulation& world) const {
    // Per species, by band of intellect (4 and less, 5 to 6, 7), and by halves of its own kind's intellect and
    // sociability (below its median, and from it), over the lives of the living: calls per animal; the share idle
    // (hunger under 50, health over 75, not struck or stuck); of the words said, the shares naming one (people), a deed
    // (events), a thing, and an idea (concepts); exchanges per animal; concept-words held and heard per animal. And
    // which ideas the concept-words held are for.
    const auto band = [](const std::vector<const Bitzkey*>& group) {
        double calls = 0, idle = 0, things = 0, deeds = 0, names = 0, ideas = 0, exchanges = 0, held = 0, heard = 0;
        for (const Bitzkey* agent : group) {
            calls += agent->talk_calls;
            idle += agent->idle_calls;
            things += agent->said_things;
            deeds += agent->said_deeds;
            names += agent->said_names;
            ideas += agent->said_concepts;
            exchanges += agent->exchanges;
            held += static_cast<double>(agent->concepts.size());
            heard += agent->heard_concepts;
        }
        const double n = std::max<double>(1, static_cast<double>(group.size()));
        const double words = things + deeds + names + ideas;
        const auto share = [&](double part) { return words > 0 ? part / words : 0.0; };
        return Json{{"animals", static_cast<long long>(group.size())}, {"calls_per_animal", calls / n}, {"idle_share", calls > 0 ? idle / calls : 0.0},
                    {"words_per_call", calls > 0 ? words / calls : 0.0}, {"people_share", share(names)}, {"events_share", share(deeds)},
                    {"things_share", share(things)}, {"concepts_share", share(ideas)}, {"exchanges_per_animal", exchanges / n},
                    {"concept_words_held", held / n}, {"concept_words_heard", heard / n}};
    };
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        std::array<std::vector<const Bitzkey*>, 3> by_wits;
        std::array<std::vector<const Bitzkey*>, 2> wits_half, warmth_half;
        std::vector<const Bitzkey*> living;
        std::map<int, long long> ideas;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            living.push_back(agent);
            const double wits = agent->mind[Intellect];
            by_wits[wits < 4.5 ? 0 : wits < 6.5 ? 1 : 2].push_back(agent);
            for (const LexiconWord& word : agent->concepts) ++ideas[word.thing];
        }
        if (living.empty()) continue;
        const auto median = [&](int trait) {
            std::vector<double> all;
            for (const Bitzkey* agent : living) all.push_back(agent->mind[trait]);
            std::nth_element(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(all.size() / 2), all.end());
            return all[all.size() / 2];
        };
        const double wits_median = median(Intellect), warmth_median = median(Sociability);
        for (const Bitzkey* agent : living) {
            wits_half[agent->mind[Intellect] < wits_median ? 0 : 1].push_back(agent);
            warmth_half[agent->mind[Sociability] < warmth_median ? 0 : 1].push_back(agent);
        }
        static constexpr std::array<const char*, VALUE_KINDS> KINDS = {"trade", "help", "gift", "glory", "talk", "goal", "liking", "teachable"};
        Json held = Json::object();
        for (const auto& [idea, count] : ideas) {
            const std::string name = idea < PROJECT_AIMS ? "aim:" + std::string(AIM_NAMES[static_cast<std::size_t>(idea)])
                                                         : "value:" + std::string(KINDS[static_cast<std::size_t>(std::clamp(idea - PROJECT_AIMS, 0, VALUE_KINDS - 1))]);
            held[name] = count;
        }
        result[std::string(species_name(species))] = {
            {"all", band(living)},
            {"by_intellect", {{"4_and_less", band(by_wits[0])}, {"5_to_6", band(by_wits[1])}, {"7", band(by_wits[2])}}},
            {"by_intellect_half", {{"median", wits_median}, {"lower", band(wits_half[0])}, {"upper", band(wits_half[1])}}},
            {"by_sociability_half", {{"median", warmth_median}, {"lower", band(warmth_half[0])}, {"upper", band(warmth_half[1])}}},
            {"concept_words_for", held}};
    }
    return {{"turn", world.turn()}, {"species", result}};
}

Json Probe::culture(Simulation& world) const {
    // Projects and language, measured only: (1) whether one that confided a plan and the one it confided it to, or
    // neighbours holding the same plan, hold the same words for the same things and deeds, against other neighbours;
    // (2) whether animals holding a project call, and call alike, unlike those holding none, against a chance split;
    // (3) whether calls made at a project's site are alike at that site (a place's sound), against calls made
    // elsewhere in a square of the same size; (4) whether deed-words for the deeds being done as project steps agree
    // better than those for other deeds.
    const auto ratio = [](double part, double whole) { return whole > 0 ? Json(part / whole) : Json(nullptr); };
    const auto word_key = [](const LexiconWord& word) {
        return static_cast<long long>(word.call) * 10000 + (word.sounds[0] + 1) * 100 + (word.sounds[1] + 1);
    };
    const auto call_key = [](const Bitzkey& agent) -> long long {
        if (agent.last_call < FirstCall || agent.last_call >= FirstCall + CALL_COUNT) return -1;
        long long key = agent.last_call;
        for (const int sound : agent.last_sounds) {
            if (sound < 0) break;
            key = key * 100 + sound + 1;
        }
        return key;
    };
    struct Pairs {
        long long pairs = 0, things = 0, things_same = 0, deeds = 0, deeds_same = 0, both_called = 0, called_same = 0;
        double apart = 0.0;
    };
    const auto compare = [&](const Bitzkey& a, const Bitzkey& b, Pairs& into) {
        ++into.pairs;
        into.apart += std::max(std::abs(a.x - b.x), std::abs(a.y - b.y));
        for (const auto& [mine, theirs, shared, same] :
             {std::tuple{&a.lexicon, &b.lexicon, &into.things, &into.things_same}, std::tuple{&a.deeds, &b.deeds, &into.deeds, &into.deeds_same}}) {
            for (const LexiconWord& word : *mine) {
                if (word.thing < 0) continue;
                for (const LexiconWord& other : *theirs) {
                    if (other.thing != word.thing) continue;
                    ++*shared;
                    *same += word_key(word) == word_key(other);
                    break;
                }
            }
        }
        const long long ka = call_key(a), kb = call_key(b);
        if (ka >= 0 && kb >= 0) {
            ++into.both_called;
            into.called_same += ka == kb;
        }
    };
    const auto pairs_json = [&](const Pairs& p) {
        return Json{{"pairs", p.pairs}, {"mean_apart", ratio(p.apart, static_cast<double>(p.pairs))},
                    {"things_compared", p.things}, {"thing_words_same", ratio(static_cast<double>(p.things_same), static_cast<double>(p.things))},
                    {"deeds_compared", p.deeds}, {"deed_words_same", ratio(static_cast<double>(p.deeds_same), static_cast<double>(p.deeds))},
                    {"both_called", p.both_called}, {"calls_same", ratio(static_cast<double>(p.called_same), static_cast<double>(p.both_called))}};
    };
    // Two callers drawn from these counts make the same call as often as this.
    const auto same_chance = [](const std::map<long long, long long>& counts) -> Json {
        long long all = 0;
        double same = 0.0;
        for (const auto& [key, count] : counts) all += count;
        if (all < 2) return nullptr;
        for (const auto& [key, count] : counts) same += static_cast<double>(count) * static_cast<double>(count - 1);
        return same / (static_cast<double>(all) * static_cast<double>(all - 1));
    };
    // How unlike two sets of calls are: half the summed difference of each call's share (0 alike, 1 nothing shared).
    const auto unlike = [](const std::map<long long, long long>& a, const std::map<long long, long long>& b) -> Json {
        long long na = 0, nb = 0;
        for (const auto& [key, count] : a) na += count;
        for (const auto& [key, count] : b) nb += count;
        if (na == 0 || nb == 0) return nullptr;
        std::map<long long, std::pair<long long, long long>> both;
        for (const auto& [key, count] : a) both[key].first = count;
        for (const auto& [key, count] : b) both[key].second = count;
        double sum = 0.0;
        for (const auto& [key, counts] : both)
            sum += std::abs(static_cast<double>(counts.first) / na - static_cast<double>(counts.second) / nb);
        return sum / 2.0;
    };
    // Pairs from groups of calls: how often two in the same group made the same call.
    const auto grouped_same = [](const std::map<long long, std::map<long long, long long>>& groups, long long& pairs) -> Json {
        double same = 0.0;
        pairs = 0;
        for (const auto& [group, counts] : groups) {
            long long all = 0;
            for (const auto& [key, count] : counts) {
                all += count;
                same += static_cast<double>(count) * static_cast<double>(count - 1) / 2.0;
            }
            pairs += all * (all - 1) / 2;
        }
        return pairs > 0 ? Json(same / static_cast<double>(pairs)) : Json(nullptr);
    };
    constexpr int NEIGHBOURHOOD = 4;  // neighbours: within this many squares either way
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        std::vector<const Bitzkey*> living;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species == species) living.push_back(agent);
        }
        // (1) Shared plans.
        Pairs confided, same_plan, other;
        for (const Bitzkey* agent : living) {
            if (!agent->project_confided || agent->project_aim < 0 || agent->project_from < 0) continue;
            const Bitzkey* from = world.find_agent(agent->project_from);
            if (from && from->alive() && from->species == species && from != agent) compare(*agent, *from, confided);
        }
        std::map<long long, std::vector<const Bitzkey*>> cells;
        const auto cell_of = [](int x, int y) { return static_cast<long long>(x / NEIGHBOURHOOD) * 1000003LL + y / NEIGHBOURHOOD; };
        for (const Bitzkey* agent : living) cells[cell_of(agent->x, agent->y)].push_back(agent);
        for (const Bitzkey* agent : living) {
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto found = cells.find(static_cast<long long>(agent->x / NEIGHBOURHOOD + dx) * 1000003LL + agent->y / NEIGHBOURHOOD + dy);
                    if (found == cells.end()) continue;
                    for (const Bitzkey* beside : found->second) {
                        if (beside->identifier <= agent->identifier || std::max(std::abs(beside->x - agent->x), std::abs(beside->y - agent->y)) > NEIGHBOURHOOD) continue;
                        const bool shared = agent->project_aim >= 0 && beside->project_aim == agent->project_aim && beside->project_dir == agent->project_dir &&
                                            (AIM_TARGET[static_cast<std::size_t>(agent->project_aim)] != TargetGroup || beside->project_group == agent->project_group);
                        compare(*agent, *beside, shared ? same_plan : other);
                    }
                }
            }
        }
        // (2) Holding a project, or none.
        struct Side {
            long long animals = 0, callers = 0, thing_words = 0, deed_words = 0;
            std::map<long long, long long> calls;
        };
        Side holding, none;
        std::map<long long, long long> even, odd;  // all callers split by chance
        // (3) Places, and (4) steps.
        std::map<long long, std::map<long long, long long>> at_site, elsewhere;
        long long site_holders = 0, site_callers_at_site = 0;
        std::array<long long, ACTION_COUNT> steps{};
        for (const Bitzkey* agent : living) {
            Side& side = agent->project_aim >= 0 ? holding : none;
            ++side.animals;
            side.thing_words += static_cast<long long>(agent->lexicon.size());
            side.deed_words += static_cast<long long>(agent->deeds.size());
            const long long key = call_key(*agent);
            if (key >= 0) {
                ++side.callers;
                ++side.calls[key];
                ++(agent->identifier % 2 == 0 ? even : odd)[key];
            }
            const bool site = agent->project_aim >= 0 && AIM_TARGET[static_cast<std::size_t>(agent->project_aim)] == TargetSite;
            const bool there = site && std::max(std::abs(agent->project_x - agent->x), std::abs(agent->project_y - agent->y)) <= PROJECT_REACH;
            site_holders += site;
            if (key >= 0) {
                if (there) {
                    ++site_callers_at_site;
                    ++at_site[static_cast<long long>(agent->project_x) * 1000003LL + agent->project_y][key];
                } else if (!site) {
                    constexpr int SQUARE = 2 * PROJECT_REACH + 1;
                    ++elsewhere[static_cast<long long>(agent->x / SQUARE) * 1000003LL + agent->y / SQUARE][key];
                }
            }
            if (agent->goal_project && agent->goal_kind == GoalForDeed && agent->goal_target >= 0 && agent->goal_target < ACTION_COUNT)
                ++steps[static_cast<std::size_t>(agent->goal_target)];
        }
        const auto side_json = [&](const Side& side) {
            return Json{{"animals", side.animals}, {"calling_share", ratio(static_cast<double>(side.callers), static_cast<double>(side.animals))},
                        {"mean_thing_words", ratio(static_cast<double>(side.thing_words), static_cast<double>(side.animals))},
                        {"mean_deed_words", ratio(static_cast<double>(side.deed_words), static_cast<double>(side.animals))},
                        {"calls_same_within", same_chance(side.calls)}};
        };
        long long site_pairs = 0, elsewhere_pairs = 0;
        const Json site_same = grouped_same(at_site, site_pairs), elsewhere_same = grouped_same(elsewhere, elsewhere_pairs);
        // (4) Deed-word agreement (the commonest word's share of those holding a word for it), steps against the rest.
        std::array<std::map<long long, long long>, ACTION_COUNT> words_for;
        for (const Bitzkey* agent : living) {
            for (const LexiconWord& word : agent->deeds) {
                if (word.thing >= 0 && word.thing < ACTION_COUNT) ++words_for[static_cast<std::size_t>(word.thing)][word_key(word)];
            }
        }
        long long step_most = 0, step_all = 0, rest_most = 0, rest_all = 0;
        Json by_step = Json::object();
        for (int deed = 0; deed < ACTION_COUNT; ++deed) {
            long long most = 0, all = 0;
            for (const auto& [key, count] : words_for[static_cast<std::size_t>(deed)]) {
                most = std::max(most, count);
                all += count;
            }
            if (steps[static_cast<std::size_t>(deed)] > 0) {
                step_most += most;
                step_all += all;
                by_step[std::string(ACTIONS[static_cast<std::size_t>(deed)])] = {
                    {"doing_as_step", steps[static_cast<std::size_t>(deed)]}, {"word_holders", all},
                    {"agreement", ratio(static_cast<double>(most), static_cast<double>(all))}};
            } else {
                rest_most += most;
                rest_all += all;
            }
        }
        result[std::string(species_name(species))] = {
            {"alive", static_cast<long long>(living.size())},
            {"words_confided", {{"thing_words", world.lexicon_tally()[static_cast<std::size_t>(species)].confided},  // since loaded (see CONFIDE_WORDS)
                                {"deed_words", world.deed_tally()[static_cast<std::size_t>(species)].confided}}},
            {"wooing", [&] {  // in the lives of the living (see WOO_JOY)
                 long long matings = 0, wooed = 0, came = 0, came_from = 0, all = 0, most = 0;
                 std::array<long long, 5> calls{};
                 for (const Bitzkey* one : living) {
                     matings += one->matings;
                     wooed += one->wooed_count;
                     came += one->came_count;
                     came_from += one->wooed_far_total;
                     for (std::size_t i = 0; i < calls.size(); ++i) calls[i] += one->woo_calls[i];
                 }
                 for (const long long n : calls) {
                     all += n;
                     most = std::max(most, n);
                 }
                 return Json{{"matings", matings / 2}, {"wooed", wooed}, {"wooed_share", ratio(static_cast<double>(wooed), static_cast<double>(matings) / 2)},
                             {"comers", came}, {"comers_came_from", ratio(static_cast<double>(came_from), static_cast<double>(wooed))},
                             {"woo_calls", calls}, {"woo_calls_same", ratio(static_cast<double>(most), static_cast<double>(all))}};
             }()},
            {"gossip", [&] {  // since loaded (see GOSSIP)
                 const Simulation::GossipTally& heard = world.gossip_tally()[static_cast<std::size_t>(species)];
                 return Json{{"heard", heard.heard}, {"ill_share", ratio(static_cast<double>(heard.ill), static_cast<double>(heard.heard))},
                             {"of_strangers_share", ratio(static_cast<double>(heard.hearsay), static_cast<double>(heard.heard))},
                             {"mean_shift", ratio(heard.shift, static_cast<double>(heard.heard))}};
             }()},
            {"shared_plans", {{"confided", pairs_json(confided)}, {"neighbours_same_plan", pairs_json(same_plan)}, {"neighbours_otherwise", pairs_json(other)}}},
            {"holding", {{"with_project", side_json(holding)}, {"without", side_json(none)},
                         {"calls_unlike", unlike(holding.calls, none.calls)}, {"calls_unlike_by_chance", unlike(even, odd)}}},
            {"places", {{"site_holders", site_holders}, {"calling_at_site", site_callers_at_site}, {"sites_with_callers", static_cast<long long>(at_site.size())},
                        {"pairs_at_site", site_pairs}, {"calls_same_at_site", site_same},
                        {"pairs_elsewhere", elsewhere_pairs}, {"calls_same_elsewhere", elsewhere_same}}},
            {"steps", {{"deed_word_agreement_steps", ratio(static_cast<double>(step_most), static_cast<double>(step_all))},
                       {"deed_word_agreement_other_deeds", ratio(static_cast<double>(rest_most), static_cast<double>(rest_all))},
                       {"by_step", by_step}}}};
    }
    return {{"turn", world.turn()}, {"species", result}};
}

Json Probe::goals(Simulation& world) const {
    // Goals (see GOAL_JOY), by species: who holds one, of what kind, for which need, how urgent; in their lives so far,
    // goals formed, reached, given up, switched and let go, and the turns taken to reach one; and, of what the living have
    // learnt eases each need, the things and deeds found best, on average, and companions.
    static constexpr std::array<std::string_view, GOAL_NEEDS> NEED_NAMES = {"hunger", "fatigue", "pain", "fear", "loneliness", "discomfort"};
    const auto ratio = [](double part, double whole) { return whole > 0 ? Json(part / whole) : Json(nullptr); };
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        long long alive = 0, holding = 0, formed = 0, reached = 0, abandoned = 0, switched = 0, dropped = 0, reach_turns = 0;
        std::array<long long, 4> kinds{};
        std::array<long long, GOAL_NEEDS> for_need{}, worst{};
        double urgency = 0.0;
        std::map<std::string, long long> targets;
        std::array<std::array<double, OUTSIDE_SEEN>, GOAL_NEEDS> things{};
        std::array<std::array<double, ACTION_COUNT>, GOAL_NEEDS> deeds{};
        std::array<double, GOAL_NEEDS> ones{};
        long long ones_count = 0;
        // Desire (see DESIRE): goals held of each sort and how long held so far; desires formed and reached in lives;
        // what is liked, summed; companions liked.
        long long desiring = 0, far_desires = 0, far_needs = 0, desires_formed = 0, desires_reached = 0, desire_turns = 0, need_age = 0, desire_age = 0;
        std::array<double, OUTSIDE_SEEN> liked_things{};
        std::array<double, ACTION_COUNT> liked_deeds{};
        double liked_ones = 0.0;
        std::array<long long, SPARK_CUES> by_cue{};  // desires formed, by what woke them
        // Ingenuity (see OPENS_RATE): goals sought by steps, and how deep; in lives, chains begun, steps reached, chains
        // given up, steps reached by a link followed the first time; what is learnt opens what, summed.
        long long chaining = 0, chain_depth = 0, chains_begun = 0, steps_reached = 0, steps_given_up = 0, chains_unfinished = 0, first_followed = 0, links_held = 0;
        std::map<std::pair<int, int>, double> opens;
        // Projects (see PROJECT_PULL): who holds one, of which aim and way, own or confided; at their goals; in lives; worth.
        std::map<std::string, long long> projects;
        long long holding_project = 0, confided_held = 0, project_goals = 0, instructed_goals = 0, progressing = 0, taken = 0, given_up = 0,
                  instructions = 0, confidings = 0, p_stuck = 0, p_calls = 0, p_called_free = 0, p_silent_free = 0, by_sign = 0, by_word = 0, in_want = 0;
        std::array<double, PROJECT_AIMS> sureness{};
        // Vendettas and challenges (see VENDETTA, CHALLENGE_GLORY)
        std::array<long long, HELP_KINDS> help_kinds{};
        long long with_enemies = 0, enemies_held = 0, vendetta_goals = 0, v_formed = 0, v_settled = 0, v_ended = 0, c_made = 0, c_won = 0, c_faced = 0, c_held = 0, humbled = 0;
        double grudges = 0.0;
        std::array<double, PROJECT_AIMS> worth{};
        long long stuck_turns = 0, free_turns = 0, stuck_calls = 0, free_calls = 0, unstuck_called = 0, unstuck_silent = 0, helped = 0, helping = 0, stuck_now = 0;
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            ++alive;
            formed += agent->goals_formed;
            reached += agent->goals_reached;
            abandoned += agent->goals_abandoned;
            switched += agent->goals_switched;
            dropped += agent->goals_dropped;
            reach_turns += agent->goal_reach_turns;
            desires_formed += agent->desires_formed;
            desires_reached += agent->desires_reached;
            desire_turns += agent->desire_reach_turns;
            for (std::size_t cue = 0; cue < SPARK_CUES; ++cue) by_cue[cue] += agent->desires_by_cue[cue];
            for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) liked_things[thing] += agent->want_things[thing];
            for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) liked_deeds[deed] += agent->want_deeds[deed];
            for (const ReliefOne& one : agent->relief_ones) liked_ones += one.want;
            chains_begun += agent->chains_begun;
            steps_reached += agent->steps_reached;
            steps_given_up += agent->steps_given_up;
            chains_unfinished += agent->chains_unfinished;
            first_followed += agent->links_first_followed;
            links_held += static_cast<long long>(agent->opens.size());
            stuck_turns += agent->stuck_turns;  // asking (see HELPED_JOY)
            free_turns += agent->free_turns;
            stuck_calls += agent->stuck_calls;
            free_calls += agent->free_calls;
            unstuck_called += agent->unstuck_after_call;
            unstuck_silent += agent->unstuck_silent;
            helped += agent->helped;
            helping += agent->helping;
            stuck_now += agent->stuck && agent->goal_kind != NoGoal;
            taken += agent->projects_taken;
            given_up += agent->projects_given_up;
            instructions += agent->instructions_taken;
            confidings += agent->confided;
            for (std::size_t aim = 0; aim < PROJECT_AIMS; ++aim) {
                worth[aim] += std::abs(agent->aim_value[aim]);
                sureness[aim] += std::abs(agent->aim_agree[aim]);
            }
            for (std::size_t kind = 0; kind < HELP_KINDS; ++kind) help_kinds[kind] += agent->help_given[kind];
            with_enemies += !agent->enemies.empty();
            enemies_held += static_cast<long long>(agent->enemies.size());
            for (const Enemy& enemy : agent->enemies) grudges += enemy.grudge;
            vendetta_goals += agent->goal_kind != NoGoal && agent->goal_vendetta;
            v_formed += agent->vendettas_formed;
            v_settled += agent->vendettas_settled;
            v_ended += agent->vendettas_ended;
            c_made += agent->challenges_made;
            c_won += agent->challenges_won;
            c_faced += agent->challenges_faced;
            c_held += agent->challenges_held;
            humbled += agent->humbled_until > world.turn();
            p_stuck += agent->project_stuck_turns;
            p_calls += agent->project_stuck_calls;
            p_called_free += agent->project_unstuck_after_call;
            p_silent_free += agent->project_unstuck_silent;
            by_sign += agent->instructed_by_sign;
            by_word += agent->instructed_by_word;
            in_want += agent->in_want;
            if (agent->project_aim >= 0) {
                ++holding_project;
                confided_held += agent->project_confided;
                progressing += world.turn() - agent->project_progress_turn <= DAY_LENGTH;
                ++projects[std::string(agent->project_dir > 0 ? "raise " : "lower ") + std::string(AIM_NAMES[static_cast<std::size_t>(agent->project_aim)])];
            }
            project_goals += agent->goal_kind != NoGoal && agent->goal_project;
            instructed_goals += agent->goal_kind != NoGoal && agent->goal_instructed;
            for (const OpensLink& link : agent->opens) opens[{link.from, link.to}] += link.strength;
            if (agent->goal_kind != NoGoal && !agent->goal_steps.empty()) {
                ++chaining;
                chain_depth += static_cast<long long>(agent->goal_steps.size());
            }
            if (agent->has_needs) {
                const auto at = std::max_element(agent->needs.begin(), agent->needs.end());
                if (*at >= GOAL_SATED) ++worst[static_cast<std::size_t>(at - agent->needs.begin())];
            }
            for (std::size_t n = 0; n < GOAL_NEEDS; ++n) {
                for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) things[n][thing] += agent->relief_things[n][thing];
                for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) deeds[n][deed] += agent->relief_deeds[n][deed];
            }
            for (const ReliefOne& one : agent->relief_ones) {
                ++ones_count;
                for (std::size_t n = 0; n < GOAL_NEEDS; ++n) ones[n] += one.relief[n];
            }
            if (agent->goal_kind == NoGoal) continue;
            ++holding;
            ++kinds[static_cast<std::size_t>(agent->goal_kind)];
            const bool afar = agent->goal_remembered;  // out of sight, sought at a remembered place (PLACE_MEMORY)
            if (agent->goal_desire) {
                ++desiring;
                far_desires += afar;
                desire_age += world.turn() - agent->goal_turn;
            } else if (agent->goal_need >= 0) {
                ++for_need[static_cast<std::size_t>(agent->goal_need)];
                far_needs += afar;
                need_age += world.turn() - agent->goal_turn;
            }
            urgency += agent->goal_urgency;
            const std::string target = agent->goal_kind == GoalForThing
                ? std::string(SENSES[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(agent->goal_target)])])
                : agent->goal_kind == GoalForDeed ? "do " + std::string(ACTIONS[static_cast<std::size_t>(agent->goal_target)])
                : "a companion";
            ++targets[target + (agent->goal_vendetta ? std::string(" (vendetta)") : agent->goal_desire ? std::string(" (desired)") : agent->goal_project ? std::string(" (project)")
                                : agent->goal_instructed ? std::string(" (instructed)")
                                : agent->goal_need >= 0 ? " (for " + std::string(NEED_NAMES[static_cast<std::size_t>(agent->goal_need)]) + ")" : std::string())];
        }
        if (alive == 0) continue;
        Json needs = Json::object();
        for (std::size_t n = 0; n < GOAL_NEEDS; ++n) {
            std::vector<std::pair<double, std::string>> best;
            for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing)
                best.emplace_back(things[n][thing] / static_cast<double>(alive), "near " + std::string(SENSES[static_cast<std::size_t>(OUTSIDE_SENSES[thing])]));
            for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed)
                best.emplace_back(deeds[n][deed] / static_cast<double>(alive), "do " + std::string(ACTIONS[deed]));
            std::sort(best.begin(), best.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            Json top = Json::array();
            for (std::size_t at = 0; at < std::min<std::size_t>(5, best.size()); ++at) top.push_back({{"what", best[at].second}, {"relief", best[at].first}});
            needs[std::string(NEED_NAMES[n])] = {{"held_for", for_need[n]}, {"worst_need_share", ratio(static_cast<double>(worst[n]), static_cast<double>(alive))},
                                                  {"eased_most_by", top},
                                                  {"companion_relief", ones_count > 0 ? Json(ones[n] / static_cast<double>(ones_count)) : Json(nullptr)}};
        }
        std::vector<std::pair<double, std::string>> liked;
        for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing)
            liked.emplace_back(liked_things[thing] / static_cast<double>(alive), "near " + std::string(SENSES[static_cast<std::size_t>(OUTSIDE_SENSES[thing])]));
        for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) liked.emplace_back(liked_deeds[deed] / static_cast<double>(alive), "do " + std::string(ACTIONS[deed]));
        std::sort(liked.begin(), liked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        Json most_liked = Json::array();
        for (std::size_t at = 0; at < std::min<std::size_t>(8, liked.size()); ++at) most_liked.push_back({{"what", liked[at].second}, {"liked", liked[at].first}});
        const long long needing = holding - desiring;
        const Json desire = {
            {"holding_share", ratio(static_cast<double>(desiring), static_cast<double>(alive))},
            {"share_of_goals", ratio(static_cast<double>(desiring), static_cast<double>(holding))},
            {"held_so_far", {{"desire", desiring > 0 ? Json(static_cast<double>(desire_age) / static_cast<double>(desiring)) : Json(nullptr)},
                             {"need", needing > 0 ? Json(static_cast<double>(need_age) / static_cast<double>(needing)) : Json(nullptr)}}},
            {"in_lives", {{"formed", desires_formed}, {"reached", desires_reached},
                          {"mean_turns_to_reach", desires_reached > 0 ? Json(static_cast<double>(desire_turns) / static_cast<double>(desires_reached)) : Json(nullptr)}}},
            {"sought_at_remembered_place", {{"desire", ratio(static_cast<double>(far_desires), static_cast<double>(desiring))},
                                            {"need", ratio(static_cast<double>(far_needs), static_cast<double>(needing))}}},
            {"sparked_by", [&] {  // of desires formed in lives, the share woken by each cue
                 long long all = 0;
                 for (const long long count : by_cue) all += count;
                 return Json{{"seen", ratio(static_cast<double>(by_cue[CueSeen]), static_cast<double>(all))},
                             {"remembered_place", ratio(static_cast<double>(by_cue[CueRemembered]), static_cast<double>(all))},
                             {"seen_done", ratio(static_cast<double>(by_cue[CueSeenDone]), static_cast<double>(all))},
                             {"heard", ratio(static_cast<double>(by_cue[CueHeard]), static_cast<double>(all))},
                             {"unknown", ratio(static_cast<double>(by_cue[CueNone]), static_cast<double>(all))},
                             {"counted", all}};
             }()},
            {"most_liked", most_liked},
            {"companion_liked", ones_count > 0 ? Json(liked_ones / static_cast<double>(ones_count)) : Json(nullptr)}};
        const auto node_name = [](int node) {
            return node < OUTSIDE_SEEN ? "near " + std::string(SENSES[static_cast<std::size_t>(OUTSIDE_SENSES[static_cast<std::size_t>(node)])])
                                       : "do " + std::string(ACTIONS[static_cast<std::size_t>(node - OUTSIDE_SEEN)]);
        };
        std::vector<std::pair<double, std::pair<int, int>>> strongest;
        for (const auto& [link, sum] : opens) strongest.emplace_back(sum / static_cast<double>(alive), link);
        std::sort(strongest.begin(), strongest.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        Json learnt = Json::array();
        for (std::size_t at = 0; at < std::min<std::size_t>(10, strongest.size()); ++at)
            learnt.push_back({{"what", node_name(strongest[at].second.first)}, {"opens", node_name(strongest[at].second.second)}, {"strength", strongest[at].first}});
        const Json ingenuity = {
            {"chaining_share_of_goals", ratio(static_cast<double>(chaining), static_cast<double>(holding))},
            {"mean_depth", chaining > 0 ? Json(static_cast<double>(chain_depth) / static_cast<double>(chaining)) : Json(nullptr)},
            {"in_lives", {{"chains_begun", chains_begun}, {"steps_reached", steps_reached}, {"steps_given_up", steps_given_up}, {"goals_ended_with_steps_open", chains_unfinished},
                          {"steps_by_a_link_first_followed", first_followed},
                          {"first_followed_share", ratio(static_cast<double>(first_followed), static_cast<double>(steps_reached))}}},
            {"links_held_mean", static_cast<double>(links_held) / static_cast<double>(alive)},
            {"strongest_links", learnt}};
        std::vector<std::pair<long long, std::string>> held(targets.size());
        std::transform(targets.begin(), targets.end(), held.begin(), [](const auto& kv) { return std::make_pair(kv.second, kv.first); });
        std::sort(held.begin(), held.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        Json common = Json::array();
        for (std::size_t at = 0; at < std::min<std::size_t>(8, held.size()); ++at) common.push_back({{"goal", held[at].second}, {"holders", held[at].first}});
        result[std::string(species_name(species))] = {
            {"alive", alive}, {"holding_share", ratio(static_cast<double>(holding), static_cast<double>(alive))},
            {"things", kinds[GoalForThing]}, {"companions", kinds[GoalForOne]}, {"deeds", kinds[GoalForDeed]},
            {"mean_urgency", holding > 0 ? Json(urgency / static_cast<double>(holding)) : Json(nullptr)},
            {"common_goals", common},
            {"in_lives", {{"formed", formed}, {"reached", reached}, {"given_up", abandoned}, {"switched", switched}, {"let_go", dropped},
                          {"reached_share", ratio(static_cast<double>(reached), static_cast<double>(reached + abandoned + dropped))},
                          {"mean_turns_to_reach", reached > 0 ? Json(static_cast<double>(reach_turns) / static_cast<double>(reached)) : Json(nullptr)}}},
            {"needs", needs}, {"desire", desire}, {"ingenuity", ingenuity},
            {"asking", {{"stuck_share_of_goals", ratio(static_cast<double>(stuck_now), static_cast<double>(holding))},
                        {"calls_per_turn_stuck", ratio(static_cast<double>(stuck_calls), static_cast<double>(stuck_turns))},
                        {"calls_per_turn_free", ratio(static_cast<double>(free_calls), static_cast<double>(free_turns))},
                        {"came_free_soon_after_a_call", unstuck_called}, {"came_free_unasked", unstuck_silent},
                        {"came_free_per_stuck_call", ratio(static_cast<double>(unstuck_called), static_cast<double>(stuck_calls))},
                        {"came_free_per_silent_stuck_turn", ratio(static_cast<double>(unstuck_silent), static_cast<double>(stuck_turns - stuck_calls))},
                        {"helped_usefully", helped}, {"helped_others_usefully", helping},
                        {"useful_help_by_kind", {{"gave", help_kinds[HelpGave]}, {"dropped", help_kinds[HelpDropped]}, {"defended", help_kinds[HelpDefended]},
                                                 {"led", help_kinds[HelpLed]}}}}},
            {"vendetta", {{"with_enemies_share", ratio(static_cast<double>(with_enemies), static_cast<double>(alive))},
                          {"enemies_per_holder", ratio(static_cast<double>(enemies_held), static_cast<double>(with_enemies))},
                          {"mean_grudge", ratio(grudges, static_cast<double>(enemies_held))},
                          {"vendetta_goals_share", ratio(static_cast<double>(vendetta_goals), static_cast<double>(holding))},
                          {"in_lives", {{"formed", v_formed}, {"settled_by_own_hand", v_settled}, {"ended_otherwise", v_ended}}}}},
            {"challenges", {{"made", c_made}, {"won_by_challenger", c_won}, {"faced_by_leaders", c_faced}, {"held_by_leaders", c_held},
                            {"humbled_now", humbled}}},
            {"projects", [&] {
                 Json held_aims = Json::array();
                 std::vector<std::pair<long long, std::string>> sorted;
                 for (const auto& [name, count] : projects) sorted.emplace_back(count, name);
                 std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                 for (const auto& [count, name] : sorted) held_aims.push_back({{"project", name}, {"holders", count}});
                 Json valued = Json::object(), sure = Json::object();
                 for (std::size_t aim = 0; aim < PROJECT_AIMS; ++aim) {
                     valued[std::string(AIM_NAMES[aim])] = worth[aim] / static_cast<double>(alive);
                     sure[std::string(AIM_NAMES[aim])] = sureness[aim] / static_cast<double>(alive);
                 }
                 return Json{{"holding_share", ratio(static_cast<double>(holding_project), static_cast<double>(alive))},
                             {"in_want_share", ratio(static_cast<double>(in_want), static_cast<double>(alive))},  // see HOSTILITY_IN_WANT
                             {"confided_share_of_holders", ratio(static_cast<double>(confided_held), static_cast<double>(holding_project))},
                             {"progressing_share_of_holders", ratio(static_cast<double>(progressing), static_cast<double>(holding_project))},
                             {"project_goals_share", ratio(static_cast<double>(project_goals), static_cast<double>(holding))},
                             {"instructed_goals_share", ratio(static_cast<double>(instructed_goals), static_cast<double>(holding))},
                             {"held", held_aims},
                             {"in_lives", {{"taken_up", taken}, {"given_up", given_up}, {"instructions_done", instructions}, {"plans_confided", confidings}}},
                             {"mean_worth", valued}, {"mean_consistency", sure},
                             {"asking_for_projects", {{"calls_per_stuck_project_turn", ratio(static_cast<double>(p_calls), static_cast<double>(p_stuck))},
                                                      {"came_free_per_stuck_project_call", ratio(static_cast<double>(p_called_free), static_cast<double>(p_calls))},
                                                      {"came_free_per_silent_stuck_project_turn", ratio(static_cast<double>(p_silent_free), static_cast<double>(p_stuck - p_calls))},
                                                      {"instructions_by_sign", by_sign}, {"instructions_by_word", by_word}}}};
             }()}};
    }
    return result;
}

Json Probe::diary(Simulation& world) const {
    Json entries = Json::array();
    for (const Simulation::Milestone& entry : world.diary()) {
        entries.push_back({{"turn", entry.turn}, {"event", entry.event}, {"species", entry.species}, {"craft", entry.craft}, {"who", entry.who}});
    }
    return {{"turn", world.turn()}, {"since", world.diary_since()}, {"entries", entries}};
}

// Trade would show as gifts returned: one that gives to another is given something back by it later, the more so than
// chance, and the more so in another kind of possession (an exchange). Each species is read apart.
Json Probe::gifts(Simulation& world) const {
    static constexpr std::array<const char*, 3> KINDS = {"hide", "weapon", "armour"};
    const std::vector<Simulation::Gift> all = world.gifts_so_far();
    Json bySpecies = Json::object();
    for (std::size_t index = 0; index < SPECIES.size(); ++index) {
        std::vector<const Simulation::Gift*> list;
        for (const auto& gift : all) {
            if (static_cast<std::size_t>(gift.species) == index) list.push_back(&gift);
        }
        if (list.empty()) continue;
        std::map<std::pair<int, int>, std::vector<const Simulation::Gift*>> byPair;  // (giver, receiver), in order
        std::unordered_map<int, std::vector<const Simulation::Gift*>> byGiver, byReceiver;
        for (const auto* gift : list) {
            byPair[{gift->giver, gift->receiver}].push_back(gift);
            byGiver[gift->giver].push_back(gift);
            byReceiver[gift->receiver].push_back(gift);
        }
        long long kin = 0, sameColour = 0, returned = 0, exchanged = 0, receiverGaveLater = 0, passedOn = 0, giverGotLater = 0;
        long long lagTotal = 0;
        std::array<long long, 3> kinds{};
        for (const auto* gift : list) {
            kin += gift->kin;
            sameColour += gift->giver_realm >= 0 && gift->giver_realm == gift->receiver_realm;
            ++kinds[static_cast<std::size_t>(std::clamp(gift->possession, 0, 2))];
            const auto back = byPair.find({gift->receiver, gift->giver});
            const Simulation::Gift* firstBack = nullptr;
            if (back != byPair.end()) {
                for (const auto* other : back->second) {
                    if (other->turn > gift->turn || (other->turn == gift->turn && other != gift)) { firstBack = other; break; }
                }
            }
            if (firstBack) {
                ++returned;
                lagTotal += firstBack->turn - gift->turn;
                exchanged += firstBack->possession != gift->possession;
            }
            const auto later = byGiver.find(gift->receiver);
            if (later != byGiver.end()) {
                bool any = false, onward = false;
                for (const auto* other : later->second) {
                    if (other->turn < gift->turn) continue;
                    any = true;
                    onward |= other->receiver != gift->giver;
                }
                receiverGaveLater += any;
                passedOn += onward;
            }
            const auto got = byReceiver.find(gift->giver);
            if (got != byReceiver.end()) {
                giverGotLater += std::any_of(got->second.begin(), got->second.end(), [&](const auto* other) { return other->turn > gift->turn; });
            }
        }
        long long pairsRepeated = 0, mutualPairs = 0;
        for (const auto& [pair, gifts] : byPair) {
            pairsRepeated += gifts.size() > 1;
            mutualPairs += pair.first < pair.second && byPair.contains({pair.second, pair.first});
        }
        const double n = static_cast<double>(list.size());
        Json possessions = Json::object();
        for (std::size_t kind = 0; kind < KINDS.size(); ++kind) possessions[KINDS[kind]] = kinds[kind];
        bySpecies[std::string(SPECIES[index])] = {
            {"gifts", list.size()},
            {"givers", byGiver.size()},
            {"receivers", byReceiver.size()},
            {"possessions", possessions},
            {"to_kin", kin / n},
            {"to_own_colour", sameColour / n},
            {"pairs", byPair.size()},
            {"pairs_giving_more_than_once", pairsRepeated},
            {"pairs_giving_both_ways", mutualPairs},
            {"returned", returned / n},
            {"returned_in_another_kind", exchanged / n},
            {"mean_turns_until_returned", returned ? static_cast<double>(lagTotal) / returned : 0.0},
            {"receiver_gave_anything_later", receiverGaveLater / n},
            {"receiver_passed_a_gift_on", passedOn / n},
            {"giver_received_anything_later", giverGotLater / n}};
    }
    // Offers: how often accepted, and who comes off better, the sharper or the duller of the two.
    static constexpr std::array<const char*, GOODS> GOOD_NAMES = {"hide", "weapon", "armour", "bow", "meat", "fruit", "wagon"};
    const std::vector<Simulation::Trade> trades = world.trades_so_far();
    Json offers = Json::object();
    for (std::size_t index = 0; index < SPECIES.size(); ++index) {
        long long made = 0, withdrawn = 0, accepted = 0, fair = 0, sharperGained = 0, sharperCounted = 0;
        long long hawked = 0, farTotal = 0;  // see HAWK_JOY
        std::array<long long, 5> hawkCalls{};
        double offererGain = 0.0, ownerGain = 0.0;
        std::array<long long, GOODS> wanted{}, given{};
        for (const auto& trade : trades) {
            if (static_cast<std::size_t>(trade.species) != index) continue;
            ++made;
            withdrawn += trade.withdrawn;
            if (!trade.accepted) continue;
            ++accepted;
            if (trade.hawked) {
                ++hawked;
                farTotal += trade.hawk_far;
                if (trade.hawk_call >= 0 && trade.hawk_call < 5) ++hawkCalls[static_cast<std::size_t>(trade.hawk_call)];
            }
            fair += trade.offerer_gain > 0 && trade.owner_gain > 0;
            offererGain += trade.offerer_gain;
            ownerGain += trade.owner_gain;
            ++wanted[static_cast<std::size_t>(trade.wanted)];
            ++given[static_cast<std::size_t>(trade.offered)];
            if (trade.offerer_wits != trade.owner_wits) {
                ++sharperCounted;
                const bool offererSharper = trade.offerer_wits > trade.owner_wits;
                sharperGained += (offererSharper ? trade.offerer_gain - trade.owner_gain : trade.owner_gain - trade.offerer_gain) > 0;
            }
        }
        if (!made) continue;
        Json taken = Json::object(), paid = Json::object();
        for (std::size_t good = 0; good < GOODS; ++good) {
            taken[GOOD_NAMES[good]] = wanted[good];
            paid[GOOD_NAMES[good]] = given[good];
        }
        const double deals = std::max<long long>(1, accepted);
        offers[std::string(SPECIES[index])] = {
            {"offers", made},
            {"withdrawn", withdrawn},
            {"accepted", accepted},
            {"accepted_share_of_those_put", made > withdrawn ? static_cast<double>(accepted) / (made - withdrawn) : 0.0},
            {"both_truly_gained", fair / deals},
            {"mean_gain_of_offerer", offererGain / deals},
            {"mean_gain_of_owner", ownerGain / deals},
            {"sharper_came_off_better", sharperCounted ? static_cast<double>(sharperGained) / sharperCounted : 0.0},
            {"goods_wanted", taken},
            {"goods_offered", paid},
            {"hawked", hawked},
            {"hawked_share", static_cast<double>(hawked) / deals},
            {"buyers_came_from", hawked ? static_cast<double>(farTotal) / hawked : 0.0},
            {"hawk_calls", hawkCalls},
            {"hawk_calls_same", [&] {  // the commonest call's share of the hawked deals with a call, against 0.2 by chance
                 long long all = 0, most = 0;
                 for (const long long n : hawkCalls) {
                     all += n;
                     most = std::max(most, n);
                 }
                 return all ? static_cast<double>(most) / all : 0.0;
             }()}};
    }
    return {{"turn", world.turn()},
            {"logged", all.size()},
            {"offers", offers},
            {"since", all.empty() ? world.turn() : all.front().turn},
            {"species", bySpecies}};
}

// Opinion and land. Each animal's regard for a colour group is its regard for that colour (its faction memory), none if it
// holds no view. Read two ways:
//   animals: for every animal and every land-holding group not its own, how often it stands in that group's land, by
//   what it thinks of the group: hostile (-0.5 or below), cool, warm, friendly (0.5 or above), or no view.
//   groups: for every two land-holding groups, what the first's members think of the second, on average, and whether
//   they are at war (contesting land) or at peace.
Json Probe::opinions(Simulation& world) const {
    const auto view_of = [](const Bitzkey& agent, std::uint32_t ring) -> std::optional<double> {
        for (const Faction& faction : agent.factions) {
            if (colour_difference(faction.ring, ring) <= FACTION_WIDTH) return faction.regard;
        }
        return std::nullopt;
    };
    std::map<int, const Realm*> holders;  // the groups holding land
    for (const auto& [identifier, realm] : world.realms()) {
        if (!realm.patches.empty()) holders[identifier] = &realm;
    }
    static constexpr std::array<const char*, 5> BUCKETS = {"hostile", "cool", "warm", "friendly", "no_view"};
    const auto bucket = [](std::optional<double> regard) -> std::size_t {
        if (!regard) return 4;
        return *regard <= -0.5 ? 0 : *regard < 0 ? 1 : *regard < 0.5 ? 2 : 3;
    };
    std::array<long long, 5> pairs{}, inside{};
    std::map<std::pair<int, int>, std::pair<double, long long>> groupView;  // (of, about): regard summed, views held
    std::map<std::pair<int, int>, long long> groupInside;  // (of, about): members standing in the other's land
    std::map<int, long long> membersAlive;
    double trespasserViewOfOwner = 0.0, trespasserViewOfOthers = 0.0;
    long long trespasserOwnerViews = 0, trespasserOtherViews = 0;
    for (const Bitzkey* agent : world.living()) {
        if (agent->species == Species::Plant || agent->realm < 0) continue;
        ++membersAlive[agent->realm];
        std::set<int> owners;  // the groups whose land it stands in
        if (const LandClaims* land = world.claims_at(agent->x, agent->y)) {
            for (const Claim& claim : *land) {
                if (claim.realm >= 0 && claim.realm != agent->realm) owners.insert(claim.realm);
            }
        }
        for (const auto& [identifier, realm] : holders) {
            if (identifier == agent->realm) continue;
            const std::optional<double> view = view_of(*agent, realm->ring);
            const std::size_t at = bucket(view);
            const bool in = owners.contains(identifier);
            ++pairs[at];
            inside[at] += in;
            groupInside[{agent->realm, identifier}] += in;
            if (view) {
                auto& [sum, count] = groupView[{agent->realm, identifier}];
                sum += *view;
                ++count;
                if (!owners.empty()) {
                    if (in) {
                        trespasserViewOfOwner += *view;
                        ++trespasserOwnerViews;
                    } else {
                        trespasserViewOfOthers += *view;
                        ++trespasserOtherViews;
                    }
                }
            }
        }
    }
    Json animals = Json::object();
    for (std::size_t at = 0; at < BUCKETS.size(); ++at) {
        animals[BUCKETS[at]] = {{"pairs", pairs[at]}, {"standing_in_their_land", inside[at]},
                                {"share_in_their_land", pairs[at] ? Json(static_cast<double>(inside[at]) / pairs[at]) : Json(nullptr)}};
    }
    const auto mean = [](double sum, long long count) { return count ? Json(sum / count) : Json(nullptr); };
    // Groups: at war or at peace, and what each side thinks of the other.
    std::set<std::pair<int, int>> atWar;
    for (const War& war : world.wars()) {
        atWar.insert({war.first, war.second});
        atWar.insert({war.second, war.first});
    }
    double warSum = 0.0, peaceSum = 0.0;
    long long warPairs = 0, peacePairs = 0;
    Json wars = Json::array();
    for (const auto& [key, held] : groupView) {
        const auto& [sum, count] = held;
        if (count < 5) continue;  // too few views to speak for the group
        const double regard = sum / count;
        if (atWar.contains(key)) {
            warSum += regard;
            ++warPairs;
            const long long members = membersAlive[key.first];
            wars.push_back({{"group", key.first}, {"about", key.second}, {"mean_regard", regard}, {"views", count},
                            {"members_in_their_land", groupInside[key]}, {"members", members}});
        } else {
            peaceSum += regard;
            ++peacePairs;
        }
    }
    return {{"turn", world.turn()},
            {"land_holding_groups", holders.size()},
            {"animals", animals},
            {"trespassers", {{"regard_for_the_land_they_stand_in", mean(trespasserViewOfOwner, trespasserOwnerViews)},
                             {"regard_for_other_land_holders", mean(trespasserViewOfOthers, trespasserOtherViews)}}},
            {"groups", {{"at_war", {{"pairs", warPairs}, {"mean_regard", mean(warSum, warPairs)}}},
                        {"at_peace", {{"pairs", peacePairs}, {"mean_regard", mean(peaceSum, peacePairs)}}},
                        {"wars", wars}}}};
}

Json Probe::lands(Simulation& world) const {
    // Colour groups and their lands: per species, how many groups, how many hold land, the living in their own land (and
    // of those, on land another group contests), trespassing (on land only other groups claim), and the marks of the
    // victor borne; the groups holding land, largest first; and the wars.
    const auto colour = [](std::uint32_t ring) {
        const Rgb rgb = color_from_word(ring);
        char text[8];
        std::snprintf(text, sizeof text, "#%02x%02x%02x", rgb.r, rgb.g, rgb.b);
        return std::string(text);
    };
    Json species_rows = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        long long groups = 0, holding = 0, large = 0, squares = 0, living = 0, home = 0, contested = 0, trespassing = 0, warriors = 0, prestige = 0;
        for (const auto& [identifier, realm] : world.realms()) {
            if (realm.species != species) continue;
            groups += 1;
            large += realm.members >= LAND_SIZE;
            holding += !realm.patches.empty();
            squares += static_cast<long long>(realm.patches.size());
        }
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species) continue;
            living += 1;
            const bool own = world.in_own_land(*agent);
            home += own;
            contested += own && world.trespassing(*agent);  // its own land, claimed by another too
            trespassing += !own && world.trespassing(*agent);
            warriors += agent->mark == WarriorMark;
            prestige += agent->mark == PrestigeMark;
        }
        species_rows[std::string(species_name(species))] = {
            {"groups", groups}, {"groups_large_enough", large}, {"groups_holding_land", holding}, {"squares_held", squares},
            {"living", living}, {"in_own_land", home}, {"on_contested_own_land", contested}, {"trespassing", trespassing},
            {"marks", {{"warrior", warriors}, {"prestige", prestige}}}};
    }
    std::vector<const Realm*> holders;
    for (const auto& [identifier, realm] : world.realms()) {
        if (!realm.patches.empty()) holders.push_back(&realm);
    }
    std::sort(holders.begin(), holders.end(), [](const Realm* a, const Realm* b) { return a->patches.size() > b->patches.size(); });
    Json groups = Json::array();
    for (const Realm* realm : holders) {
        if (groups.size() >= 50) break;
        long long contested = 0;
        for (const int patch : realm->patches) {
            const LandClaims* land = world.square_claims(patch);
            contested += land && (*land)[0].realm >= 0 && (*land)[1].realm >= 0;
        }
        groups.push_back({{"id", realm->identifier}, {"species", std::string(species_name(realm->species))}, {"colour", colour(realm->ring)},
                          {"members", realm->members}, {"squares", realm->patches.size()}, {"contested", contested},
                          {"war_standing", world.war_standing(realm->identifier)}});
    }
    Json wars = Json::array();
    for (const War& war : world.wars()) {
        const auto first = world.realms().find(war.first), second = world.realms().find(war.second);
        wars.push_back({{"first", war.first}, {"second", war.second},
                        {"species", first != world.realms().end() ? std::string(species_name(first->second.species)) : ""},
                        {"against", second != world.realms().end() ? std::string(species_name(second->second.species)) : ""},
                        {"first_kills", war.first_kills}, {"second_kills", war.second_kills}, {"since", war.since},
                        {"first_standing", world.war_standing(war.first, war.second)}});
    }
    return {{"turn", world.turn()}, {"square", world.land_patch()}, {"counted_every", LAND_TURNS}, {"size_to_claim", LAND_SIZE},
            {"species", species_rows}, {"groups_holding_land", groups}, {"wars", wars}};
}

Json Probe::minds(Simulation& world) const {
    world.sync_brains();  // every brain as it now is
    Json result = Json::object();
    for (const Species species : {Species::Grazer, Species::Omnivore, Species::Predator}) {
        std::vector<double> reaches;  // each brain's farthest value from nothing, for what it last sensed
        std::size_t thinking = 0, runaway = 0, neurons = 0, jammed = 0;
        double depth = 0, width = 0;
        std::array<double, 3> surprise{}, surprised{};  // by the third of its lifespan it is in: foresight learnt falls with age
        struct Fresh {
            int age, generation;
            double surprise, change;
        };
        std::vector<Fresh> fresh;  // only those whose surprise was measured this turn or the last
        for (const Bitzkey* agent : world.living()) {
            if (agent->species != species || !agent->brain) continue;
            ++thinking;
            depth += agent->brain->depth();
            width += agent->brain->width();
            if (!agent->has_last_senses) continue;
            const auto third = static_cast<std::size_t>(std::clamp(3.0 * agent->age / agent->lifespan, 0.0, 2.0));
            surprise[third] += agent->surprise;
            surprised[third] += 1;
            if (agent->surprised_turn >= world.turn() - 1) fresh.push_back({agent->age, agent->generation, agent->surprise, agent->change_size});
            const Values values = agent->brain->values(agent->last_senses);
            double reach = 0;
            for (const double value : values) reach = std::max(reach, std::abs(value));
            reaches.push_back(reach);
            runaway += reach > RUNAWAY_VALUE;
            const std::vector<std::vector<double>> found = agent->brain->activations(agent->last_senses);
            for (std::size_t layer = 1; layer < found.size(); ++layer) {
                for (const double output : found[layer]) {
                    ++neurons;
                    jammed += std::abs(output) > JAMMED;
                }
            }
        }
        std::sort(reaches.begin(), reaches.end());
        // Fresh surprise, by the third of the living by age (few live a third of their lifespan) and of the generations alive, each with how much changed:
        // relative is surprise over change, below 1 the better it foresaw than expecting nothing to change.
        const auto summary = [](const std::vector<const Fresh*>& group) {
            double sum = 0, change = 0;
            for (const Fresh* one : group) {
                sum += one->surprise;
                change += one->change;
            }
            const double n = std::max<double>(1, static_cast<double>(group.size()));
            return Json{{"n", group.size()}, {"surprise", sum / n}, {"change", change / n}, {"relative", change > 0 ? sum / change : 0.0}};
        };
        std::array<std::vector<const Fresh*>, 3> by_age, by_generation;
        std::sort(fresh.begin(), fresh.end(), [](const Fresh& a, const Fresh& b) { return a.age < b.age; });
        for (std::size_t place = 0; place < fresh.size(); ++place) by_age[std::min<std::size_t>(2, 3 * place / fresh.size())].push_back(&fresh[place]);
        std::vector<const Fresh*> by_birth;
        for (const Fresh& one : fresh) by_birth.push_back(&one);
        std::stable_sort(by_birth.begin(), by_birth.end(), [](const Fresh* a, const Fresh* b) { return a->generation < b->generation; });
        for (std::size_t place = 0; place < by_birth.size(); ++place) by_generation[std::min<std::size_t>(2, 3 * place / by_birth.size())].push_back(by_birth[place]);
        Json fresh_age = Json::array(), fresh_generation = Json::array();
        for (std::size_t third = 0; third < 3; ++third) {
            fresh_age.push_back(summary(by_age[third]));
            Json aged = summary(by_age[third]);
            if (!by_age[third].empty()) aged["ages"] = {by_age[third].front()->age, by_age[third].back()->age};
            fresh_age.back() = aged;
            Json group = summary(by_generation[third]);
            if (!by_generation[third].empty()) group["generations"] = {by_generation[third].front()->generation, by_generation[third].back()->generation};
            fresh_generation.push_back(group);
        }
        const auto at = [&](double share) { return reaches.empty() ? 0.0 : reaches[static_cast<std::size_t>(share * static_cast<double>(reaches.size() - 1))]; };
        const double count = std::max<double>(1, static_cast<double>(thinking));
        result[std::string(species_name(species))] = {{"thinking", thinking}, {"valued", reaches.size()}, {"depth", depth / count},
                                                      {"width", width / count}, {"value_median", at(0.5)}, {"value_p90", at(0.9)},
                                                      {"value_max", at(1.0)}, {"runaway", runaway}, {"neurons", neurons}, {"jammed", jammed},
                                                      {"surprise_by_age", {surprise[0] / std::max(1.0, surprised[0]), surprise[1] / std::max(1.0, surprised[1]), surprise[2] / std::max(1.0, surprised[2])}},
                                                      {"surprise_fresh", {{"by_age", fresh_age}, {"by_generation", fresh_generation}}}};
    }
    return {{"turn", world.turn()}, {"runaway_value", RUNAWAY_VALUE}, {"jammed_at", JAMMED}, {"minds", result}};
}

std::string Probe::brain_report_text(Simulation& world) const {
    world.sync_brains();  // every brain as it now is
    const auto alive = world.living();
    const std::vector<const Bitzkey*> animals(alive.begin(), alive.end());
    return brain_report(world.turn(), animals, world.insights());
}

std::string Probe::death_report_text(Simulation& world) const {
    std::string text;
    for (const std::string& line : death_report_lines(world.death_tally())) text += line + '\n';
    return text;
}

Json Probe::timings(Simulation& world) const {
    const Simulation::Timings& took = world.timings;
    Json actions = Json::object();
    for (int action = 0; action < ACTION_COUNT; ++action) {
        if (took.taken[static_cast<std::size_t>(action)]) {
            actions[std::string(ACTIONS[static_cast<std::size_t>(action)])] = {{"ms", took.actions[static_cast<std::size_t>(action)]},
                                                                                {"taken", took.taken[static_cast<std::size_t>(action)]}};
        }
    }
    return {{"turn", world.turn()},
            {"ms_total", {{"upkeep", took.upkeep}, {"sense", took.sense}, {"think", took.think}, {"learn", took.learn},
                          {"choose", took.choose}, {"act", took.act}, {"after", took.after}}},
            {"acting", actions}};
}

Json Probe::carrying(Simulation& world) const {
    int meat_piles = 0, fruit_piles = 0;
    long long meat = 0, fruit = 0, stone = 0, bone = 0, wood = 0;
    for (int y = 0; y < world.height(); ++y) {
        for (int x = 0; x < world.width(); ++x) {
            const int here = world.meat_pile_at(x, y), there = world.fruit_pile_at(x, y);
            meat_piles += here > 0;
            fruit_piles += there > 0;
            meat += here;
            fruit += there;
            stone += world.pile_at(x, y, StonePile);
            bone += world.pile_at(x, y, BonePile);
            wood += world.pile_at(x, y, WoodPile);
        }
    }
    const auto count = [&](Simulation::Carrying what) { return world.carrying[what].load(); };
    long long carried = 0;
    for (const auto& agent : world.agents()) carried += agent->load();
    return {{"turn", world.turn()},
            {"taken", {{"meat_from_kill", count(Simulation::MeatFromKill)}, {"meat_from_pile", count(Simulation::MeatFromPile)},
                       {"fruit_from_plant", count(Simulation::FruitFromPlant)}, {"fruit_torn", count(Simulation::FruitTorn)},
                       {"fruit_from_pile", count(Simulation::FruitFromPile)}}},
            {"dropped", {{"meat", count(Simulation::MeatDropped)}, {"fruit", count(Simulation::FruitDropped)}}},
            {"eaten", {{"from_pile", count(Simulation::PileEaten)}, {"carried", count(Simulation::CarriedEaten)}}},
            {"spoiled", count(Simulation::Spoiled)},
            {"now", {{"meat_piles", meat_piles}, {"meat", meat}, {"fruit_piles", fruit_piles}, {"fruit", fruit}, {"carried", carried},
                     {"stone", stone}, {"bone", bone}, {"wood", wood}}}};
}

void Probe::install(httplib::Server& server, const std::string& prefix) {
    const auto looked = [this](const std::function<Json(Simulation&)>& look) {
        Json result;
        run_([&](Simulation& world) { result = look(world); });
        return result;
    };
    server.Get(prefix + "/carrying", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return carrying(world); }));
    }));
    server.Get(prefix + "/state", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return state(world); }));
    }));
    server.Get(prefix + "/animals", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const auto number = [&](const char* name, int fallback) {
            return request.has_param(name) ? std::stoi(request.get_param_value(name)) : fallback;
        };
        const std::string species = request.get_param_value("species");
        const int x = number("x", 0), y = number("y", 0), radius = request.has_param("x") ? number("r", 5) : -1;
        const auto limit = static_cast<std::size_t>(std::max(0, number("limit", 200)));
        reply(response, looked([&](Simulation& world) { return animals(world, species, x, y, radius, limit); }));
    }));
    server.Get(prefix + R"(/animal/(\d+))", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const int identifier = number_in(request.matches);
        reply(response, looked([&](Simulation& world) { return animal(world, identifier); }));
    }));
    server.Get(prefix + R"(/family/(\d+))", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const int identifier = number_in(request.matches);
        reply(response, looked([&](Simulation& world) { return family(world, identifier); }));
    }));
    server.Get(prefix + "/herds", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const std::string species = request.get_param_value("species");
        const bool members = request.get_param_value("members") == "1";
        const int reach = request.has_param("reach") ? std::stoi(request.get_param_value("reach")) : HERD_REACH;
        reply(response, looked([&](Simulation& world) { return herds(world, species, members, reach); }));
    }));
    server.Post(prefix + "/watch", answered([this](const httplib::Request& request, httplib::Response& response) {
        const Json body = Json::parse(request.body.empty() ? std::string("{}") : request.body);
        if (!body.is_object() || !body.contains("ids") || !body["ids"].is_array()) throw std::invalid_argument("expected {\"ids\": [...]}");
        watch(body["ids"].get<std::vector<int>>(), body.value("keep", std::size_t{0}));
        reply(response, tracks());
    }));
    server.Get(prefix + "/watch", answered([this](const httplib::Request&, httplib::Response& response) { reply(response, tracks()); }));
    // The rest of the world.
    const auto param = [](const httplib::Request& request, const char* name, int fallback) {
        return request.has_param(name) ? std::stoi(request.get_param_value(name)) : fallback;
    };
    const auto text = [](httplib::Response& response, const std::string& body) {
        response.set_content(body, "text/plain; charset=utf-8");
    };
    server.Get(prefix + "/rules", answered([this](const httplib::Request&, httplib::Response& response) {
        Json result;
        run_([&](Simulation&) { result = rules(); });  // the rules hold while the world turns
        reply(response, result);
    }));
    server.Get(prefix + "/settings", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return settings(world); }));
    }));
    // Changing the world is for those on this machine. The web server marks all it passes on, and an outsider can't unmark it.
    const auto local_only = [](auto handler) {
        return [handler](const httplib::Request& request, httplib::Response& response) {
            if (request.has_header("X-Forwarded-For")) {
                reply(response, {{"error", "only from the machine itself"}});
                response.status = 403;
                return;
            }
            handler(request, response);
        };
    };
    server.Post(prefix + "/rules", local_only(answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const Json body = Json::parse(request.body.empty() ? std::string("{}") : request.body);
        if (!body.is_object() || !body.contains("rules")) throw std::invalid_argument("expected {\"rules\": {KEY: value, ...}}");
        reply(response, looked([&](Simulation& world) { return change_rules(world, body["rules"]); }));
    })));
    // The probe's counts set to zero, to start clean on purpose, as after a rule changes (see Simulation::each_count).
    server.Post(prefix + "/counts/reset", local_only(answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([](Simulation& world) {
            world.reset_counts();
            return Json{{"reset", true}, {"turn", world.turn()}};
        }));
    })));
    // A disaster begun now (see DROUGHT_YEARS): {"kind": "drought"|"crevasse"|"tremor", "share": 0.1-0.9 (drought, tremor),
    // "x", "y", "length" (crevasse: a column, its top row, its rows)}; what is left out is drawn.
    server.Post(prefix + "/disaster", local_only(answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const Json body = Json::parse(request.body.empty() ? std::string("{}") : request.body);
        reply(response, looked([&](Simulation& world) { return start_disaster(world, body); }));
    })));
    server.Get(prefix + "/disasters", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return disasters(world); }));
    }));
    server.Post(prefix + "/settings", local_only(answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const Json body = Json::parse(request.body.empty() ? std::string("{}") : request.body);
        reply(response, looked([&](Simulation& world) { return change_settings(world, body); }));
    })));
    server.Get(prefix + "/climate", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return climate(world); }));
    }));
    server.Get(prefix + "/grass", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const bool map = request.get_param_value("map") == "1";
        reply(response, looked([&](Simulation& world) { return grass(world, map); }));
    }));
    server.Get(prefix + "/cell", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const int x = param(request, "x", -1), y = param(request, "y", -1);
        reply(response, looked([&](Simulation& world) { return cell(world, x, y); }));
    }));
    server.Get(prefix + "/bodies", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const auto limit = static_cast<std::size_t>(std::max(0, param(request, "limit", 500)));
        reply(response, looked([&](Simulation& world) { return bodies(world, limit); }));
    }));
    server.Get(prefix + "/seeds", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const auto limit = static_cast<std::size_t>(std::max(0, param(request, "limit", 500)));
        reply(response, looked([&](Simulation& world) { return seeds(world, limit); }));
    }));
    server.Get(prefix + "/deaths", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const int since = param(request, "since", 0);
        const std::string species = request.get_param_value("species"), cause = request.get_param_value("cause");
        const auto limit = static_cast<std::size_t>(std::max(0, param(request, "limit", 500)));
        reply(response, looked([&](Simulation& world) { return deaths(world, since, species, cause, limit); }));
    }));
    server.Get(prefix + "/history", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const auto points = static_cast<std::size_t>(std::max(1, param(request, "points", 200)));
        reply(response, looked([&](Simulation& world) { return history(world, points); }));
    }));
    server.Get(prefix + "/insights", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return insights(world); }));
    }));
    server.Get(prefix + "/calls", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return calls(world); }));
    }));
    server.Get(prefix + "/call_meanings", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return call_meanings(world); }));
    }));
    server.Get(prefix + R"(/brain/(\d+))", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const int identifier = number_in(request.matches);
        const bool weights = request.get_param_value("weights") == "1";
        reply(response, looked([&](Simulation& world) { return brain(world, identifier, weights); }));
    }));
    server.Get(prefix + "/talk", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return talk(world); }));
    }));
    server.Get(prefix + "/values", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return values(world); }));
    }));
    server.Get(prefix + "/culture", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return culture(world); }));
    }));
    server.Get(prefix + "/goals", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return goals(world); }));
    }));
    server.Get(prefix + "/diary", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return diary(world); }));
    }));
    server.Get(prefix + "/terrain", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return terrain(world); }));
    }));
    server.Get(prefix + "/language", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return language(world); }));
    }));
    server.Get(prefix + "/self", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return self_model(world); }));
    }));
    server.Get(prefix + "/caches", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return caches(world); }));
    }));
    server.Get(prefix + "/drive", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return drive(world); }));
    }));
    server.Get(prefix + "/gaze", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return gaze(world); }));
    }));
    server.Get(prefix + "/self_knowledge", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return self_knowledge(world); }));
    }));
    server.Get(prefix + "/gear_compare", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return gear_compare(world); }));
    }));
    server.Get(prefix + "/intellect", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return by_intellect(world); }));
    }));
    server.Get(prefix + "/tellings", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return tellings(world); }));
    }));
    server.Get(prefix + "/informed", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const bool start = request.get_param_value("start") == "1", stop = request.get_param_value("stop") == "1";
        reply(response, looked([&](Simulation& world) { return informed(world, start, stop); }));
    }));
    server.Get(prefix + "/intent", answered([=, this](const httplib::Request& request, httplib::Response& response) {
        const bool start = request.get_param_value("start") == "1", stop = request.get_param_value("stop") == "1";
        reply(response, looked([&](Simulation& world) { return intent(world, start, stop); }));
    }));
    server.Get(prefix + "/eavesdrop", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return eavesdrop(world); }));
    }));
    server.Get(prefix + "/towns", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return towns(world); }));
    }));
    server.Get(prefix + "/opinions", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return opinions(world); }));
    }));
    server.Get(prefix + "/gifts", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return gifts(world); }));
    }));
    server.Get(prefix + "/lands", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return lands(world); }));
    }));
    server.Get(prefix + "/society", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return society(world); }));
    }));
    server.Get(prefix + "/regard", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return regard(world); }));
    }));
    server.Get(prefix + "/skills", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return skills(world); }));
    }));
    server.Get(prefix + "/minds", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return minds(world); }));
    }));
    server.Get(prefix + "/reports/brain", answered([=, this](const httplib::Request&, httplib::Response& response) {
        std::string body;
        run_([&](Simulation& world) { body = brain_report_text(world); });
        text(response, body);
    }));
    server.Get(prefix + "/reports/deaths", answered([=, this](const httplib::Request&, httplib::Response& response) {
        std::string body;
        run_([&](Simulation& world) { body = death_report_text(world); });
        text(response, body);
    }));
    server.Get(prefix + "/timings", answered([=, this](const httplib::Request&, httplib::Response& response) {
        reply(response, looked([this](Simulation& world) { return timings(world); }));
    }));
    server.Delete(prefix + "/watch", answered([this](const httplib::Request& request, httplib::Response& response) {
        unwatch(numbers_in(request.get_param_value("ids")));
        reply(response, tracks());
    }));
}

}  // namespace bitzkey::net

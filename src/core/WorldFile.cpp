#include "core/WorldFile.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <fstream>
#include <map>
#include <ostream>
#include <set>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "core/Rules.hpp"
#include "core/Simulation.hpp"

namespace bitzkey {

namespace {

using json = nlohmann::json;

static_assert(std::endian::native == std::endian::little, "world files hold little-endian numbers");

// Rules that say how this computer runs a world rather than how the world unfolds: loading keeps the user's own.
constexpr std::array<std::string_view, 1> MACHINE_RULES = {"USE_GPU"};
constexpr int OLD_WIDTH = 34;  // neurons in each hidden layer of a brain saved without a width

std::string genome_text(Dna dna) {  // 24 hex digits, and 4 more for the brain genes when it has any
    char text[29];
    std::snprintf(text, sizeof text, "%08X%016llX", dna.social, static_cast<unsigned long long>(dna.bits));
    if (dna.depth_gene != 0 || dna.width_gene != 0) {
        std::snprintf(text + 24, sizeof text - 24, "%02X%02X", static_cast<unsigned>(static_cast<std::uint8_t>(dna.depth_gene)),
                      static_cast<unsigned>(static_cast<std::uint8_t>(dna.width_gene)));
    }
    return text;
}

Dna genome_from(const json& value) {
    const std::string text = value.get<std::string>();
    if (text.size() != 24 && text.size() != 28) throw std::runtime_error("a genome isn't 24 or 28 hex digits");
    Dna dna(std::stoull(text.substr(8, 16), nullptr, 16), static_cast<std::uint32_t>(std::stoul(text.substr(0, 8), nullptr, 16)));
    if (text.size() == 28) {
        dna.depth_gene = static_cast<std::int8_t>(std::stoul(text.substr(24, 2), nullptr, 16));
        dna.width_gene = static_cast<std::int8_t>(std::stoul(text.substr(26, 2), nullptr, 16));
    }
    return dna;
}

// A name read back, kept for the program's life: an animal's last action is a view onto one.
std::string_view interned(const std::string& name) {
    static std::set<std::string, std::less<>> names;
    return *names.insert(name).first;
}

template <class T>
json optional_value(const std::optional<T>& value) {
    return value ? json(*value) : json(nullptr);
}

std::optional<int> optional_int(const json& value) {
    return value.is_null() ? std::nullopt : std::optional<int>(value.get<int>());
}

// The numbers part, as it is written.
// Bytes as base64 text, and back, for what is kept a byte at a time.
std::string to_base64(const std::int8_t* data, std::size_t size) {
    static constexpr char DIGITS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string text;
    for (std::size_t at = 0; at < size; at += 3) {
        std::uint32_t chunk = static_cast<std::uint8_t>(data[at]) << 16;
        if (at + 1 < size) chunk |= static_cast<std::uint8_t>(data[at + 1]) << 8;
        if (at + 2 < size) chunk |= static_cast<std::uint8_t>(data[at + 2]);
        text += DIGITS[chunk >> 18 & 63];
        text += DIGITS[chunk >> 12 & 63];
        text += at + 1 < size ? DIGITS[chunk >> 6 & 63] : '=';
        text += at + 2 < size ? DIGITS[chunk & 63] : '=';
    }
    return text;
}

std::string from_base64(const std::string& text) {
    std::string bytes;
    std::uint32_t chunk = 0;
    int bits = 0;
    for (const char digit : text) {
        int value;
        if (digit >= 'A' && digit <= 'Z') value = digit - 'A';
        else if (digit >= 'a' && digit <= 'z') value = digit - 'a' + 26;
        else if (digit >= '0' && digit <= '9') value = digit - '0' + 52;
        else if (digit == '+') value = 62;
        else if (digit == '/') value = 63;
        else continue;
        chunk = chunk << 6 | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes += static_cast<char>(chunk >> bits & 0xFF);
        }
    }
    return bytes;
}

// The numbers part, gathered as the record is made. Saved to a file, they go straight to a spill file beside it
// (most of a big world's save is numbers, and the save is made beside the running world), to be copied in after
// the record; else they are held in chunks of a fixed size, as one vector grown that big would need twice it.
struct Numbers {
    static constexpr std::size_t CHUNK = std::size_t(1) << 20;  // 8 MB of numbers a chunk
    std::vector<std::vector<double>> chunks;
    std::size_t total = 0;
    std::ostream* spill = nullptr;

    std::size_t size() const { return total; }
    std::size_t add(const double* first, std::size_t count) {
        const std::size_t at = total;
        if (spill) {
            spill->write(reinterpret_cast<const char*>(first), static_cast<std::streamsize>(count * sizeof(double)));
            total += count;
            return at;
        }
        while (count > 0) {
            if (chunks.empty() || chunks.back().size() == CHUNK) {
                chunks.emplace_back();
                chunks.back().reserve(CHUNK);
            }
            const std::size_t room = std::min(count, CHUNK - chunks.back().size());
            chunks.back().insert(chunks.back().end(), first, first + room);
            first += room;
            count -= room;
            total += room;
        }
        return at;
    }
    void write(std::ostream& out) const {
        for (const auto& chunk : chunks) {
            out.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(chunk.size() * sizeof(double)));
        }
    }
    template <class Container>
    std::size_t add(const Container& container) {
        return add(container.data(), container.size());
    }
    void add_layers(const std::vector<Layer>& layers, const Brain::OutputWeights& output_weights,
                    const Brain::OutputBiases& output_biases) {
        for (const Layer& layer : layers) {
            add(layer.weights);
            add(layer.biases);
        }
        for (const auto& row : output_weights) add(row);
        add(output_biases);
    }
    json brain(const std::shared_ptr<Brain>& brain) {
        if (!brain) return nullptr;
        const std::size_t at = total;
        add_layers(brain->layers, brain->output_weights, brain->output_biases);
        if (brain->traces) add_layers(brain->traces->layers, brain->traces->output_weights, brain->traces->output_biases);
        json record = {{"at", at}, {"depth", brain->depth()}, {"width", brain->width()}, {"traced", brain->traces.has_value()}};
        if (brain->skips) record["skips"] = true;  // left out without, as worlds saved before skips have it
        return record;
    }
    json senses(const Senses& senses) { return add(senses); }
};

// The numbers part, as it is read back, where it lies in the file.
struct Reader {
    const char* numbers;
    std::size_t count;
    // For a world saved with other senses: how many it saved, and where each sensed now lies among them, or -1.
    std::size_t saved_inputs = INPUT_SIZE;
    std::vector<int> sense_from;
    // For a world saved with other outputs (actions, calls): how many it saved, where each output now lies among
    // them, or -1, and what each action it saved is now, or -1 for one no longer an action.
    std::size_t saved_outputs = OUTPUT_COUNT;
    std::vector<int> output_from;
    std::vector<int> action_now;
    int action(int saved) const {
        if (action_now.empty()) return saved;
        return saved >= 0 && static_cast<std::size_t>(saved) < action_now.size() ? action_now[static_cast<std::size_t>(saved)] : -1;
    }
    bool uncentred = false;  // saved before brains read their senses centred: each is made to, choosing as before
    bool unscaled = false;   // saved before brains held their values in hundredths: each is made to

    // One set of saved senses at `at`, or one neuron's weights from them, as this version's senses.
    void read_senses(std::size_t at, double* into) const {
        if (sense_from.empty()) {
            std::memcpy(into, take(at, INPUT_SIZE), sizeof(double) * INPUT_SIZE);
            return;
        }
        std::vector<double> saved(saved_inputs);
        std::memcpy(saved.data(), take(at, saved_inputs), sizeof(double) * saved_inputs);
        for (int sense = 0; sense < INPUT_SIZE; ++sense) into[sense] = sense_from[sense] < 0 ? 0.0 : saved[static_cast<std::size_t>(sense_from[sense])];
    }

    const char* take(std::size_t at, std::size_t wanted) const {
        if (at + wanted > count) throw std::runtime_error("The world file's numbers are cut short.");
        return numbers + at * sizeof(double);
    }
    void read_layers(std::size_t& at, int depth, int width, std::vector<Layer>& layers, Brain::OutputWeights& output_weights,
                     Brain::OutputBiases& output_biases) const {
        layers.clear();
        const std::size_t neurons = static_cast<std::size_t>(width);
        for (int index = 0; index < depth; ++index) {
            Layer layer = Layer::zeros(width, index == 0 ? INPUT_SIZE : width);
            if (index == 0) {  // a row of senses for each neuron
                for (int neuron = 0; neuron < width; ++neuron, at += saved_inputs) read_senses(at, layer.row(neuron));
            } else {
                const std::size_t size = layer.weights.size();
                std::memcpy(layer.weights.data(), take(at, size), sizeof(double) * size);
                at += size;
            }
            std::memcpy(layer.biases.data(), take(at, neurons), sizeof(double) * neurons);
            at += neurons;
            layers.push_back(std::move(layer));
        }
        // An output added since starts unweighted, and one no longer had is let go.
        const auto saved_at = [&](std::size_t output) { return output_from.empty() ? static_cast<int>(output) : output_from[output]; };
        const std::size_t rows = at;
        for (std::size_t output = 0; output < output_weights.size(); ++output) {
            std::vector<double>& row = output_weights[output];
            row.assign(neurons, 0.0);
            if (const int from = saved_at(output); from >= 0) std::memcpy(row.data(), take(rows + static_cast<std::size_t>(from) * neurons, neurons), sizeof(double) * neurons);
        }
        at += saved_outputs * neurons;
        output_biases.fill(0.0);
        const char* biases = take(at, saved_outputs);
        for (std::size_t output = 0; output < output_biases.size(); ++output) {
            if (const int from = saved_at(output); from >= 0) std::memcpy(&output_biases[output], biases + static_cast<std::size_t>(from) * sizeof(double), sizeof(double));
        }
        at += saved_outputs;
    }
    // The brain saved at `record`, resized to fit the genome `dna` if it was saved another shape.
    std::shared_ptr<Brain> brain(const json& record, Dna dna) const {
        if (record.is_null()) return nullptr;
        auto brain = std::make_shared<Brain>();
        std::size_t at = record.at("at").get<std::size_t>();
        const int depth = record.at("depth").get<int>();
        const int width = record.contains("width") ? record.at("width").get<int>() : OLD_WIDTH;
        if (depth < 1 || width < 1 || width > BRAIN_MAX_WIDTH || depth > BRAIN_MAX_DEPTH) throw std::runtime_error("The world file holds a brain of no sensible shape.");
        read_layers(at, depth, width, brain->layers, brain->output_weights, brain->output_biases);
        brain->skips = record.contains("skips") && record.at("skips").get<bool>();
        for (int output = 0; output < OUTPUT_COUNT; ++output) {  // an output it never had, as a new brain holds it
            if (!output_from.empty() && output_from[static_cast<std::size_t>(output)] < 0) {
                brain->output_biases[static_cast<std::size_t>(output)] = fresh_bias(output) * (unscaled ? 1.0 : VALUE_SCALE);
            }
        }
        if (record.at("traced").get<bool>()) {
            Brain::Traces traces;
            read_layers(at, depth, width, traces.layers, traces.output_weights, traces.output_biases);
            brain->traces = std::move(traces);
        }
        if (uncentred) brain->centre_inputs();
        if (unscaled) brain->scale_values();
        const auto [fit_depth, fit_width] = brain_shape(dna);
        if (depth != fit_depth || width != fit_width) brain = std::make_shared<Brain>(brain->resized(fit_depth, fit_width));
        return brain;
    }
    Senses senses(const json& at) const {
        Senses senses{};
        read_senses(at.get<std::size_t>(), senses.data());
        return senses;
    }
};

// The whole-numbers part, as it is read back.
struct Whole {
    const char* ints;
    std::size_t count;

    std::int32_t operator[](std::size_t at) const {
        if (at >= count) throw std::runtime_error("The world file's whole numbers are cut short.");
        std::int32_t value;
        std::memcpy(&value, ints + at * sizeof value, sizeof value);
        return value;
    }
    std::uint32_t word(std::size_t at) const { return static_cast<std::uint32_t>((*this)[at]); }
};

template <class T>
void put(std::ostream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), sizeof value);
}

json mind_record(const Mind& mind) { return json(std::vector<double>(mind.begin(), mind.end())); }

Mind mind_from(const json& values) {
    Mind mind{};
    for (int trait = 0; trait < TEMPERAMENT_COUNT; ++trait) mind[trait] = values.at(trait).get<double>();
    return mind;
}

json lexicon_record(const std::vector<LexiconWord>& lexicon) {  // see LEXICON_SIZE
    json words = json::array();
    for (const LexiconWord& w : lexicon) {  // and the voice it was heard in, if another species' (see LexiconWord::voice)
        if (w.voice < 0) words.push_back({w.call, w.sounds[0], w.sounds[1], w.thing, w.regard, w.uses});
        else words.push_back({w.call, w.sounds[0], w.sounds[1], w.thing, w.regard, w.uses, w.voice});
    }
    return words;
}
json desire_record(const Bitzkey& agent) {  // see DESIRE: only what is not 0, each as index, wanted, spark, faded
    json things = json::array(), deeds = json::array();
    for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
        if (agent.want_things[thing] != 0.0 || agent.spark_things[thing] != 0.0 || agent.fade_things[thing] != 0.0)
            things.push_back({static_cast<int>(thing), agent.want_things[thing], agent.spark_things[thing], agent.fade_things[thing], agent.spark_from_things[thing]});
    }
    for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) {
        if (agent.want_deeds[deed] != 0.0 || agent.spark_deeds[deed] != 0.0 || agent.fade_deeds[deed] != 0.0)
            deeds.push_back({static_cast<int>(deed), agent.want_deeds[deed], agent.spark_deeds[deed], agent.fade_deeds[deed], agent.spark_from_deeds[deed]});
    }
    json places = json::array();  // see PLACE_MEMORY: thing, x, y, turn
    for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
        if (agent.place_turn[thing] >= 0) places.push_back({static_cast<int>(thing), agent.place_x[thing], agent.place_y[thing], agent.place_turn[thing]});
    }
    json head = {agent.good_drift, agent.joy_mark, agent.goal_desire ? 1 : 0, agent.desires_formed, agent.desires_reached, agent.desire_reach_turns};
    for (const int count : agent.desires_by_cue) head.push_back(count);  // then desires formed by what woke them (SparkCue)
    return {{"head", head},
            {"things", things}, {"deeds", deeds}, {"places", places}};
}
json ingenuity_record(const Bitzkey& agent) {  // see OPENS_RATE: a node saved as a thing's index, or -1 less a deed's
    const auto node = [](int n) { return n < OUTSIDE_SEEN ? n : -1 - (n - OUTSIDE_SEEN); };
    json links = json::array(), steps = json::array();
    for (const OpensLink& link : agent.opens) links.push_back({node(link.from), node(link.to), link.strength, link.used ? 1 : 0});
    for (const int step : agent.goal_steps) steps.push_back(node(step));
    json open = json::array();  // what was open to it last turn
    for (int n = 0; n < OPEN_NODES; ++n) {
        if (agent.was_open[static_cast<std::size_t>(n)]) open.push_back(node(n));
    }
    json failed = json::array();  // links given up for its present goal
    for (const auto& [from, to] : agent.failed_links) failed.push_back({node(from), node(to)});
    return {{"head", {agent.step_turn, agent.chain_goal_turn, 0, agent.chains_begun, agent.steps_reached,
                      agent.steps_given_up, agent.links_first_followed, agent.has_open ? 1 : 0, agent.chains_unfinished}},
            {"links", links}, {"steps", steps}, {"open", open}, {"failed", failed}};
}
json project_record(const Bitzkey& agent) {  // see PROJECT_PULL: deeds by number, things by index, only what is not 0
    json deeds = json::array(), things = json::array();
    for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) {
        if (agent.project_deeds[deed] != 0.0) deeds.push_back({static_cast<int>(deed), agent.project_deeds[deed]});
    }
    for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
        if (agent.project_things[thing] != 0.0) things.push_back({static_cast<int>(thing), agent.project_things[thing]});
    }
    return {{"values", agent.aim_value}, {"last", agent.aim_last}, {"agree", agent.aim_agree},
            {"asking", {agent.project_stuck_turns, agent.project_stuck_calls, agent.project_unstuck_after_call, agent.project_unstuck_silent,
                        agent.instructed_by_sign, agent.instructed_by_word}},
            {"head", {agent.aim_sampled ? 1 : 0, agent.project_aim, agent.project_dir, agent.project_turn, agent.project_progress_turn,
                      agent.project_x, agent.project_y, agent.project_group, agent.project_concept, agent.project_from, agent.project_waited,
                      agent.project_confided ? 1 : 0, agent.goal_project ? 1 : 0, agent.goal_instructed ? 1 : 0, agent.instructed_by,
                      agent.shown_step, agent.shown_turn, agent.plan_open ? 1 : 0, agent.projects_taken, agent.projects_given_up,
                      agent.project_progress_turns, agent.instructions_taken, agent.confided, agent.confided_to}},
            {"good", {agent.aim_good, agent.aim_good_drift, agent.project_last}}, {"deeds", deeds}, {"things", things}};
}
json goal_record(const Bitzkey& agent) {  // see GOAL_JOY: only reliefs learnt, the rest are none
    json needs = json::array();
    for (std::size_t n = 0; n < GOAL_NEEDS; ++n) {
        needs.push_back(agent.needs[n]);
        needs.push_back(agent.need_drift[n]);
    }
    json things = json::array(), deeds = json::array(), ones = json::array();
    for (std::size_t n = 0; n < GOAL_NEEDS; ++n) {
        for (std::size_t thing = 0; thing < OUTSIDE_SEEN; ++thing) {
            if (agent.relief_things[n][thing] != 0.0) things.push_back({static_cast<int>(n), static_cast<int>(thing), agent.relief_things[n][thing]});
        }
        for (std::size_t deed = 0; deed < ACTION_COUNT; ++deed) {
            if (agent.relief_deeds[n][deed] != 0.0) deeds.push_back({static_cast<int>(n), static_cast<int>(deed), agent.relief_deeds[n][deed]});
        }
    }
    for (const ReliefOne& one : agent.relief_ones) {
        json row = {one.one, one.close};
        for (const double r : one.relief) row.push_back(r);
        row.push_back(one.want);  // then what it liked of it, its spark, and pleasure in it faded (see DESIRE)
        row.push_back(one.spark);
        row.push_back(one.fade);
        row.push_back(one.seen_x);  // and where it was last seen, and when (see PLACE_MEMORY)
        row.push_back(one.seen_y);
        row.push_back(one.seen_turn);
        row.push_back(one.spark_from);  // and what woke its spark (SparkCue)
        ones.push_back(row);
    }
    return {{"head", {agent.goal_kind, agent.goal_target, agent.goal_need, agent.goal_turn, agent.goal_urgency, agent.goal_close,
                       agent.goals_formed, agent.goals_reached, agent.goals_abandoned, agent.goals_switched, agent.goals_dropped,
                       agent.goal_reach_turns, agent.has_needs ? 1 : 0}},
            {"needs", needs}, {"things", things}, {"deeds", deeds}, {"ones", ones}, {"desire", desire_record(agent)}, {"ingenuity", ingenuity_record(agent)}, {"project", project_record(agent)},
            {"vendetta", [&] {  // see VENDETTA, CHALLENGE_GLORY
                 json enemies = json::array();
                 for (const Enemy& enemy : agent.enemies)
                     enemies.push_back({enemy.one, enemy.grudge, enemy.spark, enemy.seen_x, enemy.seen_y, enemy.seen_turn, enemy.settled ? 1 : 0});
                 return json{{"enemies", enemies},
                             {"head", {agent.goal_vendetta ? 1 : 0, agent.humbled_until, agent.vendettas_formed, agent.vendettas_settled, agent.vendettas_ended,
                                       agent.challenges_made, agent.challenges_won, agent.challenges_faced, agent.challenges_held}}};
             }()},
            {"asking", {agent.stuck ? 1 : 0, agent.stuck_goal_turn, agent.help_call_turn, agent.stuck_turns, agent.free_turns, agent.stuck_calls,
                        agent.free_calls, agent.unstuck_after_call, agent.unstuck_silent, agent.helped, agent.helping, agent.helped_turn, agent.help_taught_turn}}};
}

json agent_record(const Bitzkey& agent, Numbers& numbers) {
    json record = {
        {"identifier", agent.identifier}, {"dna", genome_text(agent.dna)}, {"x", agent.x}, {"y", agent.y},
        {"hunger", agent.hunger}, {"health", agent.health}, {"stamina", agent.stamina}, {"age", agent.age}, {"cooldown", agent.cooldown}, {"fruit", agent.fruit}, {"picked_by", agent.picked_by},
        {"last_action", std::string(agent.last_action)}, {"brain", numbers.brain(agent.brain)},
        {"generation", agent.generation}, {"children", agent.children}, {"mother", agent.mother}, {"father", agent.father}, {"taught_by", agent.taught_by},
        {"carried_meat", agent.carried_meat}, {"carried_fruit", agent.carried_fruit},
        {"weapon", agent.weapon}, {"armour", agent.armour}, {"weapon_uses", agent.weapon_uses}, {"armour_uses", agent.armour_uses}, {"bow", agent.bow}, {"bow_uses", agent.bow_uses}, {"archery", agent.archery}, {"desire", agent.desire}, {"wagon", agent.wagon}, {"tutored_turn", agent.tutored_turn},
        {"infant_taught", agent.infant_taught}, {"crafts", agent.crafts}, {"craft_tries", agent.craft_tries}, {"craft_source", agent.craft_source}, {"craft_chain", agent.craft_chain},
        {"cooked_meat", agent.cooked_meat}, {"cooked_fruit", agent.cooked_fruit},
        {"carried_stone", agent.carried_stone}, {"carried_bone", agent.carried_bone}, {"carried_seed", agent.carried_seed}, {"boredom", agent.boredom}, {"shelter_known", agent.shelter_known}, {"road_known", agent.road_known}, {"cooked_known", agent.cooked_known}, {"plenty", agent.plenty}, {"plenty_known", agent.plenty_known}, {"hide", agent.hide}, {"hide_armour", agent.hide_armour}, {"spare_tools", [&] { json out = json::array(); for (const auto& tool : agent.spare_tools) out.push_back(json::array({tool.kind, tool.uses})); return out; }()}, {"spare_hides", [&] { json out = json::array(); for (const auto& hide : agent.spare_hides) out.push_back(json::array({hide.kind, hide.armour})); return out; }()}, {"skinned", agent.skinned}, {"thefts", agent.thefts}, {"mark", agent.mark}, {"realm", agent.realm}, {"standout", agent.standout}, {"follows", agent.follows}, {"followers", agent.followers}, {"leader", agent.leader}, {"rank", agent.rank}, {"emperor", agent.emperor}, {"trespass", agent.trespass}, {"meat_lean", agent.meat_lean}, {"expected", agent.expects ? json(agent.expected) : json(nullptr)}, {"last_tried", agent.last_tried}, {"carried_wood", agent.carried_wood},
        {"died_turn", optional_value(agent.died_turn)},
        {"assailant", optional_value(agent.assailant)}, {"panicked", agent.panicked}, {"primal_fear", agent.primal_fear},
        {"rivalry", agent.rivalry}, {"own_rivalry", agent.own_rivalry}, {"hunts_grazers", agent.hunts_grazers},
        {"hunts_omnivores", agent.hunts_omnivores}, {"hunts_predators", agent.hunts_predators}, {"guarded", agent.guarded},
        {"alarm", optional_value(agent.alarm)},
        {"kill_alert", agent.kill_alert ? json::array({agent.kill_alert->x, agent.kill_alert->y}) : json(nullptr)},
        {"seen_success", agent.seen_success}, {"seen_failure", agent.seen_failure},
        {"weathered", agent.weathered},
        {"herd_assailant", optional_value(agent.herd_assailant)},
        {"food_memory", agent.food_memory ? json::array({agent.food_memory->x, agent.food_memory->y, agent.food_memory->turn})
                                          : json(nullptr)},
        {"danger_memory", agent.danger_memory
                              ? json::array({agent.danger_memory->x, agent.danger_memory->y, agent.danger_memory->turn})
                              : json(nullptr)},
        {"meat", agent.meat}, {"meat_fill", agent.meat_fill}, {"population", agent.population},
        {"cost_share", agent.cost_share}, {"glut", agent.glut}, {"rot", agent.rot}, {"portions", agent.portions},
        {"due_turn", optional_value(agent.due_turn)}, {"mind", mind_record(agent.mind)},
        {"last_senses", agent.has_last_senses ? numbers.senses(agent.last_senses) : json(nullptr)},
        {"help_tried", agent.help_to >= 0 ? json{agent.help_to, agent.help_deed, agent.help_kind, agent.help_turn, agent.help_goal_turn, agent.help_pending ? 1 : 0,
                                                 numbers.senses(agent.help_senses)}
                                           : json(nullptr)},
        {"help_given", agent.help_given},
        {"values", {std::vector<double>(agent.values.begin(), agent.values.end()), std::vector<double>(agent.taught.begin(), agent.taught.end()),
                    std::vector<double>(agent.liked_by_cue.begin(), agent.liked_by_cue.end()), agent.value_lessons, agent.liked}},
        {"hawking", {agent.hawk_call_turn, agent.hawk_to, agent.hawk_to >= 0 ? agent.hawk_deed : -1, agent.hawk_move_turn, agent.hawk_far,
                     agent.sold_turn, agent.bought_turn, agent.sold_taught_turn, agent.bought_taught_turn, agent.sold_gain, agent.bought_gain,
                     agent.sold_said ? 1 : 0, agent.hawked_sales, agent.hawked_buys}},
        {"hawk_senses", agent.hawk_to >= 0 ? numbers.senses(agent.hawk_senses) : json(nullptr)},
        {"wooing", {agent.woo_call_turn, agent.woo_to, agent.woo_to >= 0 ? agent.woo_deed : -1, agent.woo_move_turn, agent.woo_far,
                    agent.wooed_turn, agent.came_turn, agent.wooed_taught_turn, agent.came_taught_turn, agent.wooed_said ? 1 : 0,
                    agent.matings, agent.wooed_count, agent.came_count, agent.wooed_far_total,
                    std::vector<int>(agent.woo_calls.begin(), agent.woo_calls.end())}},
        {"wish_words", std::vector<int>(agent.wish_word.begin(), agent.wish_word.end())},
        {"wish_sure", std::vector<double>(agent.wish_sure.begin(), agent.wish_sure.end())},
        {"trust", {std::vector<int>(agent.trust_who.begin(), agent.trust_who.end()), std::vector<double>(agent.trust.begin(), agent.trust.end()),
                   std::vector<int>(agent.trust_seen.begin(), agent.trust_seen.end())}},  // see TRUST_WEIGHT
        {"acted_on", agent.acted_on},  // whom it last acted on, as its deeds are read against wishes
        {"self_records", {agent.word_kept, agent.fights_won, agent.promise_wish, agent.promise_turn, agent.promise_state,
                          agent.heard_promise_from, agent.heard_promise_turn}},  // see PROMISE_TURNS and FIGHT_DEFEAT
        {"gaze", {agent.gazer, agent.gazer_turn, agent.gazer_focus, agent.gazed_at ? 1 : 0, agent.other_focus_turn}},  // see GAZE_SENSE
        {"other_focus", std::vector<double>(agent.other_focus.begin(), agent.other_focus.end())},  // see OTHER_FOCUS_FORESIGHT
        {"self_aware", {agent.forecast_turn, agent.forecast_senses_turn, agent.last_senses_turn, agent.cache_watched ? 1 : 0,
                        agent.dug_watched_turn, agent.startle_turn, agent.reflected ? 1 : 0}},  // see SCHEMA_FORECAST, CACHE_SPOIL
        {"self_aware_values", {agent.forecast[0], agent.forecast[1], agent.forecast[2], agent.forecast[3], agent.startle_east, agent.startle_south}},
        {"initiative", {agent.surge, static_cast<double>(agent.surge_turn), static_cast<double>(agent.choice_kind), agent.progress,
                        agent.error_fast[0], agent.error_fast[1], agent.error_fast[2], agent.error_fast[3],
                        agent.error_slow[0], agent.error_slow[1], agent.error_slow[2], agent.error_slow[3], agent.gap_mean, agent.gap_spread}},  // see SURGE_THRESHOLD, PROGRESS_JOY
        {"habit", std::vector<double>(agent.habit.begin(), agent.habit.end())},  // see REWARD_ADAPTATION
        {"forecast_senses", agent.forecast_senses_turn >= 0 ? numbers.senses(agent.forecast_senses) : json(nullptr)},
        {"wished_mating", {agent.breed_wish_from, agent.breed_wish_turn, agent.wished_mating_turn, agent.wished_mating_taught_turn,
                           agent.breed_come_deed, agent.wished_came_turn, agent.wished_came_taught_turn,
                           agent.breed_wish_outputs[0], agent.breed_wish_outputs[1], agent.breed_wish_outputs[2]}},  // see WISHED_MATING_JOY
        {"breed_wish_senses", agent.wished_mating_turn > agent.wished_mating_taught_turn ? numbers.senses(agent.breed_wish_senses) : json(nullptr)},
        {"breed_come_senses", agent.breed_come_deed >= 0 ? numbers.senses(agent.breed_come_senses) : json(nullptr)},
        {"wish_heard", {agent.wish_heard_from, agent.wish_heard_turn, agent.wish_heard_wish, agent.wish_heard_word, agent.wish_met_turn,
                        agent.wish_recognised ? 1 : 0, agent.wish_heard_group}},  // and whose (see DIALECT_LEARN)
        {"wish_pair", {agent.wish_said_turn, agent.pair_turn, agent.pair_call, agent.pair_sounds[0], agent.pair_sounds[1], agent.pair_thing,
                       agent.pair_heard_turn, agent.pair_heard_call, agent.pair_heard_sounds[0], agent.pair_heard_sounds[1],
                       agent.pair_heard_thing, agent.pair_known ? 1 : 0}},  // see WISH_THING
        {"heard_orders", [&] {  // see ORDER_JOY
             std::vector<int> all;
             for (const auto& row : agent.heard_orders) all.insert(all.end(), row.begin(), row.end());
             return all;
         }()},
        {"told", agent.told_kind >= 0 ? json{agent.told_kind, agent.told_x, agent.told_y, agent.told_until} : json(nullptr)},  // see TOLD_MEMORY
        // Its own counts the probe's are made of (see Simulation::each_count): its mating calls, and how far it was told
        {"counted", [&agent] {
             json readiness = json::array();
             for (const auto& sounds : agent.calls_by_readiness) readiness.push_back(std::vector<int>(sounds.begin(), sounds.end()));
             return json{agent.wished_matings, agent.wished_comings, std::vector<int>(agent.breed_tries.begin(), agent.breed_tries.end()),
                         std::vector<int>(agent.breed_bred.begin(), agent.breed_bred.end()), std::vector<int>(agent.breed_wishes.begin(), agent.breed_wishes.end()),
                         std::move(readiness), agent.told_from, agent.told_closest, agent.told_windfall ? 1 : 0};
         }()},
        {"woo_senses", agent.woo_to >= 0 || agent.came_turn > agent.came_taught_turn ? numbers.senses(agent.woo_senses) : json(nullptr)},
        {"wooed_call", agent.wooed_said ? json{std::vector<int>(agent.wooed_senses.begin(), agent.wooed_senses.end()), std::vector<int>(agent.wooed_sounds.begin(), agent.wooed_sounds.end())} : json(nullptr)},
        {"sold_call", agent.sold_said ? json{std::vector<int>(agent.sold_senses.begin(), agent.sold_senses.end()), std::vector<int>(agent.sold_sounds.begin(), agent.sold_sounds.end())} : json(nullptr)},
        {"last_choice", agent.last_choice}, {"last_forced", agent.last_forced}, {"last_panicked", agent.last_panicked}, {"last_wellbeing", agent.last_wellbeing}, {"reward", agent.reward},
        {"last_comfort", agent.last_comfort}, {"call", agent.call}, {"sounds", agent.sounds}, {"call_turn", agent.call_turn}, {"heard_from", agent.heard_from}, {"heard_call", agent.heard_call}, {"heard_turn", agent.heard_turn}, {"heard_hunger", agent.heard_hunger}, {"heard_danger", agent.heard_danger}, {"struck_turn", agent.struck_turn}, {"last_call", agent.last_call}, {"cues", std::vector<int>(agent.cues.begin(), agent.cues.end())}, {"cry", agent.cry}, {"call_kind", agent.call_kind}, {"itch", agent.itch}, {"named", agent.named}, {"named_turn", agent.named_turn}, {"relieved", agent.relieved}, {"has_foresaw", agent.has_foresaw}, {"foresaw", agent.foresaw}, {"used_to", agent.used_to}, {"voiced_turn", agent.voiced_turn}, {"address_turn", agent.address_turn}, {"address_to", agent.address_to}, {"learn_turn", agent.learn_turn}, {"learn_from", agent.learn_from}, {"learn_correct", agent.learn_correct}, {"learn_gain", agent.learn_gain}, {"learn_call", agent.learn_call}, {"word_turn", agent.word_turn}, {"word_call", agent.word_call}, {"word_sounds", agent.word_sounds}, {"word_point", agent.word_point}, {"word_tries", agent.word_tries}, {"learn_thing", agent.learn_thing}, {"learn_sounds", agent.learn_sounds}, {"lexicon_spoke_turn", agent.lexicon_spoke_turn}, {"lexicon", lexicon_record(agent.lexicon)}, {"names", lexicon_record(agent.names)}, {"deeds", lexicon_record(agent.deeds)}, {"concepts", lexicon_record(agent.concepts)}, {"message", [&] {  // see MESSAGE_UNITS
            json units = json::array(), held = json::array();
            for (int place = 0; place < MAX_UNITS; ++place) {
                const MessageUnit& unit = agent.units[static_cast<std::size_t>(place)];
                const MessageUnit& kept = agent.held_units[static_cast<std::size_t>(place)];
                units.push_back({unit.unit, unit.call, unit.sounds[0], unit.sounds[1]});
                held.push_back({kept.unit, kept.call, kept.sounds[0], kept.sounds[1]});
            }
            return json{units, held, agent.unit_count, agent.units_turn, agent.units_stopped ? 1 : 0, agent.held_unit_count, agent.held_units_stopped ? 1 : 0, agent.heard_unit_count};
        }()}, {"influence", {agent.influence_given, static_cast<double>(agent.influence_turn), static_cast<double>(agent.influence_kind), static_cast<double>(agent.influence_sound), agent.influence_life, static_cast<double>(agent.influence_moved)}}, {"order_heard", {agent.order_agreed, static_cast<double>(agent.order_turn), static_cast<double>(agent.order_from)}}, {"talk", {agent.concept_spoke_turn, agent.concept_heard_turn, agent.replied_to, agent.replied_turn, agent.talk_calls, agent.idle_calls, agent.said_things, agent.said_deeds, agent.said_names, agent.said_concepts, agent.heard_concepts, agent.exchanges}}, {"second_word", {agent.call2, agent.sounds2[0], agent.sounds2[1], agent.last_call2, agent.last_sounds2[0], agent.last_sounds2[1], agent.meant_for_me ? 1 : 0, agent.meant_for_other ? 1 : 0, agent.judged_for_me ? 1 : 0}}, {"deed_heed", {agent.deed_spoke_turn, agent.meant_by_deed ? 1 : 0, agent.judged_by_deed ? 1 : 0, agent.echo_turn, agent.prior_choice}}, {"own_name", {agent.own_call, agent.own_sounds[0], agent.own_sounds[1]}}, {"name_heed", {agent.name_spoke_turn, agent.called_turn, agent.called_one, agent.called_close, agent.called_me_turn, agent.name_judged_turn, agent.name_heeded ? 1 : 0, agent.name_reward}}, {"word_one", agent.word_one}, {"chatter", {agent.chatter, static_cast<double>(agent.repeat_from), static_cast<double>(agent.repeat_call), static_cast<double>(agent.repeat_sounds[0]), static_cast<double>(agent.repeat_sounds[1]), static_cast<double>(agent.word_from), static_cast<double>(agent.answered_turn), static_cast<double>(agent.answered_count)}}, {"learn_one", agent.learn_one}, {"word_worth", {agent.nearer_comfort, agent.farther_comfort}}, {"word_heed", {agent.close_turn, agent.meant_turn, agent.meant_thing, agent.meant_close, agent.meant_deed, agent.judged_turn, agent.heeded ? 1 : 0, agent.acted_good ? 1 : 0, agent.acted_same ? 1 : 0, agent.word_reward, agent.judged_thing, agent.judged_deed, agent.unknown_turn, agent.unknown_deed, agent.unknown_judged_turn, agent.unknown_same ? 1 : 0, agent.meant_liked ? 1 : 0, agent.judged_liked ? 1 : 0}}, {"was_close", agent.was_close}, {"moved", agent.moved}, {"goal", goal_record(agent)}, {"harm_taught_turn", agent.harm_taught_turn}, {"quiet_wish", agent.quiet_wish}, {"surprised", agent.surprised}, {"outside_surprise", agent.outside_surprise}, {"told_by", agent.told_by}, {"told_turn", agent.told_turn}, {"told_surprise", agent.told_surprise}, {"call_urgency", agent.call_urgency}, {"echo_of", agent.echo_of},
        {"held", std::vector<double>(agent.held.begin(), agent.held.end())}, {"last_wrote", agent.last_wrote},
    };
    json past = json::array();
    for (const Senses& senses : agent.past) past.push_back(numbers.senses(senses));
    record["past"] = std::move(past);
    record["last_sounds"] = agent.last_sounds;
    if (!agent.habits.empty()) {  // its last calls (Call habit): what it sensed, a byte a sense in base64, and the call
        json habits = json::array();
        for (const Bitzkey::CallHabit& habit : agent.habits) {
            habits.push_back({to_base64(habit.senses.data(), habit.senses.size()), habit.said[0], habit.said[1], habit.said[2]});
        }
        record["habits"] = std::move(habits);
        record["habit_pull"] = agent.habit_pull;
    }
    record["chosen"] = {agent.chosen_value, agent.chosen_turn, agent.call_heeded};
    if (agent.call_pleasure != 0) record["call_pleasure"] = agent.call_pleasure;
    if (agent.call_whole != 0 || agent.call_part != 0) record["call_values"] = {agent.call_whole, agent.call_part};
    if (agent.call_held) {  // its call's lesson, held till its listeners' turn is judged: by the outputs' names
        json outputs = json::array();
        for (const int output : agent.call_outputs) outputs.push_back(output >= 0 ? json(std::string(OUTPUTS[static_cast<std::size_t>(output)])) : json(nullptr));
        json outputs2 = json::array();
        for (const int output : agent.call2_outputs) outputs2.push_back(output >= 0 ? json(std::string(OUTPUTS[static_cast<std::size_t>(output)])) : json(nullptr));
        record["held_call"] = {{"senses", numbers.senses(agent.call_senses)}, {"outputs", outputs}, {"outputs2", outputs2}, {"target", agent.held_call_target}};
        if (agent.held_intent >= 0) record["held_call"]["intent"] = agent.held_intent;
        if (agent.held_point >= 0) record["held_call"]["point"] = agent.held_point;
        if (agent.held_learn != 0.0) record["held_call"]["learn"] = agent.held_learn;
    }
    if (agent.intent >= 0) record["intent"] = agent.intent;
    if (agent.point >= 0 || agent.prior_point >= 0) record["point"] = {agent.point, agent.point_turn, agent.prior_point, agent.prior_point_turn, agent.point_one, agent.prior_point_one};
    if (agent.pointed_turn >= 0) record["pointed"] = {agent.pointed_by, agent.pointed_thing, agent.pointed_turn, agent.pointed_off};
    if (agent.attend_turn >= 0 || agent.attend_choice >= 0) record["attend"] = {agent.attending, agent.attend_turn, agent.attend_choice};
    if (agent.volume != Shout || agent.volume_choice >= 0 || agent.wish_voice != 0)  // see VOLUME, and how it voiced its call
        record["volume"] = {agent.volume, agent.volume_choice, agent.wish_voice};
    if (agent.expects)  // what it foresaw of another option pictured, and of none, for the probe (see SelfTally)
        record["self_expected"] = {agent.expects_other ? json(agent.expected_other) : json(nullptr), agent.expected_plain};
    // The self-model (see SELF_FORESIGHT): its agency, surprise felt and foreseen, its guesses of itself and another, its
    // focus and its schema of it.
    if (agent.focus_turn >= 0 || agent.schema_turn >= 0 || agent.own_guess >= 0 || agent.other_target >= 0 || agent.agency != 0 ||
        agent.surprised_u != 0 || agent.unsure != 0) {
        record["self"] = {agent.agency, agent.surprised_u, agent.unsure, agent.own_guess, agent.other_target, agent.other_guess,
                          agent.focus, agent.focus_turn, agent.prior_focus, agent.schema_turn,
                          agent.schema[0], agent.schema[1], agent.schema[2], agent.schema[3], agent.focus_held,
                          agent.focus_tired[0], agent.focus_tired[1], agent.focus_tired[2], agent.focus_tired[3],
                          agent.focus_valued[0], agent.focus_valued[1], agent.focus_valued[2], agent.focus_valued[3],
                          agent.gauge_kind, agent.gauge_held, agent.gauge_turn, agent.gauge_prev_kind, agent.gauge_prev_held, agent.gauge_prev_turn};
    }
    if (agent.hold_turn >= 0 || agent.captured_turn >= 0 || agent.resisted_turn >= 0 ||
        std::any_of(agent.focus_pull.begin(), agent.focus_pull.end(), [](double pull) { return pull != 0; })) {  // see CAPTURE_RATE
        record["capture"] = {agent.focus_pull[0], agent.focus_pull[1], agent.focus_pull[2], agent.focus_pull[3],
                             agent.hold_choice, agent.hold_turn, agent.captured_turn, agent.resisted_turn};
    }
    json places = json::array();  // each [column, row, last, then for each season: seen, food, danger, comfort]
    for (const MapPlace& place : agent.places) {
        json entry = {place.column, place.row, place.last};
        for (std::size_t quarter = 0; quarter < 4; ++quarter) {
            entry.push_back(place.seen[quarter]);
            entry.push_back(place.food[quarter]);
            entry.push_back(place.danger[quarter]);
            entry.push_back(place.comfort[quarter]);
        }
        places.push_back(std::move(entry));
    }
    record["places"] = std::move(places);
    json known = json::array();  // each [identifier, regard, last]
    for (const Acquaintance& one : agent.known) known.push_back({one.identifier, one.regard, one.last, one.danger, one.skill, one.garb, one.liar});
    record["known"] = std::move(known);
    json factions = json::array();  // each [body word, regard, last]
    for (const Faction& one : agent.factions) factions.push_back({one.ring, one.regard, one.last, one.danger, one.skill});
    record["factions"] = std::move(factions);
    json trail = json::array();
    for (const auto& [x, y] : agent.trail) trail.push_back({x, y});
    record["trail"] = std::move(trail);
    json memories = json::array();
    for (const Bitzkey::Memory& memory : agent.memories) {
        memories.push_back({numbers.senses(memory.senses), memory.choice, memory.target, memory.weight});
    }
    record["memories"] = std::move(memories);
    json diary = json::array();  // each [senses, choice, target, weight, vividness, turn]
    for (const Bitzkey::Entry& entry : agent.diary) {
        const Bitzkey::Memory& memory = entry.memory;
        diary.push_back({numbers.senses(memory.senses), memory.choice, memory.target, memory.weight, entry.vividness, entry.turn});
    }
    record["diary"] = std::move(diary);
    json womb = json::array();
    for (const Bitzkey::Young& young : agent.womb) {
        womb.push_back({genome_text(young.dna), mind_record(young.mind), numbers.brain(young.brain), young.energy, young.generation,
                        young.father});
    }
    record["womb"] = std::move(womb);
    json odds = json::object();
    for (int action = 0; action < ACTION_COUNT; ++action) {
        if (agent.odds_offered & (1U << action)) odds[std::string(ACTIONS[action])] = agent.odds[action];
    }
    record["odds"] = std::move(odds);
    return record;
}

int action_index(const std::string& name) {  // -1 for one no longer an action
    for (int action = 0; action < ACTION_COUNT; ++action) {
        if (ACTIONS[action] == name) return action;
    }
    return -1;
}

std::unique_ptr<Bitzkey> agent_from(const json& record, const Reader& numbers) {
    auto agent = std::make_unique<Bitzkey>(record.at("identifier").get<int>(), genome_from(record.at("dna")),
                                           record.at("x").get<int>(), record.at("y").get<int>());
    agent->hunger = record.at("hunger").get<double>();
    agent->stamina = record.value("stamina", FULL_STAMINA);  // fresh, in a world saved before stamina
    agent->health = record.at("health").get<double>();
    agent->age = record.at("age").get<int>();
    agent->cooldown = record.at("cooldown").get<int>();
    agent->fruit = record.value("fruit", -1);  // full, in an older world
    agent->picked_by = record.value("picked_by", -1);
    agent->last_action = interned(record.at("last_action").get<std::string>());
    agent->brain = numbers.brain(record.at("brain"), agent->dna);
    agent->generation = record.at("generation").get<int>();
    agent->children = record.at("children").get<int>();
    agent->mother = record.value("mother", -1);  // unknown in a world saved before parents were kept
    agent->father = record.value("father", -1);
    agent->infant_taught = record.value("infant_taught", false);
    agent->taught_by = record.value("taught_by", -1);  // none in a world saved before teaching
    agent->weapon = record.value("weapon", 0);
    agent->armour = record.value("armour", 0);
    agent->weapon_uses = record.value("weapon_uses", 0);
    agent->armour_uses = record.value("armour_uses", 0);
    agent->crafts = record.value("crafts", 0);
    const auto per_craft = [&](const char* key, std::array<int, CRAFT_COUNT>& into) {  // as many as were saved: five before the bow
        if (!record.contains(key)) return;
        const auto saved = record.at(key).get<std::vector<int>>();
        for (std::size_t craft = 0; craft < into.size() && craft < saved.size(); ++craft) into[craft] = saved[craft];
    };
    per_craft("craft_tries", agent->craft_tries);
    per_craft("craft_source", agent->craft_source);
    per_craft("craft_chain", agent->craft_chain);
    agent->bow_uses = record.value("bow_uses", 0);
    agent->bow = record.value("bow", agent->bow_uses > 0);  // before empty bows were kept, a bow was its shots
    agent->archery = record.value("archery", 0.0);
    agent->wagon = record.value("wagon", -1);
    agent->emperor = record.value("emperor", false);
    agent->rank = record.value("rank", 0);  // a chief, or none, till the next count, in a world saved before ranks
    if (record.contains("desire")) agent->desire = record["desire"].get<std::array<double, 3>>();  // none, in a world saved before desire
    agent->tutored_turn = record.value("tutored_turn", -1);
    agent->cooked_meat = std::max(0, record.value("cooked_meat", 0));  // none below nothing, as an old bug left some
    agent->cooked_fruit = std::max(0, record.value("cooked_fruit", 0));
    agent->carried_stone = std::max(0, record.value("carried_stone", 0));  // none below nothing: before 3.203 a friend's
    agent->carried_bone = std::max(0, record.value("carried_bone", 0));    // craft could spend what one had already chosen
    agent->carried_wood = std::max(0, record.value("carried_wood", 0));    // to drop, build with or feed a fire with
    agent->carried_seed = record.value("carried_seed", 0);
    agent->boredom = record.value("boredom", 0.0);  // none in an older world
    agent->shelter_known = record.value("shelter_known", 0.0);
    agent->road_known = record.value("road_known", 0.0);  // none in an older world
    agent->cooked_known = record.value("cooked_known", 0.0);
    agent->plenty = record.value("plenty", 0.0);
    agent->plenty_known = record.value("plenty_known", -1.0);
    agent->hide = record.value("hide", 0);
    agent->hide_armour = record.value("hide_armour", 0.0);
    for (const json& tool : record.value("spare_tools", json::array())) agent->spare_tools.push_back({tool.at(0).get<int>(), tool.at(1).get<int>()});
    for (const json& hide : record.value("spare_hides", json::array())) agent->spare_hides.push_back({hide.at(0).get<int>(), hide.at(1).get<double>()});
    agent->skinned = record.value("skinned", false);
    agent->thefts = record.value("thefts", 0);
    agent->mark = record.value("mark", 0);  // none, in an older world
    agent->standout = record.value("standout", -1);  // nor these
    agent->follows = record.value("follows", -1);
    agent->followers = record.value("followers", 0);
    agent->leader = record.value("leader", false);
    agent->realm = record.value("realm", -1);
    agent->trespass = record.value("trespass", 0);
    agent->meat_lean = record.value("meat_lean", 0.0);
    if (const auto expected = record.find("expected"); expected != record.end() && !expected->is_null()) {  // nor this
        agent->expects = true;
        agent->expected = expected->get<Foresight>();
    }
    if (record.contains("last_tried") && record.at("last_tried").size() == agent->last_tried.size()) agent->last_tried = record.at("last_tried").get<std::array<int, ACTION_COUNT>>();
    agent->carried_meat = std::max(0, record.value("carried_meat", 0));  // nothing in a world saved before carrying; none below nothing
    agent->carried_fruit = std::max(0, record.value("carried_fruit", 0));
    agent->died_turn = optional_int(record.at("died_turn"));
    agent->assailant = optional_int(record.at("assailant"));
    agent->panicked = record.at("panicked").get<bool>();
    agent->primal_fear = record.at("primal_fear").get<bool>();
    agent->rivalry = record.at("rivalry").get<double>();
    agent->own_rivalry = record.at("own_rivalry").get<double>();
    agent->hunts_grazers = record.at("hunts_grazers").get<bool>();
    agent->hunts_omnivores = record.at("hunts_omnivores").get<bool>();
    agent->hunts_predators = record.at("hunts_predators").get<bool>();
    agent->guarded = record.at("guarded").get<bool>();
    agent->alarm = optional_int(record.at("alarm"));
    if (const json& alert = record.at("kill_alert"); !alert.is_null()) agent->kill_alert = Cell{alert.at(0).get<int>(), alert.at(1).get<int>()};
    agent->seen_success = record.at("seen_success").get<double>();
    agent->seen_failure = record.at("seen_failure").get<double>();
    agent->weathered = record.value("weathered", 0.0);  // worlds saved before the weather's grace
    agent->herd_assailant = optional_int(record.at("herd_assailant"));
    for (const auto& [name, place] : {std::pair{"food_memory", &agent->food_memory}, std::pair{"danger_memory", &agent->danger_memory}}) {
        if (const json& value = record.at(name); !value.is_null()) *place = Place{value.at(0).get<int>(), value.at(1).get<int>(), value.at(2).get<int>()};
    }
    agent->meat = record.at("meat").get<double>();
    agent->meat_fill = record.at("meat_fill").get<double>();
    agent->population = record.at("population").get<int>();
    agent->cost_share = record.at("cost_share").get<double>();
    agent->glut = record.at("glut").get<double>();
    agent->rot = record.at("rot").get<double>();
    agent->portions = record.at("portions").get<int>();
    for (const json& cell : record.at("trail")) agent->trail.emplace_back(cell.at(0).get<int>(), cell.at(1).get<int>());
    for (const json& memory : record.at("memories")) {  // one of an action no longer had is forgotten
        const int choice = numbers.action(memory.at(1).get<int>());
        if (choice >= 0) agent->memories.push_back({numbers.senses(memory.at(0)), choice, memory.at(2).get<double>(), memory.at(3).get<double>()});
    }
    if (record.contains("diary")) {  // none, in a world saved before the diary
        for (const json& entry : record.at("diary")) {
            const int choice = numbers.action(entry.at(1).get<int>());
            if (choice >= 0) {
                agent->diary.push_back({{numbers.senses(entry.at(0)), choice, entry.at(2).get<double>(), entry.at(3).get<double>()},
                                        entry.at(4).get<double>(), entry.at(5).get<int>()});
            }
        }
    }
    for (const json& young : record.at("womb")) {
        const Dna dna = genome_from(young.at(0));
        agent->womb.push_back({dna, mind_from(young.at(1)), numbers.brain(young.at(2), dna), young.at(3).get<double>(),
                               young.at(4).get<int>(), young.size() > 5 ? young.at(5).get<int>() : -1});
    }
    agent->due_turn = optional_int(record.at("due_turn"));
    agent->mind = mind_from(record.at("mind"));
    if (const json& senses = record.at("last_senses"); !senses.is_null()) {
        agent->has_last_senses = true;
        agent->last_senses = numbers.senses(senses);
    }
    agent->last_choice = numbers.action(record.at("last_choice").get<int>());
    if (agent->last_choice < 0) {  // an action no longer had: nothing to learn from it
        agent->last_choice = Rest;
        agent->has_last_senses = false;
    }
    agent->call = record.value("call", 0);  // silent, in a world saved before calls
    if (record.contains("sounds")) agent->sounds = record["sounds"].get<std::array<int, MAX_SOUNDS - 1>>();  // one sound, before calls ran on
    agent->call_turn = record.value("call_turn", -1);
    agent->heard_from = record.value("heard_from", -1);  // none, in a world saved before calls paid
    agent->heard_call = record.value("heard_call", -1);
    agent->heard_turn = record.value("heard_turn", -1);
    agent->heard_hunger = record.value("heard_hunger", 0.0);
    agent->heard_danger = record.value("heard_danger", false);
    agent->struck_turn = record.value("struck_turn", -1);
    agent->voiced_turn = record.value("voiced_turn", -1);
    agent->address_turn = record.value("address_turn", NEVER_ADDRESSED);
    agent->address_to = record.value("address_to", -1);
    agent->learn_turn = record.value("learn_turn", -1);
    agent->learn_from = record.value("learn_from", -1);
    agent->learn_correct = record.value("learn_correct", false);
    agent->learn_gain = record.value("learn_gain", 0.0);
    agent->learn_call = record.value("learn_call", -1);
    agent->word_turn = record.value("word_turn", -1);
    agent->word_call = record.value("word_call", -1);
    if (record.contains("word_sounds")) agent->word_sounds = record.at("word_sounds").get<std::array<int, MAX_SOUNDS - 1>>();
    agent->word_point = record.value("word_point", -1);
    agent->word_tries = record.value("word_tries", 0);
    agent->learn_thing = record.value("learn_thing", -1);
    if (record.contains("learn_sounds")) agent->learn_sounds = record.at("learn_sounds").get<std::array<int, MAX_SOUNDS - 1>>();
    agent->lexicon_spoke_turn = record.value("lexicon_spoke_turn", -1);
    if (record.contains("word_worth")) {  // see LEXICON_ACT
        agent->nearer_comfort = record.at("word_worth").at(0).get<std::array<double, OUTSIDE_SEEN>>();
        agent->farther_comfort = record.at("word_worth").at(1).get<std::array<double, OUTSIDE_SEEN>>();
    }
    if (record.contains("was_close")) agent->was_close = record.at("was_close").get<std::array<double, OUTSIDE_SEEN>>();
    if (record.contains("moved")) agent->moved = record.at("moved").get<std::array<int, OUTSIDE_SEEN>>();
    if (record.contains("word_heed")) {
        const json& h = record.at("word_heed");
        agent->close_turn = h.at(0).get<int>();
        agent->meant_turn = h.at(1).get<int>();
        agent->meant_thing = h.at(2).get<int>();
        agent->meant_close = h.at(3).get<double>();
        agent->meant_deed = h.at(4).get<int>();
        agent->judged_turn = h.at(5).get<int>();
        agent->heeded = h.at(6).get<int>() != 0;
        agent->acted_good = h.at(7).get<int>() != 0;
        agent->acted_same = h.at(8).get<int>() != 0;
        agent->word_reward = h.at(9).get<double>();
        if (h.size() > 11) {
            agent->judged_thing = h.at(10).get<int>();
            agent->judged_deed = h.at(11).get<int>();
        }
        if (h.size() > 15) {
            agent->unknown_turn = h.at(12).get<int>();
            agent->unknown_deed = h.at(13).get<int>();
            agent->unknown_judged_turn = h.at(14).get<int>();
            agent->unknown_same = h.at(15).get<int>() != 0;
        }
        if (h.size() > 17) {
            agent->meant_liked = h.at(16).get<int>() != 0;
            agent->judged_liked = h.at(17).get<int>() != 0;
        }
    }
    if (record.contains("names")) {  // see NAMES_SIZE: as the lexicon, each thing the one named
        for (const json& w : record.at("names")) {
            agent->names.push_back(LexiconWord{w.at(0).get<int>(), {w.at(1).get<int>(), w.at(2).get<int>()}, w.at(3).get<int>(), w.at(4).get<double>(), w.at(5).get<int>(), w.size() > 6 ? w.at(6).get<int>() : -1});
        }
    }
    if (record.contains("deeds")) {  // see DEEDS_SIZE: as the lexicon, each thing an action
        for (const json& w : record.at("deeds")) {
            agent->deeds.push_back(LexiconWord{w.at(0).get<int>(), {w.at(1).get<int>(), w.at(2).get<int>()}, w.at(3).get<int>(), w.at(4).get<double>(), w.at(5).get<int>(), w.size() > 6 ? w.at(6).get<int>() : -1});
        }
    }
    if (record.contains("concepts")) {  // see CONCEPTS_SIZE: as the lexicon, each thing an aim or PROJECT_AIMS + a value
        for (const json& w : record.at("concepts")) {
            agent->concepts.push_back(LexiconWord{w.at(0).get<int>(), {w.at(1).get<int>(), w.at(2).get<int>()}, w.at(3).get<int>(), w.at(4).get<double>(), w.at(5).get<int>(), w.size() > 6 ? w.at(6).get<int>() : -1});
        }
    }
    if (record.contains("message")) {  // see MESSAGE_UNITS
        const json& m = record.at("message");
        for (int place = 0; place < MAX_UNITS; ++place) {
            const json& unit = m.at(0).at(static_cast<std::size_t>(place));
            const json& kept = m.at(1).at(static_cast<std::size_t>(place));
            agent->units[static_cast<std::size_t>(place)] = MessageUnit{unit.at(0).get<int>(), unit.at(1).get<int>(), {unit.at(2).get<int>(), unit.at(3).get<int>()}};
            agent->held_units[static_cast<std::size_t>(place)] = MessageUnit{kept.at(0).get<int>(), kept.at(1).get<int>(), {kept.at(2).get<int>(), kept.at(3).get<int>()}};
        }
        agent->unit_count = m.at(2).get<int>();
        agent->units_turn = m.at(3).get<int>();
        agent->units_stopped = m.at(4).get<int>() != 0;
        agent->held_unit_count = m.at(5).get<int>();
        agent->held_units_stopped = m.at(6).get<int>() != 0;
        agent->heard_unit_count = m.at(7).get<int>();
    }
    if (record.contains("influence")) {  // see INFLUENCE_JOY
        const json& f = record.at("influence");
        agent->influence_given = f.at(0).get<double>();
        agent->influence_turn = static_cast<int>(f.at(1).get<double>());
        agent->influence_kind = static_cast<int>(f.at(2).get<double>());
        agent->influence_sound = static_cast<int>(f.at(3).get<double>());
        agent->influence_life = f.at(4).get<double>();
        agent->influence_moved = static_cast<int>(f.at(5).get<double>());
    }
    if (record.contains("order_heard")) {  // its word pairs as last judged, owed to the caller the turn after (see ORDER_JOY; saved since 3.298.0)
        const json& o = record.at("order_heard");
        agent->order_agreed = o.at(0).get<double>();
        agent->order_turn = static_cast<int>(o.at(1).get<double>());
        agent->order_from = static_cast<int>(o.at(2).get<double>());
    }
    if (record.contains("talk")) {  // see CONVERSE_JOY
        const json& t = record.at("talk");
        agent->concept_spoke_turn = t.at(0).get<int>();
        agent->concept_heard_turn = t.at(1).get<int>();
        agent->replied_to = t.at(2).get<int>();
        agent->replied_turn = t.at(3).get<int>();
        agent->talk_calls = t.at(4).get<int>();
        agent->idle_calls = t.at(5).get<int>();
        agent->said_things = t.at(6).get<int>();
        agent->said_deeds = t.at(7).get<int>();
        agent->said_names = t.at(8).get<int>();
        agent->said_concepts = t.at(9).get<int>();
        agent->heard_concepts = t.at(10).get<int>();
        agent->exchanges = t.at(11).get<int>();
    }
    if (record.contains("second_word")) {  // see CALL_WORDS
        const json& w = record.at("second_word");
        agent->call2 = w.at(0).get<int>();
        agent->sounds2 = {w.at(1).get<int>(), w.at(2).get<int>()};
        agent->last_call2 = w.at(3).get<int>();
        agent->last_sounds2 = {w.at(4).get<int>(), w.at(5).get<int>()};
        agent->meant_for_me = w.at(6).get<int>() != 0;
        agent->meant_for_other = w.at(7).get<int>() != 0;
        agent->judged_for_me = w.at(8).get<int>() != 0;
    }
    if (record.contains("deed_heed")) {
        const json& d = record.at("deed_heed");
        agent->deed_spoke_turn = d.at(0).get<int>();
        agent->meant_by_deed = d.at(1).get<int>() != 0;
        agent->judged_by_deed = d.at(2).get<int>() != 0;
        agent->echo_turn = d.at(3).get<int>();
        if (d.size() > 4) agent->prior_choice = std::max(0, numbers.action(d.at(4).get<int>()));
    }
    if (record.contains("chatter")) {  // see HOARSE and ANNOYANCE
        const json& c = record.at("chatter");
        agent->chatter = c.at(0).get<double>();
        agent->repeat_from = static_cast<int>(c.at(1).get<double>());
        agent->repeat_call = static_cast<int>(c.at(2).get<double>());
        agent->repeat_sounds = {static_cast<int>(c.at(3).get<double>()), static_cast<int>(c.at(4).get<double>())};
        if (c.size() > 7) {
            agent->word_from = static_cast<int>(c.at(5).get<double>());
            agent->answered_turn = static_cast<int>(c.at(6).get<double>());
            agent->answered_count = static_cast<int>(c.at(7).get<double>());
        }
    }
    if (record.contains("own_name")) {
        const json& own = record.at("own_name");
        agent->own_call = own.at(0).get<int>();
        agent->own_sounds = {own.at(1).get<int>(), own.at(2).get<int>()};
    }
    if (record.contains("name_heed")) {
        const json& n = record.at("name_heed");
        agent->name_spoke_turn = n.at(0).get<int>();
        agent->called_turn = n.at(1).get<int>();
        agent->called_one = n.at(2).get<int>();
        agent->called_close = n.at(3).get<double>();
        agent->called_me_turn = n.at(4).get<int>();
        agent->name_judged_turn = n.at(5).get<int>();
        agent->name_heeded = n.at(6).get<int>() != 0;
        agent->name_reward = n.at(7).get<double>();
    }
    if (record.contains("help_tried") && !record.at("help_tried").is_null()) {  // help tried, to be judged (see HELPED_JOY)
        const json& h = record.at("help_tried");
        agent->help_to = h.at(0).get<int>();
        agent->help_deed = numbers.action(h.at(1).get<int>());
        agent->help_kind = h.at(2).get<int>();
        agent->help_turn = h.at(3).get<int>();
        agent->help_goal_turn = h.at(4).get<int>();
        agent->help_pending = h.at(5).get<int>() != 0;
        agent->help_senses = numbers.senses(h.at(6));
        if (agent->help_deed < 0 || agent->help_kind < 0 || agent->help_kind >= HELP_KINDS) agent->help_to = -1;
    }
    if (record.contains("help_given")) agent->help_given = record.at("help_given").get<std::array<int, HELP_KINDS>>();
    if (record.contains("values")) {  // see VALUE_KINDS
        const json& v = record.at("values");
        const auto inborn = v.at(0).get<std::vector<double>>(), taught = v.at(1).get<std::vector<double>>(), liked = v.at(2).get<std::vector<double>>();
        for (std::size_t kind = 0; kind < agent->values.size() && kind < inborn.size(); ++kind) agent->values[kind] = std::clamp(inborn[kind], 0.0, VALUE_MAX);
        for (std::size_t kind = 0; kind < agent->taught.size() && kind < taught.size(); ++kind) agent->taught[kind] = std::clamp(taught[kind], -1.0, VALUE_MAX);
        for (std::size_t cue = 0; cue < agent->liked_by_cue.size() && cue < liked.size(); ++cue) agent->liked_by_cue[cue] = liked[cue];
        agent->value_lessons = v.at(3).get<int>();
        agent->liked = v.at(4).get<double>();
    }
    if (record.contains("hawking")) {  // see HAWK_JOY
        const json& h = record.at("hawking");
        agent->hawk_call_turn = h.at(0).get<int>();
        agent->hawk_to = h.at(1).get<int>();
        agent->hawk_deed = h.at(2).get<int>() >= 0 ? numbers.action(h.at(2).get<int>()) : -1;
        agent->hawk_move_turn = h.at(3).get<int>();
        agent->hawk_far = h.at(4).get<int>();
        agent->sold_turn = h.at(5).get<int>();
        agent->bought_turn = h.at(6).get<int>();
        agent->sold_taught_turn = h.at(7).get<int>();
        agent->bought_taught_turn = h.at(8).get<int>();
        agent->sold_gain = h.at(9).get<double>();
        agent->bought_gain = h.at(10).get<double>();
        agent->sold_said = h.at(11).get<int>() != 0;
        agent->hawked_sales = h.at(12).get<int>();
        agent->hawked_buys = h.at(13).get<int>();
        if (record.contains("hawk_senses") && !record.at("hawk_senses").is_null()) agent->hawk_senses = numbers.senses(record.at("hawk_senses"));
        if (agent->hawk_to >= 0 && agent->hawk_deed < 0) agent->hawk_to = -1;
        if (agent->sold_said && record.contains("sold_call") && !record.at("sold_call").is_null()) {
            const json& c = record.at("sold_call");
            const auto senses = c.at(0).get<std::vector<int>>();
            const auto sounds = c.at(1).get<std::vector<int>>();
            for (std::size_t i = 0; i < agent->sold_senses.size() && i < senses.size(); ++i) agent->sold_senses[i] = static_cast<std::int8_t>(senses[i]);
            for (std::size_t i = 0; i < agent->sold_sounds.size() && i < sounds.size(); ++i) agent->sold_sounds[i] = static_cast<std::int8_t>(sounds[i]);
        } else {
            agent->sold_said = false;
        }
    }
    if (record.contains("wooing")) {  // see WOO_JOY
        const json& w = record.at("wooing");
        agent->woo_call_turn = w.at(0).get<int>();
        agent->woo_to = w.at(1).get<int>();
        agent->woo_deed = w.at(2).get<int>() >= 0 ? numbers.action(w.at(2).get<int>()) : -1;
        agent->woo_move_turn = w.at(3).get<int>();
        agent->woo_far = w.at(4).get<int>();
        agent->wooed_turn = w.at(5).get<int>();
        agent->came_turn = w.at(6).get<int>();
        agent->wooed_taught_turn = w.at(7).get<int>();
        agent->came_taught_turn = w.at(8).get<int>();
        agent->wooed_said = w.at(9).get<int>() != 0;
        agent->matings = w.at(10).get<int>();
        agent->wooed_count = w.at(11).get<int>();
        agent->came_count = w.at(12).get<int>();
        agent->wooed_far_total = w.at(13).get<int>();
        const auto calls = w.at(14).get<std::vector<int>>();
        for (std::size_t i = 0; i < agent->woo_calls.size() && i < calls.size(); ++i) agent->woo_calls[i] = calls[i];
        if (record.contains("wish_words") && record.contains("wish_sure")) {  // see WISH_WORDS
            const auto words = record.at("wish_words").get<std::vector<int>>();
            const auto sure = record.at("wish_sure").get<std::vector<double>>();
            for (std::size_t i = 0; i < agent->wish_word.size() && i < words.size() && i < sure.size(); ++i) {
                agent->wish_word[i] = words[i];
                agent->wish_sure[i] = sure[i];
            }
        }
        if (record.contains("trust")) {  // see TRUST_WEIGHT
            const auto& t = record.at("trust");
            const auto who = t.at(0).get<std::vector<int>>();
            const auto trust = t.at(1).get<std::vector<double>>();
            const auto seen = t.at(2).get<std::vector<int>>();
            for (std::size_t i = 0; i < agent->trust_who.size() && i < who.size() && i < trust.size() && i < seen.size(); ++i) {
                agent->trust_who[i] = who[i];
                agent->trust[i] = trust[i];
                agent->trust_seen[i] = seen[i];
            }
        }
        agent->acted_on = record.value("acted_on", -1);
        if (record.contains("self_records")) {  // see PROMISE_TURNS and FIGHT_DEFEAT; a half for a world saved before
            agent->word_kept = record.at("self_records").at(0).get<double>();
            agent->fights_won = record.at("self_records").at(1).get<double>();
            agent->promise_wish = record.at("self_records").at(2).get<int>();
            agent->promise_turn = record.at("self_records").at(3).get<int>();
            agent->promise_state = record.at("self_records").at(4).get<int>();
            agent->heard_promise_from = record.at("self_records").at(5).get<int>();
            agent->heard_promise_turn = record.at("self_records").at(6).get<int>();
        }
        if (record.contains("gaze")) {  // see GAZE_SENSE; none for a world saved before
            const auto g = record.at("gaze").get<std::vector<int>>();
            if (g.size() >= 5) agent->gazer = g[0], agent->gazer_turn = g[1], agent->gazer_focus = g[2], agent->gazed_at = g[3] != 0, agent->other_focus_turn = g[4];
        }
        if (record.contains("self_aware")) {  // see SCHEMA_FORECAST, CACHE_SPOIL; none in a world saved before
            const auto a = record.at("self_aware").get<std::vector<int>>();
            const auto v = record.at("self_aware_values").get<std::vector<double>>();
            if (a.size() >= 7 && v.size() >= 6) {
                agent->forecast_turn = a[0], agent->forecast_senses_turn = a[1], agent->last_senses_turn = a[2], agent->cache_watched = a[3] != 0;
                agent->dug_watched_turn = a[4], agent->startle_turn = a[5], agent->reflected = a[6] != 0;
                for (std::size_t kind = 0; kind < 4; ++kind) agent->forecast[kind] = v[kind];
                agent->startle_east = v[4], agent->startle_south = v[5];
            }
            if (const json& senses = record.value("forecast_senses", json(nullptr)); !senses.is_null()) agent->forecast_senses = numbers.senses(senses);
        }
        if (record.contains("initiative")) {  // see SURGE_THRESHOLD, PROGRESS_JOY, REWARD_ADAPTATION; none in a world saved before
            const auto v = record.at("initiative").get<std::vector<double>>();
            if (v.size() >= 12) {
                agent->surge = v[0], agent->surge_turn = static_cast<int>(v[1]), agent->choice_kind = static_cast<int>(v[2]), agent->progress = v[3];
                for (std::size_t thing = 0; thing < 4; ++thing) agent->error_fast[thing] = v[4 + thing], agent->error_slow[thing] = v[8 + thing];
                if (v.size() >= 14) agent->gap_mean = v[12], agent->gap_spread = v[13];  // none before 3.295.3: spread 0, so its next turn starts it
            }
            const auto h = record.value("habit", std::vector<double>{});
            for (std::size_t action = 0; action < h.size() && action < agent->habit.size(); ++action) agent->habit[action] = h[action];
        }
        if (record.contains("other_focus")) {  // see OTHER_FOCUS_FORESIGHT
            const auto o = record.at("other_focus").get<std::vector<double>>();
            for (std::size_t kind = 0; kind < o.size() && kind < agent->other_focus.size(); ++kind) agent->other_focus[kind] = o[kind];
        }
        if (record.contains("wished_mating")) {  // see WISHED_MATING_JOY
            const auto m = record.at("wished_mating").get<std::vector<int>>();
            if (m.size() >= 10) {
                agent->breed_wish_from = m[0];
                agent->breed_wish_turn = m[1];
                agent->wished_mating_turn = m[2];
                agent->wished_mating_taught_turn = m[3];
                agent->breed_come_deed = m[4];
                agent->wished_came_turn = m[5];
                agent->wished_came_taught_turn = m[6];
                agent->breed_wish_outputs = {m[7], m[8], m[9]};
            }
        }
        if (record.contains("breed_wish_senses") && !record.at("breed_wish_senses").is_null()) agent->breed_wish_senses = numbers.senses(record.at("breed_wish_senses"));
        if (record.contains("breed_come_senses") && !record.at("breed_come_senses").is_null()) agent->breed_come_senses = numbers.senses(record.at("breed_come_senses"));
        if (record.contains("wish_heard")) {  // the wish it last heard, still to be met (see WISH_WINDOW)
            const auto heard = record.at("wish_heard").get<std::vector<int>>();
            if (heard.size() >= 6) {
                agent->wish_heard_from = heard[0];
                agent->wish_heard_turn = heard[1];
                agent->wish_heard_wish = heard[2];
                agent->wish_heard_word = heard[3];
                agent->wish_met_turn = heard[4];
                agent->wish_recognised = heard[5] != 0;
                if (heard.size() >= 7) agent->wish_heard_group = heard[6];  // whose it was, kept since 3.299.1 (see DIALECT_LEARN)
            }
        }
        if (record.contains("wish_pair")) {  // see WISH_THING
            const auto pair = record.at("wish_pair").get<std::vector<int>>();
            if (pair.size() >= 12) {
                agent->wish_said_turn = pair[0];
                agent->pair_turn = pair[1];
                agent->pair_call = pair[2];
                agent->pair_sounds = {pair[3], pair[4]};
                agent->pair_thing = pair[5];
                agent->pair_heard_turn = pair[6];
                agent->pair_heard_call = pair[7];
                agent->pair_heard_sounds = {pair[8], pair[9]};
                agent->pair_heard_thing = pair[10];
                agent->pair_known = pair[11] != 0;
            }
        }
        if (record.contains("heard_orders")) {
            const auto all = record.at("heard_orders").get<std::vector<int>>();
            for (std::size_t i = 0; i < all.size() && i < 16; ++i) agent->heard_orders[i / 4][i % 4] = all[i];
        }
        if (const auto counted = record.find("counted"); counted != record.end() && counted->is_array() && counted->size() == 9) {
            const json& c = *counted;
            agent->wished_matings = c.at(0).get<int>();
            agent->wished_comings = c.at(1).get<int>();
            agent->breed_tries = c.at(2).get<std::array<int, 2>>();
            agent->breed_bred = c.at(3).get<std::array<int, 2>>();
            agent->breed_wishes = c.at(4).get<std::array<int, 2>>();
            agent->calls_by_readiness = c.at(5).get<std::array<std::array<int, 5>, 2>>();
            agent->told_from = c.at(6).get<int>();
            agent->told_closest = c.at(7).get<int>();
            agent->told_windfall = c.at(8).get<int>() != 0;
        }
        if (record.contains("told") && record.at("told").is_array() && record.at("told").size() == 4) {  // see TOLD_MEMORY
            const json& told = record.at("told");
            agent->told_kind = told.at(0).get<int>();
            agent->told_x = told.at(1).get<int>();
            agent->told_y = told.at(2).get<int>();
            agent->told_until = told.at(3).get<int>();
        }
        if (record.contains("woo_senses") && !record.at("woo_senses").is_null()) agent->woo_senses = numbers.senses(record.at("woo_senses"));
        else agent->came_taught_turn = std::max(agent->came_taught_turn, agent->came_turn);
        if (agent->woo_deed < 0) agent->woo_to = -1;
        if (agent->wooed_said && record.contains("wooed_call") && !record.at("wooed_call").is_null()) {
            const json& c = record.at("wooed_call");
            const auto senses = c.at(0).get<std::vector<int>>();
            const auto sounds = c.at(1).get<std::vector<int>>();
            for (std::size_t i = 0; i < agent->wooed_senses.size() && i < senses.size(); ++i) agent->wooed_senses[i] = static_cast<std::int8_t>(senses[i]);
            for (std::size_t i = 0; i < agent->wooed_sounds.size() && i < sounds.size(); ++i) agent->wooed_sounds[i] = static_cast<std::int8_t>(sounds[i]);
        } else {
            agent->wooed_said = false;
        }
    }
    agent->word_one = record.value("word_one", -1);
    agent->learn_one = record.value("learn_one", -1);
    if (record.contains("lexicon")) {  // see LEXICON_SIZE: each word as call, its two later sounds, thing, regard, uses
        for (const json& w : record.at("lexicon")) {
            agent->lexicon.push_back(LexiconWord{w.at(0).get<int>(), {w.at(1).get<int>(), w.at(2).get<int>()}, w.at(3).get<int>(), w.at(4).get<double>(), w.at(5).get<int>(), w.size() > 6 ? w.at(6).get<int>() : -1});
        }
    }
    if (record.contains("goal")) {  // see GOAL_JOY
        const json& g = record.at("goal");
        const json& head = g.at("head");
        agent->goal_kind = head.at(0).get<int>();
        agent->goal_target = head.at(1).get<int>();
        agent->goal_need = head.at(2).get<int>();
        agent->goal_turn = head.at(3).get<int>();
        agent->goal_urgency = head.at(4).get<double>();
        agent->goal_close = head.at(5).get<double>();
        agent->goals_formed = head.at(6).get<int>();
        agent->goals_reached = head.at(7).get<int>();
        agent->goals_abandoned = head.at(8).get<int>();
        agent->goals_switched = head.at(9).get<int>();
        agent->goals_dropped = head.at(10).get<int>();
        agent->goal_reach_turns = head.at(11).get<long long>();
        agent->has_needs = head.at(12).get<int>() != 0;
        if (agent->goal_kind == GoalForDeed) {  // a deed no longer had: no goal
            agent->goal_target = numbers.action(agent->goal_target);
            if (agent->goal_target < 0) agent->goal_kind = NoGoal;
        }
        if (agent->goal_kind == GoalForThing && (agent->goal_target < 0 || agent->goal_target >= OUTSIDE_SEEN)) agent->goal_kind = NoGoal;
        if (g.contains("desire")) {  // see DESIRE
            const json& d = g.at("desire");
            const json& top = d.at("head");
            agent->good_drift = top.at(0).get<double>();
            agent->joy_mark = top.at(1).get<double>();
            agent->goal_desire = top.at(2).get<int>() != 0;
            agent->desires_formed = top.at(3).get<int>();
            agent->desires_reached = top.at(4).get<int>();
            agent->desire_reach_turns = top.at(5).get<long long>();
            for (std::size_t cue = 0; cue < SPARK_CUES && 6 + cue < top.size(); ++cue) agent->desires_by_cue[cue] = top.at(6 + cue).get<int>();
            for (const json& row : d.at("things")) {
                const int thing = row.at(0).get<int>();
                if (thing < 0 || thing >= OUTSIDE_SEEN) continue;
                const auto at = static_cast<std::size_t>(thing);
                agent->want_things[at] = row.at(1).get<double>();
                agent->spark_things[at] = row.at(2).get<double>();
                agent->fade_things[at] = row.at(3).get<double>();
                if (row.size() > 4) agent->spark_from_things[at] = row.at(4).get<int>();
            }
            for (const json& row : d.at("deeds")) {  // by the deed's saved number
                const int deed = numbers.action(row.at(0).get<int>());
                if (deed < 0) continue;
                const auto at = static_cast<std::size_t>(deed);
                agent->want_deeds[at] = row.at(1).get<double>();
                agent->spark_deeds[at] = row.at(2).get<double>();
                agent->fade_deeds[at] = row.at(3).get<double>();
                if (row.size() > 4) agent->spark_from_deeds[at] = row.at(4).get<int>();
            }
            if (d.contains("places")) {
                for (const json& row : d.at("places")) {
                    const int thing = row.at(0).get<int>();
                    if (thing < 0 || thing >= OUTSIDE_SEEN) continue;
                    const auto at = static_cast<std::size_t>(thing);
                    agent->place_x[at] = row.at(1).get<int>();
                    agent->place_y[at] = row.at(2).get<int>();
                    agent->place_turn[at] = row.at(3).get<int>();
                }
            }
        }
        if (g.contains("vendetta")) {  // see VENDETTA, CHALLENGE_GLORY
            const json& v = g.at("vendetta");
            for (const json& row : v.at("enemies")) {
                if (static_cast<int>(agent->enemies.size()) >= ENEMIES) break;
                agent->enemies.push_back(Enemy{row.at(0).get<int>(), row.at(1).get<double>(), row.at(2).get<double>(), row.at(3).get<int>(),
                                               row.at(4).get<int>(), row.at(5).get<int>(), row.at(6).get<int>() != 0});
            }
            const json& h = v.at("head");
            agent->goal_vendetta = h.at(0).get<int>() != 0;
            agent->humbled_until = h.at(1).get<int>();
            agent->vendettas_formed = h.at(2).get<int>();
            agent->vendettas_settled = h.at(3).get<int>();
            agent->vendettas_ended = h.at(4).get<int>();
            agent->challenges_made = h.at(5).get<int>();
            agent->challenges_won = h.at(6).get<int>();
            agent->challenges_faced = h.at(7).get<int>();
            agent->challenges_held = h.at(8).get<int>();
        }
        if (g.contains("project")) {  // see PROJECT_PULL
            const json& p = g.at("project");
            agent->aim_value = p.at("values").get<std::array<double, PROJECT_AIMS>>();
            agent->aim_last = p.at("last").get<std::array<double, PROJECT_AIMS>>();
            if (p.contains("agree")) agent->aim_agree = p.at("agree").get<std::array<double, PROJECT_AIMS>>();
            if (p.contains("asking")) {
                const json& a = p.at("asking");
                agent->project_stuck_turns = a.at(0).get<int>();
                agent->project_stuck_calls = a.at(1).get<int>();
                agent->project_unstuck_after_call = a.at(2).get<int>();
                agent->project_unstuck_silent = a.at(3).get<int>();
                agent->instructed_by_sign = a.at(4).get<int>();
                agent->instructed_by_word = a.at(5).get<int>();
            }
            const json& h = p.at("head");
            const auto at = [&](std::size_t i) { return h.at(i).get<int>(); };
            agent->aim_sampled = at(0) != 0;
            agent->project_aim = at(1);
            agent->project_dir = at(2);
            agent->project_turn = at(3);
            agent->project_progress_turn = at(4);
            agent->project_x = at(5);
            agent->project_y = at(6);
            agent->project_group = at(7);
            agent->project_concept = at(8);
            agent->project_from = at(9);
            agent->project_waited = at(10);
            agent->project_confided = at(11) != 0;
            agent->goal_project = at(12) != 0;
            agent->goal_instructed = at(13) != 0;
            agent->instructed_by = at(14);
            agent->shown_step = at(15) >= 0 ? numbers.action(at(15)) : -1;
            agent->shown_turn = at(16);
            agent->plan_open = at(17) != 0;
            agent->projects_taken = at(18);
            agent->projects_given_up = at(19);
            agent->project_progress_turns = at(20);
            agent->instructions_taken = at(21);
            agent->confided = at(22);
            agent->confided_to = at(23);
            const json& good = p.at("good");
            agent->aim_good = good.at(0).get<double>();
            agent->aim_good_drift = good.at(1).get<double>();
            agent->project_last = good.at(2).get<double>();
            for (const json& row : p.at("deeds")) {  // by the deed's saved number
                const int deed = numbers.action(row.at(0).get<int>());
                if (deed >= 0) agent->project_deeds[static_cast<std::size_t>(deed)] = row.at(1).get<double>();
            }
            for (const json& row : p.at("things")) {
                const int thing = row.at(0).get<int>();
                if (thing >= 0 && thing < OUTSIDE_SEEN) agent->project_things[static_cast<std::size_t>(thing)] = row.at(1).get<double>();
            }
            if (agent->project_aim < 0 || agent->project_aim >= PROJECT_AIMS) agent->project_aim = -1;
        }
        if (g.contains("asking")) {  // see HELPED_JOY
            const json& a = g.at("asking");
            agent->stuck = a.at(0).get<int>() != 0;
            agent->stuck_goal_turn = a.at(1).get<int>();
            agent->help_call_turn = a.at(2).get<int>();
            agent->stuck_turns = a.at(3).get<int>();
            agent->free_turns = a.at(4).get<int>();
            agent->stuck_calls = a.at(5).get<int>();
            agent->free_calls = a.at(6).get<int>();
            agent->unstuck_after_call = a.at(7).get<int>();
            agent->unstuck_silent = a.at(8).get<int>();
            agent->helped = a.at(9).get<int>();
            agent->helping = a.at(10).get<int>();
            if (a.size() > 12) {
                agent->helped_turn = a.at(11).get<int>();
                agent->help_taught_turn = a.at(12).get<int>();
            }
        }
        if (g.contains("ingenuity")) {  // see OPENS_RATE
            const json& i = g.at("ingenuity");
            const json& top = i.at("head");
            agent->step_turn = top.at(0).get<int>();
            agent->chain_goal_turn = top.at(1).get<int>();
            agent->chains_begun = top.at(3).get<int>();
            agent->steps_reached = top.at(4).get<int>();
            agent->steps_given_up = top.at(5).get<int>();
            if (top.size() > 8) agent->chains_unfinished = top.at(8).get<int>();
            agent->links_first_followed = top.at(6).get<int>();
            const auto node = [&](int saved) {  // by the deed's saved number
                if (saved >= 0) return saved < OUTSIDE_SEEN ? saved : -1;
                const int deed = numbers.action(-1 - saved);
                return deed < 0 ? -1 : OUTSIDE_SEEN + deed;
            };
            for (const json& row : i.at("links")) {
                const int from = node(row.at(0).get<int>()), to = node(row.at(1).get<int>());
                if (from < 0 || to < 0 || static_cast<int>(agent->opens.size()) >= OPENS_LINKS) continue;
                agent->opens.push_back(OpensLink{from, to, row.at(2).get<double>(), row.at(3).get<int>() != 0});
            }
            agent->has_open = top.size() > 7 && top.at(7).get<int>() != 0;
            for (const json& row : i.value("open", json::array())) {
                const int n = node(row.get<int>());
                if (n >= 0) agent->was_open[static_cast<std::size_t>(n)] = true;
            }
            for (const json& row : i.value("failed", json::array())) {
                const int from = node(row.at(0).get<int>()), to = node(row.at(1).get<int>());
                if (from >= 0 && to >= 0) agent->failed_links.emplace_back(from, to);
            }
            for (const json& row : i.at("steps")) {
                const int step = node(row.get<int>());
                if (step < 0) {
                    agent->goal_steps.clear();
                    break;
                }
                agent->goal_steps.push_back(step);
            }
        }
        if (!agent->goal_desire && !agent->goal_project && !agent->goal_instructed && agent->goal_kind != NoGoal &&
            (agent->goal_need < 0 || agent->goal_need >= GOAL_NEEDS))
            agent->goal_kind = NoGoal;
        if (agent->goal_kind == NoGoal) {
            agent->goal_target = agent->goal_need = -1;
            agent->goal_desire = false;
        }
        const json& needs = g.at("needs");
        for (std::size_t n = 0; n < GOAL_NEEDS && 2 * n + 1 < needs.size(); ++n) {
            agent->needs[n] = needs.at(2 * n).get<double>();
            agent->need_drift[n] = needs.at(2 * n + 1).get<double>();
        }
        for (const json& row : g.at("things")) {  // need, thing, relief
            const int n = row.at(0).get<int>(), thing = row.at(1).get<int>();
            if (n >= 0 && n < GOAL_NEEDS && thing >= 0 && thing < OUTSIDE_SEEN) agent->relief_things[static_cast<std::size_t>(n)][static_cast<std::size_t>(thing)] = row.at(2).get<double>();
        }
        for (const json& row : g.at("deeds")) {  // need, deed (by its saved number), relief
            const int n = row.at(0).get<int>(), deed = numbers.action(row.at(1).get<int>());
            if (n >= 0 && n < GOAL_NEEDS && deed >= 0) agent->relief_deeds[static_cast<std::size_t>(n)][static_cast<std::size_t>(deed)] = row.at(2).get<double>();
        }
        for (const json& row : g.at("ones")) {  // one, its closeness last turn, then its relief for each need
            ReliefOne one{row.at(0).get<int>(), row.at(1).get<double>(), {}};
            for (std::size_t n = 0; n < GOAL_NEEDS && n + 2 < row.size(); ++n) one.relief[n] = row.at(n + 2).get<double>();
            if (row.size() >= GOAL_NEEDS + 5) {  // and what it liked of it, its spark, pleasure faded (see DESIRE)
                one.want = row.at(GOAL_NEEDS + 2).get<double>();
                one.spark = row.at(GOAL_NEEDS + 3).get<double>();
                one.fade = row.at(GOAL_NEEDS + 4).get<double>();
            }
            if (row.size() >= GOAL_NEEDS + 8) {  // and where it was last seen (see PLACE_MEMORY)
                one.seen_x = row.at(GOAL_NEEDS + 5).get<int>();
                one.seen_y = row.at(GOAL_NEEDS + 6).get<int>();
                one.seen_turn = row.at(GOAL_NEEDS + 7).get<int>();
            }
            if (row.size() >= GOAL_NEEDS + 9) one.spark_from = row.at(GOAL_NEEDS + 8).get<int>();  // what woke its spark
            agent->relief_ones.push_back(one);
        }
    }
    agent->harm_taught_turn = record.value("harm_taught_turn", -1);
    agent->quiet_wish = record.value("quiet_wish", 0.0);
    agent->last_call = record.value("last_call", -1);
    if (record.contains("cues")) {
        const auto cues = record["cues"].get<std::vector<int>>();
        for (std::size_t action = 0; action < cues.size() && action < agent->cues.size(); ++action) agent->cues[action] = static_cast<std::int8_t>(cues[action]);
    }
    agent->cry = record.value("cry", -1);
    agent->call_kind = record.value("call_kind", 0);
    agent->itch = record.value("itch", 0.0);
    agent->named = record.value("named", -1);
    if (agent->named >= OUTSIDE_SEEN) agent->named = -1;  // before 3.212, an action told of
    agent->named_turn = record.value("named_turn", -1);
    agent->relieved = record.value("relieved", false);
    agent->has_foresaw = record.value("has_foresaw", false);
    if (record.contains("foresaw")) agent->foresaw = record["foresaw"].get<std::array<double, OUTSIDE_SEEN>>();
    if (record.contains("used_to")) agent->used_to = record["used_to"].get<std::array<double, OUTSIDE_SEEN>>();
    if (record.contains("surprised")) agent->surprised = record["surprised"].get<std::array<double, OUTSIDE_SEEN>>();
    agent->outside_surprise = record.value("outside_surprise", 0.0);
    agent->told_by = record.value("told_by", -1);
    agent->told_turn = record.value("told_turn", -1);
    agent->told_surprise = record.value("told_surprise", 0.0);
    agent->call_urgency = record.value("call_urgency", 0.0);
    agent->intent = record.value("intent", -1);
    if (record.contains("point")) {  // what it pointed at as it last called, and the call before, with their turns
        const json& point = record["point"];
        agent->point = point.at(0).get<int>();
        agent->point_turn = point.at(1).get<int>();
        agent->prior_point = point.at(2).get<int>();
        agent->prior_point_turn = point.at(3).get<int>();
        if (point.size() > 5) {
            agent->point_one = point.at(4).get<int>();
            agent->prior_point_one = point.at(5).get<int>();
        }
    }
    if (record.contains("pointed")) {  // the finger it last read, and how surprised by that thing it then was
        const json& pointed = record["pointed"];
        agent->pointed_by = pointed.at(0).get<int>();
        agent->pointed_thing = pointed.at(1).get<int>();
        agent->pointed_turn = pointed.at(2).get<int>();
        agent->pointed_off = pointed.at(3).get<double>();
    }
    if (record.contains("attend")) {  // whom it attends to and since when, and whether it chose to, to be taught
        const json& attend = record["attend"];
        agent->attending = attend.at(0).get<int>();
        agent->attend_turn = attend.at(1).get<int>();
        agent->attend_choice = attend.at(2).get<int>();
    }
    if (record.contains("self_expected")) {  // see SelfTally
        const json& sights = record["self_expected"];
        agent->expects_other = !sights.at(0).is_null();
        if (agent->expects_other) agent->expected_other = sights.at(0).get<Foresight>();
        agent->expected_plain = sights.at(1).get<Foresight>();
    }
    if (record.contains("self")) {  // see SELF_FORESIGHT
        const json& kept = record["self"];
        agent->agency = kept.at(0).get<double>();
        agent->surprised_u = kept.at(1).get<double>();
        agent->unsure = kept.at(2).get<double>();
        agent->own_guess = kept.at(3).get<int>();
        agent->other_target = kept.at(4).get<int>();
        agent->other_guess = kept.at(5).get<int>();
        agent->focus = kept.at(6).get<int>();
        agent->focus_turn = kept.at(7).get<int>();
        agent->prior_focus = kept.at(8).get<int>();
        agent->schema_turn = kept.at(9).get<int>();
        for (std::size_t kind = 0; kind < 4; ++kind) agent->schema[kind] = kept.at(10 + kind).get<double>();
        agent->focus_held = kept.size() > 14 ? kept.at(14).get<int>() : agent->focus_turn >= 0 ? 1 : 0;  // kept since FOCUS_FATIGUE
        if (kept.size() > 18) {
            for (std::size_t kind = 0; kind < 4; ++kind) agent->focus_tired[kind] = kept.at(15 + kind).get<double>();  // kept since FOCUS_RECOVERY
            if (kept.size() > 22) {  // the values it last chose by, for the probe (the Python version keeps none)
                for (std::size_t kind = 0; kind < 4; ++kind) agent->focus_valued[kind] = kept.at(19 + kind).get<double>();
            }
            if (kept.size() > 28) {  // the gauge (see GaugeTally)
                agent->gauge_kind = kept.at(23).get<int>(), agent->gauge_held = kept.at(24).get<int>(), agent->gauge_turn = kept.at(25).get<int>();
                agent->gauge_prev_kind = kept.at(26).get<int>(), agent->gauge_prev_held = kept.at(27).get<int>(), agent->gauge_prev_turn = kept.at(28).get<int>();
            }
        } else if (agent->focus >= 0) {
            agent->focus_tired[static_cast<std::size_t>(agent->focus)] = agent->focus_held;  // as it was counted before
        }
    }
    if (record.contains("capture")) {  // see CAPTURE_RATE
        const json& kept = record["capture"];
        for (std::size_t kind = 0; kind < 4; ++kind) agent->focus_pull[kind] = kept.at(kind).get<double>();
        agent->hold_choice = kept.at(4).get<int>(), agent->hold_turn = kept.at(5).get<int>();
        agent->captured_turn = kept.at(6).get<int>(), agent->resisted_turn = kept.at(7).get<int>();
    }
    if (record.contains("volume")) {  // how loud its last call was, and the choice to be taught (see VOLUME)
        agent->volume = record["volume"].at(0).get<int>();
        agent->volume_choice = record["volume"].at(1).get<int>();
        agent->wish_voice = record["volume"].at(2).get<int>();
    }
    if (record.contains("echo_of")) agent->echo_of = record["echo_of"].get<std::array<std::array<std::int8_t, MAX_SOUNDS>, OUTSIDE_SEEN>>();
    if (record.contains("last_sounds")) agent->last_sounds = record["last_sounds"].get<std::array<int, MAX_SOUNDS - 1>>();
    if (record.contains("habits") && numbers.sense_from.empty()) {  // kept only while its senses are the same
        for (const json& entry : record["habits"]) {
            const std::string bytes = from_base64(entry.at(0).get<std::string>());
            if (bytes.size() != static_cast<std::size_t>(INPUT_SIZE)) continue;
            Bitzkey::CallHabit habit;
            std::memcpy(habit.senses.data(), bytes.data(), bytes.size());
            for (std::size_t place = 0; place < MAX_SOUNDS; ++place) habit.said[place] = static_cast<std::int8_t>(entry.at(place + 1).get<int>());
            agent->habits.push_back(habit);
        }
        agent->habit_pull = record.value("habit_pull", 0.0);
    }
    agent->call_pleasure = record.value("call_pleasure", 0.0);
    if (record.contains("call_values")) {  // what its last call was taught, whole and its own part (see Call baseline)
        agent->call_whole = record.at("call_values").at(0).get<double>();
        agent->call_part = record.at("call_values").at(1).get<double>();
    }
    if (record.contains("chosen")) {  // what it expected of its last choice, and whose call it heard as it chose
        agent->chosen_value = record["chosen"].at(0).get<double>();
        agent->chosen_turn = record["chosen"].at(1).get<int>();
        agent->call_heeded = record["chosen"].at(2).get<int>();
    }
    if (record.contains("held_call")) {
        const json& held = record["held_call"];
        agent->call_senses = numbers.senses(held.at("senses"));
        agent->held_call_target = held.at("target").get<double>();
        agent->held_intent = held.value("intent", -1);
        agent->held_point = held.value("point", -1);
        agent->held_learn = held.value("learn", 0.0);
        for (std::size_t place = 0; place < MAX_SOUNDS; ++place) {
            const json& name = held.at("outputs").at(place);
            const auto found = name.is_null() ? OUTPUTS.end() : std::find(OUTPUTS.begin(), OUTPUTS.end(), name.get<std::string>());
            agent->call_outputs[place] = found == OUTPUTS.end() ? -1 : static_cast<int>(found - OUTPUTS.begin());
        }
        for (std::size_t place = 0; held.contains("outputs2") && place < MAX_SOUNDS; ++place) {
            const json& name = held.at("outputs2").at(place);
            const auto found = name.is_null() ? OUTPUTS.end() : std::find(OUTPUTS.begin(), OUTPUTS.end(), name.get<std::string>());
            agent->call2_outputs[place] = found == OUTPUTS.end() ? -1 : static_cast<int>(found - OUTPUTS.begin());
        }
        agent->call_held = true;
    }
    if (record.contains("held")) {  // blank, in a world saved before memory
        const json& held_record = record.at("held");  // 8 in a world saved before 3.206; the rest hold nothing yet
        for (int held = 0; held < MEMORY_NEURONS && static_cast<std::size_t>(held) < held_record.size(); ++held) agent->held[held] = held_record.at(held).get<double>();
        agent->last_wrote = record.at("last_wrote").get<bool>();
        for (const json& senses : record.at("past")) agent->past.push_back(numbers.senses(senses));
    }
    for (const json& entry : record.value("places", json::array())) {  // none, in a world saved before the map
        MapPlace place{entry.at(0).get<int>(), entry.at(1).get<int>(), entry.at(2).get<int>()};
        for (std::size_t quarter = 0; quarter < 4; ++quarter) {
            place.seen[quarter] = entry.at(3 + 4 * quarter).get<bool>();
            place.food[quarter] = entry.at(4 + 4 * quarter).get<double>();
            place.danger[quarter] = entry.at(5 + 4 * quarter).get<double>();
            place.comfort[quarter] = entry.at(6 + 4 * quarter).get<double>();
        }
        agent->places.push_back(place);
    }
    for (const json& entry : record.value("factions", json::array())) {  // none, in a world saved before
        agent->factions.push_back(Faction{entry.at(0).get<std::uint32_t>(), entry.at(1).get<double>(), entry.at(2).get<int>(), entry.size() > 3 ? entry.at(3).get<double>() : 0.0, entry.size() > 4 ? entry.at(4).get<double>() : 0.0});
    }
    for (const json& entry : record.value("known", json::array())) {  // none, in a world saved before
        agent->known.push_back(Acquaintance{entry.at(0).get<int>(), entry.at(1).get<double>(), entry.at(2).get<int>(), entry.size() > 3 ? entry.at(3).get<double>() : 0.0,
                                            entry.size() > 4 ? entry.at(4).get<double>() : 0.0, entry.size() > 5 ? entry.at(5).get<double>() : 0.0,
                                            entry.size() > 6 && entry.at(6).get<bool>()});
    }
    agent->last_forced = record.value("last_forced", false);  // chosen, in a world saved before it was kept
    agent->last_panicked = record.value("last_panicked", false);
    agent->last_wellbeing = record.at("last_wellbeing").get<double>();
    agent->reward = record.at("reward").get<double>();
    agent->last_comfort = record.at("last_comfort").get<double>();
    for (const auto& [name, chance] : record.at("odds").items()) {
        const int action = action_index(name);
        if (action < 0) continue;
        agent->odds[action] = chance.get<double>();
        agent->odds_offered |= 1U << action;
    }
    agent->derive();  // under the rules as they now stand, at its age
    return agent;
}

Species species_named(const std::string& name) {
    const auto species = species_from_name(name);
    if (!species) throw std::runtime_error("an unknown species, " + name);
    return *species;
}

json names(auto&& list) {
    json result = json::array();
    for (const auto& name : list) result.push_back(std::string(name));
    return result;
}

}  // namespace

std::string WorldFile::bytes(Simulation& simulation) {
    std::ostringstream out(std::ios::binary);
    write(simulation, out);
    return std::move(out).str();
}

void WorldFile::write(Simulation& simulation, std::ostream& out) { write(simulation, out, nullptr); }

void WorldFile::write(Simulation& simulation, std::ostream& out, const std::filesystem::path* spill_path) {
    simulation.sync_brains();
    Numbers numbers;
    std::fstream spill;
    if (spill_path) {
        spill.open(*spill_path, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
        if (!spill) throw std::runtime_error("couldn't write " + spill_path->string());
        numbers.spill = &spill;
    }
    std::vector<std::int32_t> ints;  // the census and lineage; the deaths follow, written as they go
    const PyRandom::State& random = simulation.random_.getstate();
    json grass = json::array();
    for (const int tufts : simulation.grass_) grass.push_back(tufts);
    json piles = json::array();  // each square with any: x, y, its meat, its fruit, and the turn of each's last drop
    json materials = json::array();  // x, y, kind, count
    json fires = json::array();  // x, y, the turn it goes out, who lit it
    json arable = json::array();  // each worked square
    for (std::size_t cell = 0; cell < simulation.arable_.size(); ++cell) {
        if (simulation.arable_[cell]) arable.push_back(cell);
    }
    json works = json::array();  // each bow or wagon begun: cell, craft, stone, bone, wood, hide, last worked
    for (std::size_t cell = 0; cell < simulation.works_.size(); ++cell) {
        if (const Work& work = simulation.works_[cell]; work.craft >= 0) works.push_back({cell, work.craft, work.stone, work.bone, work.wood, work.hide, work.turn});
    }
    json tended = json::array();  // each worked square and the turn it was last tended
    for (std::size_t cell = 0; cell < simulation.arable_.size(); ++cell) {
        if (simulation.arable_[cell]) tended.push_back({cell, simulation.tended_[cell]});
    }
    json fights = json::array();  // each [taker, owner, possession, taken]
    for (const Simulation::Fight& fight : simulation.fights_) fights.push_back({fight.thief, fight.victim, fight.possession, fight.taken});
    json fertilized = json::array();  // each worked square fed bone
    for (std::size_t cell = 0; cell < simulation.fertilized_.size(); ++cell) {
        if (simulation.fertilized_[cell]) fertilized.push_back(cell);
    }
    json roads = json::array();  // each square of road or begun on: the square, turns laid on it unfinished, whether it is road
    for (std::size_t cell = 0; cell < simulation.roads_.size(); ++cell) {
        if (simulation.roads_[cell] || simulation.road_work_[cell]) roads.push_back({cell, simulation.road_work_[cell], simulation.roads_[cell]});
    }
    json shelters = json::array();  // x, y, units in it unfinished, whether it stands, last built, units of stone
    for (std::size_t cell = 0; cell < simulation.sites_.size(); ++cell) {
        if (simulation.sites_[cell] || simulation.shelters_[cell]) {
            shelters.push_back({static_cast<int>(cell % simulation.width_), static_cast<int>(cell / simulation.width_), simulation.sites_[cell], simulation.shelters_[cell], simulation.site_turns_[cell], simulation.site_stone_[cell]});
        }
    }
    for (std::size_t cell = 0; cell < simulation.fires_.size(); ++cell) {
        if (simulation.fires_[cell] > simulation.turn_) {
            fires.push_back({static_cast<int>(cell % simulation.width_), static_cast<int>(cell / simulation.width_), simulation.fires_[cell], simulation.fire_lighters_[cell], simulation.cooked_on_[cell]});
        }
    }
    for (int y = 0; y < simulation.height_; ++y) {
        for (int x = 0; x < simulation.width_; ++x) {
            const int meat = simulation.meat_pile_at(x, y), fruit = simulation.fruit_pile_at(x, y);
            const std::size_t cell = static_cast<std::size_t>(y) * simulation.width_ + x;
            for (const PileKind kind : {StonePile, BonePile, WoodPile, BoneAxePile, ClubPile, StoneAxePile, BoneArmourPile, WoodArmourPile, CookedMeatPile, CookedFruitPile, BowPile}) {
                if (const int count = simulation.pile_at(x, y, kind)) materials.push_back({x, y, static_cast<int>(kind), count, simulation.pile_turns_[kind][static_cast<std::size_t>(y) * simulation.width_ + x]});
            }
            if (meat || fruit) piles.push_back({x, y, meat, fruit, meat ? simulation.pile_turns_[MeatPile][cell] : 0, fruit ? simulation.pile_turns_[FruitPile][cell] : 0});
        }
    }
    json sea = json::array();  // the sea's runs, row by row: land, then sea, then land, and so on
    if (simulation.has_sea()) {
        std::uint8_t now = 0;
        long long run = 0;
        for (const std::uint8_t square : simulation.sea_) {
            if (square != now) {
                sea.push_back(run);
                now = square;
                run = 0;
            }
            ++run;
        }
        sea.push_back(run);
    }
    json seeds = json::array();
    for (const Simulation::Seed& seed : simulation.seeds_) seeds.push_back(seed.sower >= 0 ? json{seed.x, seed.y, genome_text(seed.dna), seed.generation, seed.sown, seed.sower}
                                                                                       : json{seed.x, seed.y, genome_text(seed.dna), seed.generation, seed.sown});
    // The death tally: its tables by cause, whom and doing, by species, and the killers it keeps.
    const auto counts_of = [](const std::map<std::string, DeathTally::Counts, std::less<>>& rows) {
        json table = json::object();
        for (const auto& [label, counts] : rows) table[label] = counts;
        return table;
    };
    const DeathTally& tally = simulation.death_tally_;
    json by_killer = json::array();
    for (const auto& [identifier, killer] : tally.by_killer) {
        by_killer.push_back({identifier, static_cast<int>(killer.species), killer.kills, killer.doing});
    }
    json death_tally = {{"causes", counts_of(tally.causes)}, {"whom", tally.whom}, {"activities", counts_of(tally.activities)},
                        {"killers", tally.killers}, {"by_killer", std::move(by_killer)}, {"ages", tally.ages}};
    // The probe's counts (see Simulation::each_count): each as its bytes in hex, with its size, so one whose make has
    // changed since is left at zero at a load rather than misread.
    json counts = json::object();
    Simulation::each_count(simulation, [&counts](const char* name, const auto& count) {
        static_assert(std::is_trivially_copyable_v<std::remove_cvref_t<decltype(count)>>, "a count is saved as its bytes");
        const auto* bytes = reinterpret_cast<const unsigned char*>(&count);
        static constexpr char DIGITS[] = "0123456789abcdef";
        std::string hex;
        hex.reserve(2 * sizeof count);
        for (std::size_t at = 0; at < sizeof count; ++at) {
            hex.push_back(DIGITS[bytes[at] >> 4]);
            hex.push_back(DIGITS[bytes[at] & 15]);
        }
        counts[name] = {sizeof count, std::move(hex)};
    });
    json death_causes = json::object();
    for (std::size_t species = 0; species < simulation.death_causes_.size(); ++species) {
        if (simulation.death_causes_[species].empty()) continue;
        json causes = json::object();
        for (const auto& [cause, count] : simulation.death_causes_[species]) causes[cause] = count;
        death_causes[std::string(SPECIES[species])] = std::move(causes);
    }
    json insights = json::array();
    for (const Insights::Entry& entry : simulation.insights_.entries()) {
        insights.push_back({std::string(species_name(entry.species)),
                            entry.trait ? json(std::string(insight_trait_name(*entry.trait))) : json(nullptr),
                            entry.trait ? json(std::string(level_name(entry.level))) : json(nullptr),
                            std::string(ACTIONS[entry.action]), entry.offered, entry.chosen});
    }
    json snapshots = json::array();
    for (const Census::Snapshot& snapshot : simulation.census_.snapshots()) {
        snapshots.push_back({snapshot.turn, ints.size(), snapshot.identifiers.size()});
        ints.insert(ints.end(), snapshot.identifiers.begin(), snapshot.identifiers.end());
    }
    const std::size_t lineage_at = ints.size();
    for (const Dna& dna : simulation.lineage_) {
        ints.push_back(static_cast<std::int32_t>(dna.social));
        ints.push_back(static_cast<std::int32_t>(static_cast<std::uint32_t>(dna.bits >> 32)));
        ints.push_back(static_cast<std::int32_t>(static_cast<std::uint32_t>(dna.bits)));
    }
    std::vector<int> dead;  // by identifier, the same however the records are kept
    dead.reserve(simulation.death_records_.size());
    std::vector<std::string> strings;  // the causes and doings, each once
    std::map<std::string, int, std::less<>> string_at;
    const auto code = [&](const std::string& text) {
        const auto [found, added] = string_at.try_emplace(text, static_cast<int>(strings.size()));
        if (added) strings.push_back(text);
        return found->second;
    };
    for (const auto& [identifier, death] : simulation.death_records_) dead.push_back(identifier);
    std::sort(dead.begin(), dead.end());
    for (const int identifier : dead) {  // in that order too, the same however the records are kept
        const Death& death = simulation.death_records_.at(identifier);
        code(death.cause);
        if (!death.activity.empty()) code(death.activity);
    }
    json agents = json::array();
    for (const auto& agent : simulation.agents_) agents.push_back(agent_record(*agent, numbers));
    json rules = json::object();
    for (const auto& [key, value] : rules::current()) {
        const rules::Rule* rule = rules::find(key);
        rules[key] = rule && rule->integer ? json(static_cast<long long>(value)) : json(value);
    }
    json diary = json::array();  // turn, event, species, craft, who
    for (const Simulation::Milestone& entry : simulation.diary_) diary.push_back({entry.turn, entry.event, entry.species, entry.craft, entry.who});
    json realms = json::array();  // identifier, species, colour, members
    for (const auto& [identifier, realm] : simulation.realms_) realms.push_back({identifier, static_cast<int>(realm.species), realm.ring, realm.members});
    json claims = json::array();  // square, group, hold
    for (std::size_t patch = 0; patch < simulation.lands_.size(); ++patch) {
        for (const Claim& claim : simulation.lands_[patch]) {
            if (claim.realm >= 0) claims.push_back({patch, claim.realm, claim.hold});
        }
    }
    json wars = json::array();
    for (const War& war : simulation.wars_) wars.push_back({war.first, war.second, war.first_kills, war.second_kills, war.since});
    json welcomes = json::array();  // each [owner, guest]
    for (const auto& [owner, guest] : simulation.welcome_) welcomes.push_back({owner, guest});
    const json record = {
        {"format", WORLD_FORMAT}, {"genome_version", GENOME_VERSION}, {"senses", names(SENSES)}, {"centred_senses", true}, {"value_scale", VALUE_SCALE}, {"actions", names(OUTPUTS)},
        {"temperament", names(TEMPERAMENT)},
        {"settings", {{"width", simulation.width_}, {"height", simulation.height_}, {"population_cap", optional_value(simulation.population_cap_)},
                      {"mind_mutation", simulation.mind_mutation_}, {"body_mutation", simulation.body_mutation_},
                      {"year_length", YEAR_LENGTH}, {"initial_grass", simulation.initial_grass_}, {"ocean", simulation.ocean_}}},
        {"sea", std::move(sea)},
        {"relief", [&] {  // each square's terrain, a digit each (see TERRAIN_RIDGES)
             std::string relief;
             relief.reserve(simulation.relief_.size());
             for (const std::uint8_t square : simulation.relief_) relief.push_back(static_cast<char>('0' + square));
             if (relief.empty()) relief.assign(simulation.grass_.size(), '0');  // none grown: none, kept so
             return relief;
         }()},
        {"disasters", [&] {  // see DROUGHT_YEARS: crevasse squares (square, turn opened), the drought's end and its doomed, a tremor's trees to fall, and each begun
             json rift = json::array(), doomed = json::array(), toppling = json::array(), log = json::array();
             for (std::size_t square = 0; square < simulation.rift_.size(); ++square) {
                 if (simulation.rift_[square]) rift.push_back({square, simulation.rift_[square] - 1});
             }
             for (const auto& [who, when] : simulation.doomed_) doomed.push_back({who, when});
             for (const auto& [who, when] : simulation.toppling_) toppling.push_back({who, when});
             for (const auto& d : simulation.disasters_) log.push_back({d.kind, d.turn, d.chance ? 1 : 0, d.share, d.x, d.y, d.length, d.squares, d.lost, d.plants, d.closed});
             return json{{"rift", std::move(rift)}, {"drought_ends", simulation.drought_ends_}, {"doomed", std::move(doomed)}, {"toppling", std::move(toppling)}, {"log", std::move(log)}};
         }()},
        {"rules", std::move(rules)},
        {"turn", simulation.turn_}, {"deaths", simulation.deaths_}, {"next_identifier", simulation.next_identifier_},
        {"death_causes", std::move(death_causes)}, {"death_tally", std::move(death_tally)}, {"counts", std::move(counts)},
        {"random", {{"mt", random.mt}, {"index", random.index}, {"gauss_next", optional_value(random.gauss_next)}}},
        {"grass", std::move(grass)}, {"piles", std::move(piles)}, {"caches", [&] {
            json caches = json::array();  // see CACHE_SPOIL
            for (const auto& [cell, c] : simulation.caches_)
                caches.push_back({cell, c.meat, c.fruit, c.maker, c.species, c.intellect, c.turn, c.watched ? 1 : 0, c.watchers});
            return caches;
        }()}, {"arable", std::move(arable)}, {"tended", std::move(tended)}, {"works", std::move(works)}, {"fertilized", std::move(fertilized)}, {"fights", std::move(fights)}, {"roads", std::move(roads)}, {"materials", std::move(materials)}, {"fires", std::move(fires)}, {"shelters", std::move(shelters)}, {"wagons", [&] {
             json out = json::array();  // x, y, its hitcher or -1, and what it holds
             for (const auto& wagon : simulation.wagons_) out.push_back({wagon.x, wagon.y, wagon.hitched_to, wagon.goods});
             return out;
         }()}, {"stones_scattered", simulation.stones_scattered_}, {"diary", std::move(diary)}, {"diary_since", simulation.diary_since_}, {"seeds", std::move(seeds)}, {"insights", std::move(insights)},
        {"lands", {{"patch", simulation.land_patch_}, {"columns", simulation.land_columns_}, {"squares", simulation.lands_.size()}, {"next_realm", simulation.next_realm_}, {"realms", std::move(realms)}, {"claims", std::move(claims)}, {"wars", std::move(wars)}, {"welcomes", std::move(welcomes)}}},
        {"census", {{"stride", simulation.census_.stride()}, {"snapshots", std::move(snapshots)}}},
        {"lineage", {{"at", lineage_at}, {"count", simulation.lineage_.size()}, {"first", simulation.lineage_first_}}},
        {"death_strings", strings}, {"death_records", {{"at", ints.size()}, {"count", dead.size()}}},
        {"agents", std::move(agents)},
    };
    const std::string text = record.dump();
    out.write(WORLD_MAGIC.data(), static_cast<std::streamsize>(WORLD_MAGIC.size()));
    put(out, static_cast<std::uint64_t>(text.size()));
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    put(out, static_cast<std::uint64_t>(numbers.size()));
    if (spill_path) {  // the spilled numbers, copied in a few MB at a time
        spill.flush();
        if (!spill) throw std::runtime_error("couldn't write all of " + spill_path->string() + "; is the disk full?");
        spill.seekg(0);
        std::vector<char> buffer(std::size_t(8) << 20);
        std::uint64_t left = static_cast<std::uint64_t>(numbers.size()) * sizeof(double);
        while (left > 0) {
            const auto take = static_cast<std::streamsize>(std::min<std::uint64_t>(left, buffer.size()));
            if (!spill.read(buffer.data(), take)) throw std::runtime_error("couldn't read back " + spill_path->string());
            out.write(buffer.data(), take);
            left -= static_cast<std::uint64_t>(take);
        }
    } else {
        numbers.write(out);
    }
    put(out, static_cast<std::uint64_t>(ints.size() + 7 * dead.size()));
    out.write(reinterpret_cast<const char*>(ints.data()), static_cast<std::streamsize>(ints.size() * sizeof(std::int32_t)));
    std::vector<std::int32_t> rows;  // the deaths, a few thousand at a time
    rows.reserve(7 * 4096);
    for (std::size_t index = 0; index < dead.size(); ++index) {
        const Death& death = simulation.death_records_.at(dead[index]);
        const bool killed = death.killer >= 0;
        rows.insert(rows.end(), {dead[index], code(death.cause), static_cast<std::int32_t>(death.species), death.turn, killed ? death.killer : -1,
                                 killed ? static_cast<std::int32_t>(death.killer_species) : -1, death.activity.empty() ? -1 : code(death.activity)});
        if (rows.size() >= 7 * 4096 || index + 1 == dead.size()) {
            out.write(reinterpret_cast<const char*>(rows.data()), static_cast<std::streamsize>(rows.size() * sizeof(std::int32_t)));
            rows.clear();
        }
    }
}

std::unique_ptr<Simulation> WorldFile::from_bytes(std::string_view data) {
    const bool first_format = data.starts_with(WORLD_MAGIC_1);
    if (!first_format && !data.starts_with(WORLD_MAGIC)) throw std::runtime_error("This isn't a Bitzkey world file.");
    const auto cut_short = [] { return std::runtime_error("The world file is cut short."); };
    std::size_t at = WORLD_MAGIC.size();
    const auto count_at = [&](std::size_t width) {  // a count, then the room for that many values `width` bytes each
        if (data.size() < at + sizeof(std::uint64_t)) throw cut_short();
        std::uint64_t count = 0;
        std::memcpy(&count, data.data() + at, sizeof count);
        at += sizeof count;
        if (count > (data.size() - at) / width) throw cut_short();
        return static_cast<std::size_t>(count);
    };
    const std::size_t length = count_at(1);
    const std::string_view text = data.substr(at, length);
    at += length;
    Reader reader{nullptr, 0};
    Whole whole{nullptr, 0};
    if (first_format) {  // the numbers run to the end
        if ((data.size() - at) % sizeof(double)) throw cut_short();
        reader = {data.data() + at, (data.size() - at) / sizeof(double)};
    } else {
        reader.count = count_at(sizeof(double));
        reader.numbers = data.data() + at;
        at += reader.count * sizeof(double);
        whole.count = count_at(sizeof(std::int32_t));
        whole.ints = data.data() + at;
    }
    json record;
    try {
        record = json::parse(text);
    } catch (const json::exception& error) {
        throw std::runtime_error(std::string("The world file is damaged (") + error.what() + ").");
    }
    try {
        if (record.value("format", 0) != (first_format ? 1 : WORLD_FORMAT)) {
            throw std::runtime_error("This world file is format " + record.value("format", json(nullptr)).dump() + "; this version reads format " +
                                     std::to_string(WORLD_FORMAT) + ".");
        }
        if (!record.at("actions").is_array() || record.at("temperament") != names(TEMPERAMENT)) {
            throw std::runtime_error("This world was saved by a version of Bitzkey whose brains sense or act differently.");
        }
        // Brains' outputs saved otherwise are read by name, as their senses are; so are the actions chosen.
        if (const json& saved = record.at("actions"); saved != names(OUTPUTS)) {
            std::map<std::string, int> saved_at;
            for (std::size_t index = 0; index < saved.size(); ++index) saved_at[saved[index].get<std::string>()] = static_cast<int>(index);
            reader.saved_outputs = saved.size();
            reader.output_from.resize(OUTPUT_COUNT);
            for (int output = 0; output < OUTPUT_COUNT; ++output) {
                // A brain from before teaching or carrying values each as it does feeding its young, and eating from a
                // pile as it does scavenging, or it would never try them.
                std::string_view name = OUTPUTS[output];
                if (!saved_at.contains(std::string(name))) {
                    if (output == Teach || (output >= TakeMeat && output <= DropFruit) || (output >= TakeStone && output < ACTION_COUNT)) name = OUTPUTS[FeedYoung];
                    else if (output == EatPile || output == EatCarried) name = OUTPUTS[Scavenge];
                }
                const auto found = saved_at.find(std::string(name));
                reader.output_from[output] = found == saved_at.end() ? -1 : found->second;
            }
            for (const json& name : saved) reader.action_now.push_back(action_index(name.get<std::string>()));
        }
        reader.uncentred = !record.value("centred_senses", false);
        reader.unscaled = !record.contains("value_scale");
        // Brains saved with other senses are read by name: a sense they lacked starts with no weight, and
        // one no longer sensed is let go.
        if (const json& saved = record.at("senses"); saved != names(SENSES)) {
            std::map<std::string, int> saved_at;
            for (std::size_t index = 0; index < saved.size(); ++index) saved_at[saved[index].get<std::string>()] = static_cast<int>(index);
            reader.saved_inputs = saved.size();
            reader.sense_from.resize(INPUT_SIZE);
            for (int sense = 0; sense < INPUT_SIZE; ++sense) {
                const auto found = saved_at.find(std::string(SENSES[sense]));
                reader.sense_from[sense] = found == saved_at.end() ? -1 : found->second;
            }
        }
        rules::Values values;
        for (const auto& [key, value] : record.at("rules").items()) values[key] = value.get<double>();
        const rules::Values now = rules::current();
        for (const std::string_view key : MACHINE_RULES) values[std::string(key)] = now.find(key)->second;
        rules::apply(values);
        const json& settings = record.at("settings");
        Simulation::Settings made;
        made.width = settings.at("width").get<int>();
        made.height = settings.at("height").get<int>();
        made.population = 0;
        made.seed = 0;
        made.grass_density = 0;
        made.population_cap = optional_int(settings.at("population_cap"));
        made.mind_mutation = 100 * settings.at("mind_mutation").get<double>();
        made.body_mutation = 100 * settings.at("body_mutation").get<double>();
        made.year_length = settings.at("year_length").get<int>();
        auto simulation = std::make_unique<Simulation>(made);
        Simulation& world = *simulation;
        world.mind_mutation_ = settings.at("mind_mutation").get<double>();
        world.body_mutation_ = settings.at("body_mutation").get<double>();
        world.initial_grass_ = settings.at("initial_grass").get<int>();
        world.grass_regrowth_ = world.initial_grass_ * GRASS_REGROWTH;
        world.ocean_ = settings.value("ocean", 0.0);  // none in a world saved before the sea
        if (const auto sea = record.find("sea"); sea != record.end() && !sea->empty()) {
            world.sea_.assign(world.grass_.size(), 0);
            std::size_t square = 0;
            std::uint8_t under = 0;
            for (const json& run : *sea) {
                const auto squares = run.get<std::size_t>();
                if (squares > world.sea_.size() - square) throw std::runtime_error("The world file's sea doesn't fit its map.");
                std::fill_n(world.sea_.begin() + static_cast<std::ptrdiff_t>(square), squares, under);
                square += squares;
                under ^= 1;
            }
            if (square != world.sea_.size()) throw std::runtime_error("The world file's sea doesn't fit its map.");
        }
        world.turn_ = record.at("turn").get<int>();
        world.deaths_ = record.at("deaths").get<int>();
        world.next_identifier_ = record.at("next_identifier").get<int>();
        world.death_causes_ = {};
        for (const auto& [species, causes] : record.at("death_causes").items()) {
            for (const auto& [cause, count] : causes.items()) {
                world.death_causes_[static_cast<std::size_t>(species_named(species))][cause] = count.get<int>();
            }
        }
        PyRandom::State random;
        const json& state = record.at("random");
        for (std::size_t index = 0; index < random.mt.size(); ++index) random.mt[index] = state.at("mt").at(index).get<std::uint32_t>();
        random.index = state.at("index").get<int>();
        if (!state.at("gauss_next").is_null()) random.gauss_next = state.at("gauss_next").get<double>();
        world.random_.setstate(random);
        const json& grass = record.at("grass");
        if (grass.size() != world.grass_.size()) throw std::runtime_error("The world file's grass doesn't fit its map.");
        for (std::size_t index = 0; index < grass.size(); ++index) world.grass_[index] = grass[index].get<int>();
        for (const json& pile : record.value("piles", json::array())) {  // none in a world saved before piles
            const int x = pile.at(0).get<int>(), y = pile.at(1).get<int>();
            world.add_to_pile(x, y, true, std::max(0, pile.at(2).get<int>()));  // none below nothing, as an old bug left some
            world.add_to_pile(x, y, false, std::max(0, pile.at(3).get<int>()));
            if (pile.size() > 4) {  // dropped now, in a world saved before they spoiled
                const std::size_t cell = static_cast<std::size_t>(y) * world.width_ + x;
                world.pile_turns_[MeatPile][cell] = pile.at(4).get<int>();
                world.pile_turns_[FruitPile][cell] = pile.at(5).get<int>();
            }
        }
        for (const json& c : record.value("caches", json::array())) {  // see CACHE_SPOIL
            Simulation::HiddenStore& cache = world.caches_[c.at(0).get<int>()];
            cache.meat = c.at(1).get<int>(), cache.fruit = c.at(2).get<int>(), cache.maker = c.at(3).get<int>();
            cache.species = c.at(4).get<int>(), cache.intellect = c.at(5).get<int>(), cache.turn = c.at(6).get<int>();
            cache.watched = c.at(7).get<int>() != 0, cache.watchers = c.at(8).get<std::vector<int>>();
        }
        std::fill(world.piles_[StonePile].begin(), world.piles_[StonePile].end(), 0);  // the blank world's own
        for (const json& pile : record.value("materials", json::array())) {
            const int x = pile.at(0).get<int>(), y = pile.at(1).get<int>();
            const PileKind kind = static_cast<PileKind>(pile.at(2).get<int>());
            world.add_to_pile(x, y, kind, pile.at(3).get<int>());
            world.pile_turns_[kind][static_cast<std::size_t>(y) * world.width_ + x] = pile.at(4).get<int>();
        }
        for (const json& fire : record.value("fires", json::array())) {
            const std::size_t cell = static_cast<std::size_t>(fire.at(1).get<int>()) * world.width_ + fire.at(0).get<int>();
            world.fires_[cell] = fire.at(2).get<int>();
            world.fire_lighters_[cell] = fire.at(3).get<int>();
            if (fire.size() > 4) world.cooked_on_[cell] = fire.at(4).get<int>();  // none in an older world
            world.any_fires_ = true;
        }
        for (const json& cell : record.value("arable", json::array())) {  // none in an older world
            world.arable_[cell.get<std::size_t>()] = 1;
            world.tended_[cell.get<std::size_t>()] = world.turn_;  // in an older world, tended as it is loaded
        }
        for (const json& cell : record.value("tended", json::array())) world.tended_[cell.at(0).get<std::size_t>()] = cell.at(1).get<int>();
        for (const json& work : record.value("works", json::array())) {
            world.works_[work.at(0).get<std::size_t>()] = Work{work.at(1).get<int>(), work.at(2).get<int>(), work.at(3).get<int>(), work.at(4).get<int>(), work.at(5).get<int>(), work.at(6).get<int>()};
        }
        for (const json& fight : record.value("fights", json::array())) {  // none in an older world
            world.fights_.push_back({fight.at(0).get<int>(), fight.at(1).get<int>(), fight.at(2).get<int>(), fight.at(3).get<bool>()});
        }
        for (const json& cell : record.value("fertilized", json::array())) world.fertilized_[cell.get<std::size_t>()] = 1;  // none in an older world
        for (const json& road : record.value("roads", json::array())) {  // none in an older world
            const std::size_t cell = road.at(0).get<std::size_t>();
            world.road_work_[cell] = road.at(1).get<int>();
            world.roads_[cell] = road.at(2).get<int>();
        }
        for (const json& shelter : record.value("shelters", json::array())) {
            const std::size_t cell = static_cast<std::size_t>(shelter.at(1).get<int>()) * world.width_ + shelter.at(0).get<int>();
            world.sites_[cell] = shelter.at(2).get<int>();
            world.shelters_[cell] = shelter.at(3).get<int>();
            world.site_turns_[cell] = shelter.size() > 4 ? shelter.at(4).get<int>() : world.turn_;  // built now, in a world saved before they fell
            world.site_stone_[cell] = shelter.size() > 5 ? shelter.at(5).get<int>() : 0;  // all wood, in a world saved before
        }
        for (const json& wagon : record.value("wagons", json::array())) {  // none in an older world
            world.wagons_.push_back({wagon.at(0).get<int>(), wagon.at(1).get<int>(), wagon.at(2).get<int>(), wagon.at(3).get<std::array<int, 7>>()});
            if (world.wagons_.back().hitched_to < 0) world.parked_.emplace(world.cell_index(world.wagons_.back().x, world.wagons_.back().y), static_cast<int>(world.wagons_.size()) - 1);
        }
        world.diary_since_ = record.value("diary_since", record.at("turn").get<int>());  // an older world's firsts begin now
        world.diary_.clear();
        for (const json& entry : record.value("diary", json::array())) {
            world.diary_.push_back({entry.at(0).get<int>(), entry.at(1).get<std::string>(), entry.at(2).get<std::string>(), entry.at(3).get<std::string>(), entry.at(4).get<int>()});
        }
        world.realms_.clear();
        world.lands_.clear();
        world.wars_.clear();
        if (record.contains("lands")) {  // none, in a world saved before lands: counted afresh
            const json& lands = record.at("lands");
            world.land_patch_ = lands.at("patch").get<int>();
            world.land_columns_ = lands.at("columns").get<int>();
            world.next_realm_ = lands.at("next_realm").get<int>();
            world.lands_.assign(lands.at("squares").get<std::size_t>(), LandClaims{});
            for (const json& realm : lands.at("realms")) {
                const int identifier = realm.at(0).get<int>();
                world.realms_[identifier] = Realm{identifier, static_cast<Species>(realm.at(1).get<int>()), realm.at(2).get<std::uint32_t>(), realm.at(3).get<int>()};
            }
            for (const json& claim : lands.at("claims")) {
                LandClaims& land = world.lands_.at(claim.at(0).get<std::size_t>());
                land[land[0].realm < 0 ? 0 : 1] = Claim{claim.at(1).get<int>(), claim.at(2).get<double>()};
            }
            for (const json& war : lands.at("wars")) {
                world.wars_.push_back({war.at(0).get<int>(), war.at(1).get<int>(), war.at(2).get<int>(), war.at(3).get<int>(), war.at(4).get<int>()});
            }
            for (const json& pair : lands.value("welcomes", json::array())) world.welcome_.insert({pair.at(0).get<int>(), pair.at(1).get<int>()});  // none before
            world.index_realm_patches();
        }
        world.stones_scattered_ = record.value("stones_scattered", false);
        world.scatter_stones();  // a world saved before stones has them now, the once
        if (const std::string relief = record.value("relief", std::string()); relief.size() == world.grass_.size()) {
            world.relief_.assign(relief.size(), 0);
            world.relief_squares_ = 0;
            for (std::size_t square = 0; square < relief.size(); ++square) {
                world.relief_[square] = static_cast<std::uint8_t>(std::clamp(relief[square] - '0', 0, 2));
                world.relief_squares_ += world.relief_[square] != 0;
            }
            world.relief_grown_ = true;
        }
        world.grow_relief();  // a world saved before terrain has it now, the once, caves and all
        if (const json disasters = record.value("disasters", json::object()); disasters.is_object()) {  // none before 3.300
            const std::size_t area = world.grass_.size();
            world.rift_.clear();
            world.rift_squares_ = 0;
            world.rift_turns_.clear();
            for (const json& row : disasters.value("rift", json::array())) {
                const auto square = row.at(0).get<std::size_t>();
                const int opened = row.at(1).get<int>();
                if (square >= area) continue;
                if (world.rift_.empty()) world.rift_.assign(area, 0);
                world.rift_[square] = opened + 1;
                ++world.rift_squares_;
                if (std::find(world.rift_turns_.begin(), world.rift_turns_.end(), opened) == world.rift_turns_.end()) world.rift_turns_.push_back(opened);
            }
            ++world.river_version_;
            world.drought_ends_ = disasters.value("drought_ends", -1);
            world.doomed_.clear();
            for (const json& row : disasters.value("doomed", json::array())) world.doomed_.push_back({row.at(0).get<int>(), row.at(1).get<int>()});
            world.toppling_.clear();
            for (const json& row : disasters.value("toppling", json::array())) world.toppling_.push_back({row.at(0).get<int>(), row.at(1).get<int>()});
            world.disasters_.clear();
            for (const json& row : disasters.value("log", json::array())) {
                Simulation::Disaster d;
                d.kind = row.at(0).get<std::string>();
                d.turn = row.at(1).get<int>();
                d.chance = row.at(2).get<int>() != 0;
                d.share = row.at(3).get<double>();
                d.x = row.at(4).get<int>(); d.y = row.at(5).get<int>(); d.length = row.at(6).get<int>(); d.squares = row.at(7).get<int>();
                d.lost = row.at(8).get<int>(); d.plants = row.at(9).get<int>(); d.closed = row.at(10).get<int>();
                world.disasters_.push_back(std::move(d));
            }
        }
        world.seeds_.clear();
        for (const json& seed : record.at("seeds")) {
            world.seeds_.push_back({seed.at(0).get<int>(), seed.at(1).get<int>(), genome_from(seed.at(2)),
                                    seed.at(3).get<int>(), seed.at(4).get<int>(), seed.size() > 5 ? seed.at(5).get<int>() : -1});
        }
        world.insights_ = Insights();
        for (const json& entry : record.at("insights")) {
            std::optional<int> trait;
            Level level = Level::Low;
            if (!entry.at(1).is_null()) {
                const std::string name = entry.at(1).get<std::string>();
                for (int index = 0; index < INSIGHT_TRAIT_COUNT; ++index) {
                    if (insight_trait_name(index) == name) trait = index;
                }
                if (!trait) throw std::runtime_error("an unknown trait, " + name);
                const std::string band = entry.at(2).get<std::string>();
                level = band == "low" ? Level::Low : band == "mid" ? Level::Mid : Level::High;
            }
            const int action = action_index(entry.at(3).get<std::string>());
            if (action < 0) continue;  // no longer an action
            world.insights_.set(species_named(entry.at(0).get<std::string>()), trait, level, action,
                                entry.at(4).get<double>(), entry.at(5).get<double>());
        }
        std::vector<Census::Snapshot> snapshots;
        for (const json& snapshot : record.at("census").at("snapshots")) {
            Census::Snapshot made_snapshot{snapshot.at(0).get<int>(), {}};
            if (first_format) {
                made_snapshot.identifiers = snapshot.at(1).get<std::vector<int>>();
            } else {
                const std::size_t first = snapshot.at(1).get<std::size_t>(), count = snapshot.at(2).get<std::size_t>();
                made_snapshot.identifiers.reserve(count);
                for (std::size_t index = 0; index < count; ++index) made_snapshot.identifiers.push_back(whole[first + index]);
            }
            snapshots.push_back(std::move(made_snapshot));
        }
        world.census_.restore(record.at("census").at("stride").get<int>(), std::move(snapshots));
        world.lineage_.clear();
        world.lineage_first_ = first_format ? 0 : record.at("lineage").value("first", 0);
        world.death_records_.clear();
        if (first_format) {
            for (const json& dna : record.at("lineage")) world.lineage_.push_back(genome_from(dna));
            for (const json& death : record.at("death_records")) {
                Death made_death{death.at(1).get<std::string>(), species_named(death.at(2).get<std::string>()), death.at(3).get<int>()};
                if (!death.at(4).is_null()) {
                    made_death.killer = death.at(4).get<int>();
                    made_death.killer_species = species_named(death.at(5).get<std::string>());
                }
                if (!death.at(6).is_null()) made_death.activity = death.at(6).get<std::string>();
                world.death_records_[death.at(0).get<int>()] = std::move(made_death);
            }
        } else {
            const std::size_t lineage_at = record.at("lineage").at("at").get<std::size_t>();
            const std::size_t lineage_count = record.at("lineage").at("count").get<std::size_t>();
            for (std::size_t index = 0; index < lineage_count; ++index) {
                const std::size_t place = lineage_at + 3 * index;
                world.lineage_.push_back(Dna((static_cast<std::uint64_t>(whole.word(place + 1)) << 32) | whole.word(place + 2), whole.word(place)));
            }
            const std::vector<std::string> strings = record.at("death_strings").get<std::vector<std::string>>();
            const auto string_at = [&](std::int32_t index) {
                if (index < 0 || static_cast<std::size_t>(index) >= strings.size()) throw std::runtime_error("The world file's deaths are damaged.");
                return strings[static_cast<std::size_t>(index)];
            };
            const auto species_at = [](std::int32_t index) {
                if (index < 0 || index >= static_cast<std::int32_t>(SPECIES.size())) throw std::runtime_error("The world file's deaths are damaged.");
                return static_cast<Species>(index);
            };
            const std::size_t deaths_at = record.at("death_records").at("at").get<std::size_t>();
            const std::size_t deaths_count = record.at("death_records").at("count").get<std::size_t>();
            world.death_records_.reserve(deaths_count);
            for (std::size_t index = 0; index < deaths_count; ++index) {
                const std::size_t place = deaths_at + 7 * index;
                Death made_death{string_at(whole[place + 1]), species_at(whole[place + 2]), whole[place + 3]};
                if (whole[place + 4] >= 0) {
                    made_death.killer = whole[place + 4];
                    made_death.killer_species = species_at(whole[place + 5]);
                }
                if (whole[place + 6] >= 0) made_death.activity = string_at(whole[place + 6]);
                world.death_records_[whole[place]] = std::move(made_death);
            }
        }
        world.order_deaths();
        world.reset_counts();  // the probe's counts carried on from the save, where they were kept and still fit (see each_count)
        if (const auto saved = record.find("counts"); saved != record.end() && saved->is_object()) {
            Simulation::each_count(world, [&saved](const char* name, auto& count) {
                const auto found = saved->find(name);
                if (found == saved->end() || !found->is_array() || found->size() != 2 || found->at(0).get<std::size_t>() != sizeof count) return;
                const std::string& hex = found->at(1).get_ref<const std::string&>();
                if (hex.size() != 2 * sizeof count) return;
                const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
                std::remove_cvref_t<decltype(count)> read{};
                auto* bytes = reinterpret_cast<unsigned char*>(&read);
                for (std::size_t at = 0; at < sizeof count; ++at) bytes[at] = static_cast<unsigned char>(digit(hex[2 * at]) * 16 + digit(hex[2 * at + 1]));
                count = read;
            });
        }
        world.death_tally_ = {};
        if (const auto saved = record.find("death_tally"); saved != record.end()) {
            const json& tally = *saved;
            for (const auto& [label, counts] : tally.at("causes").items()) world.death_tally_.causes[label] = counts.get<DeathTally::Counts>();
            world.death_tally_.whom = tally.at("whom").get<std::array<DeathTally::Counts, 4>>();
            for (const auto& [label, counts] : tally.at("activities").items()) world.death_tally_.activities[label] = counts.get<DeathTally::Counts>();
            world.death_tally_.killers = tally.at("killers").get<int>();
            if (const auto ages = tally.find("ages"); ages != tally.end()) world.death_tally_.ages = ages->get<std::array<DeathTally::Counts, 8>>();  // counted since
            for (const json& killer : tally.at("by_killer")) {
                DeathTally::Killer& kept = world.death_tally_.by_killer[killer.at(0).get<int>()];
                kept.species = static_cast<Species>(killer.at(1).get<int>());
                kept.kills = killer.at(2).get<int>();
                for (const auto& [doing, count] : killer.at(3).items()) kept.doing[doing] = count.get<int>();
            }
        }
        const bool untallied = record.find("death_tally") == record.end();  // saved before deaths were tallied
        if (untallied) {  // tallied from those it kept whole
            for (const auto& [turn, identifier] : world.death_order_) world.death_tally_.add(world.death_records_.at(identifier));
        }
        world.agents_.clear();
        // Genomes saved before the terrain gene had nothing but spare bits there: they are terrestrial.
        const bool before_terrain = record.value("genome_version", 3) < 4;
        for (const json& agent : record.at("agents")) {
            world.agents_.push_back(agent_from(agent, reader));
            world.leaders_ += world.agents_.back()->leader && world.agents_.back()->alive();
            Bitzkey& made_agent = *world.agents_.back();
            if (before_terrain) {
                made_agent.dna = convert_v3(made_agent.dna);
                for (Bitzkey::Young& young : made_agent.womb) young.dna = convert_v3(young.dna);
                made_agent.derive();
            }
            world.attach(made_agent);
        }
        if (before_terrain) {
            for (Simulation::Seed& seed : world.seeds_) seed.dna = convert_v3(seed.dna);
            for (Dna& dna : world.lineage_) dna = convert_v3(dna);
        }
        world.update_climate();
        world.index_cells();
        // What each knew as of its turn's start, which indexing the cells afresh would count again as things now stand.
        for (std::size_t index = 0; index < world.agents_.size(); ++index) {
            const json& agent = record.at("agents").at(index);
            world.agents_[index]->population = agent.at("population").get<int>();
            world.agents_[index]->cost_share = agent.at("cost_share").get<double>();
            world.agents_[index]->glut = agent.at("glut").get<double>();
            world.agents_[index]->guarded = agent.at("guarded").get<bool>();
        }
        if (untallied) {  // and then, as now, only the latest deaths kept whole, and only the killers still alive and the deadliest
            world.forget_old_deaths();
            world.death_tally_.let_go([&world](int identifier) {
                const Bitzkey* killer = world.find_agent(identifier);
                return killer && killer->alive();
            });
        }
        return simulation;
    } catch (const json::exception& error) {
        throw std::runtime_error(std::string("The world file is incomplete (") + error.what() + ").");
    }
}

void WorldFile::save(Simulation& simulation, const std::filesystem::path& path) {
    std::ofstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("couldn't write it");
    auto spill = path;
    spill += ".numbers";  // the numbers, on disk rather than in memory until the record is written
    try {
        write(simulation, file, &spill);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(spill, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove(spill, ignored);
    file.close();
    if (!file) throw std::runtime_error("couldn't write it all; is the disk full?");
}

std::unique_ptr<Simulation> WorldFile::load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("can't open it");
    std::string data(static_cast<std::size_t>(file.tellg()), '\0');  // read once, straight in
    file.seekg(0);
    if (!file.read(data.data(), static_cast<std::streamsize>(data.size()))) throw std::runtime_error("can't read it");
    return from_bytes(data);
}

}  // namespace bitzkey

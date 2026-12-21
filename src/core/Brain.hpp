#pragma once
// Per-animal neural network: what a Bitzkey senses, what it can do, and how it learns.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "core/Genome.hpp"
#include "core/PyRandom.hpp"

namespace bitzkey {

enum Sense : int {
    SenseHunger,           // 0..1
    SenseHealth,           // 0..1
    SenseGrassHere,        // 1 when grass lies on the animal's own cell
    SenseGrassSeen,        // 1 when grass is visible elsewhere
    SenseGrassCloseness,   // 1 next to the nearest visible grass, falling to 0 at the edge of sight
    SenseMateNear,         // 1 when a compatible, ready mate is adjacent
    SenseMateCloseness,    // 1 when a willing mate is adjacent, falling to 0 beyond sight
    SenseReadyToBreed,     // 1 when the animal's breeding cooldown has passed
    SensePreyNear,         // adjacent prey, 0..4 scaled to 0..1
    SensePreyFrailty,      // share of the frailest adjacent prey's health one blow would take
    SensePreyCloseness,    // 1 when prey is adjacent, falling to 0 beyond sight
    SensePreyPregnant,     // 1 when the nearest prey in sight carries young
    SenseThreatNear,       // adjacent hunters, 0..4 scaled to 0..1
    SenseThreatDanger,     // share of its own health the worst adjacent hunter's blow would take
    SenseThreatCloseness,  // 1 when a hunter is adjacent, falling to 0 beyond sight
    SenseKinNear,          // same-species animals within two cells, 0..3 scaled to 0..1
    SenseOthersNear,       // animals of other species within two cells, 0..3 scaled to 0..1
    SenseCarrionCloseness, // 1 when meat lies alongside, falling to 0 beyond sight (not grazers)
    SenseKillCloseness,    // 1 when a fresh kill it eats lies alongside, falling to 0 beyond sight (hunters only)
    SensePlantCloseness,   // 1 when a plant stands alongside, falling to 0 beyond sight
    SenseAssailantNear,    // 1 when the animal that just struck it is still alongside
    SenseCounterFrailty,   // share of that assailant's health one counterblow would take
    SenseRivalry,          // predators and omnivores: how overcrowded its territory is with rivals
    SenseHerdNear,         // herd-mates within two cells, 0..3 scaled to 0..1
    SenseHerdCloseness,    // 1 at the middle of its herd in range, falling to 0 at the range's edge
    SenseAlarm,            // 1 when a herd-mate close by was struck, or alerted it to a hunter, since it last acted
    SenseKillAlert,        // 1 when a pack-mate alerted it to a fresh kill, still there, since it last acted
    SenseHerdSuccess,      // 1 when it has just seen a herd-mate succeed (a kill), fading turn by turn
    SenseHerdFailure,      // 1 when it has just seen a herd-mate fail (die), fading turn by turn
    SenseClimateDiscomfort,  // how far the temperature here is from home, as it feels it: 0.5 a step, to 1 two or more
    SenseComfortCloseness,   // 1 where it feels at home or next to such a row, falling to 0 beyond sight
    SenseAge,              // 0 at birth, 1 at 400 turns or older
    // The time of year, as two hands of a clock a quarter of a year apart, so the year's turn is smooth:
    SenseTimeOfYearA,      // 1 at the start of the year, falling to 0 halfway through, and rising back to 1
    SenseTimeOfYearB,      // the same a quarter of a year later: 0 a quarter in, 1 three quarters in
    SenseLatitude,         // -1 at the top (north) edge of the map, 0 on the equator, 1 at the bottom (south) edge
    // How much warmer than home it is, in steps, 1 two or more too hot, -1 two or more too cold, part
    // way while the weather turns, as the zones' colours show:
    SenseWarmth,           // here
    SenseWarmthNorth,      // at the edge of its sight to the north, or the map's edge if nearer
    SenseWarmthSouth,      // and to the south
    SenseFoodRemembered,   // 1 just after it fed somewhere, fading as its memory lets the place go; 0 when forgotten
    SenseDangerRemembered, // 1 at the place it was last struck, while it remembers it, falling to 0 beyond sight
    SenseHomeFood,         // how well fed its home band is: plants per grazer, prey per predator, 1 at twice what breeding needs
    // Where the nearest row it would feel at home in lies, however far beyond sight:
    SenseHomeDirection,    // -1 to the north, 1 to the south, 0 at home or with no such row
    SenseHomeDistance,     // 0 at home, rising to 1 half the map's height away or with no such row
    SenseYoungNear,        // its own young, still infants, within its sight, 0..3 scaled to 0..1
    SenseSeaHere,          // 1 when it stands in the sea
    // A shore it can't cross, sea for a land animal or land for a sea animal: 1 when the next square that way is beyond
    // it, falling to 0 at the edge of its sight, and 0 with none in sight (and always, for the avian and amphibious):
    SenseShoreNorth,
    SenseShoreSouth,
    SenseShoreEast,
    SenseShoreWest,
    SenseStamina,          // 1 fresh, falling to 0 exhausted, when it can only rest
    SenseNight,            // 1 when it is night where it stands
    // An infant's nearest living parent within its sight: 1 beside it, falling to 0 at the edge of its sight, and 0 with
    // none in sight or grown; and which way it lies, -1 to 1, west to east and north to south:
    SenseParentCloseness,
    SenseParentEast,
    SenseParentSouth,
    // The calls it heard since it last chose, HEARD_SENSES for each of the five, the first call's first (see Heard):
    SenseHeardCall,
    SenseMemory = SenseHeardCall + 4 * 5,  // HEARD_SENSES * CALL_COUNT; then what its memory neurons held, -1..1 (see Memory)
    // Then its mental map (see Simulation's MapPlace): of the places it remembers, for this season, how good the best for
    // food was, 0..1, and which way it lies, -1 to 1, west to east and north to south, the nearest first among equals;
    // the same of the most dangerous; and of where it was most comfortable in the season to come.
    SenseMapFood = SenseMemory + 16,  // MEMORY_NEURONS
    SenseMapFoodEast,
    SenseMapFoodSouth,
    SenseMapDanger,
    SenseMapDangerEast,
    SenseMapDangerSouth,
    SenseMapComfort,
    SenseMapComfortEast,
    SenseMapComfortSouth,
    // Then those it knows (see Simulation's Acquaintance): of the nearest it knows within its sight, how close, 1 beside it
    // falling to 0 at the edge of its sight, how well it regards it, -1 to 1, and which way it lies; and whether the
    // loudest caller it heard is one it knows, 1 or 0, and how well it regards it.
    SenseKnownCloseness,
    SenseKnownRegard,
    SenseKnownEast,
    SenseKnownSouth,
    SenseCallerKnown,
    SenseCallerRegard,
    // How dangerous and how skilled it holds the nearest it knows, or that one's colour, each 0 to 1.
    SenseKnownDanger,
    SenseKnownSkill,
    // Then the oldest of its kind within its sight: its age, 0 newborn to 1 a year old or more; how close, 1 beside it
    // falling to 0 at the edge of its sight; and which way it lies. And how many willing students stand beside it.
    SenseElderAge,
    SenseElderCloseness,
    SenseElderEast,
    SenseElderSouth,
    SenseStudentNear,
    // Then what it carries: how full its load is, the share of it that is meat and that is fruit; and how close the
    // nearest pile of each lies, 1 beside it falling to 0 at the edge of its sight.
    SenseLoad,
    SenseMeatCarried,
    SenseFruitCarried,
    SenseMeatPileCloseness,
    SenseFruitPileCloseness,
    // Then materials and gear: the share of its load that is stone, bone and wood; how close the nearest pile of each
    // and of gear lies, and the nearest fire; whether that fire is its own or its herd's; what it wields and wears.
    SenseStoneCarried,
    SenseBoneCarried,
    SenseWoodCarried,
    SenseStonePileCloseness,
    SenseBonePileCloseness,
    SenseWoodPileCloseness,
    SenseGearPileCloseness,
    SenseFireCloseness,
    SenseFireFriendly,
    SenseWielding,
    SenseArmoured,
    SenseFoeSheltered,  // whether the prey or rival it would strike is at rest in a shelter, out of reach
    SenseShelterHere,  // how far built the shelter on its square is, 1 when finished
    SenseArableHere,  // whether its square is worked land
    SenseSeedCarried,  // whether it carries a seed
    SenseBoredom,  // how bored it is, 0..1
    SenseRoadHere,  // how far laid the road on its square is, 1 when finished
    SenseFertilizedHere,  // whether its square is worked land fed crushed bone
    SenseHideWorn,  // the hide it wears: 0 none, a third for a grazer's, two for an omnivore's, 1 for a predator's
    SenseRegarded,  // how well those who know it regard it, on average, -1 to 1
    SenseEnvy,  // how much better the best possessions it sees are than its own, 0 to 1
    SenseFighting,  // whether it is in a fight over a possession
    SenseFoeCloseness,  // how close the nearest foe it sees is, 1 beside it, 0 none in sight
    SenseCookingSmell,  // how close the nearest smell of cooking is, cooked food or a fire cooked on, 1 beside it, 0 none
    SenseFoodPlenty,
    SensePreyFlanked,  // its pack beside its prey, else its opponent in a fight, else a rival it would take from: a half each, to 1  // its food about it against its memory of it: 0.5 as remembered, toward 1 more, toward 0 less
    // Lands (see Simulation's LAND_SIZE): 1 in its own group's land; 1 in a land another group claims; which way the
    // nearest square of its own land lies, -1 to 1, west to east and north to south, 0 in it or with none; how close the
    // nearest trespasser in its land is, 1 beside it falling to 0 at the edge of its sight; and its group's wars, 1
    // clearly winning, -1 clearly losing.
    SenseOwnLand,
    SenseForeignLand,
    SenseOwnLandEast,
    SenseOwnLandSouth,
    SenseTrespasser,
    SenseWarStanding,
    // Marks of the victor: its own, and the best it sees on another, 0 none, a half the warrior's, 1 prestige.
    SenseMarked,
    SenseMarkSeen,
    // Its standout: of its own colour group (its species, with none) in sight, the one it esteems most, if any above
    // none: how much, 0..1, how close, 1 beside it falling to 0 at the edge of its sight, and which way, -1 to 1.
    SenseStandoutEsteem,
    SenseStandoutCloseness,
    SenseStandoutEast,
    SenseStandoutSouth,
    // Leadership, as recognised at the last count: whether it leads, and whether its standout does.
    SenseLeader,
    SenseStandoutLeads,
    // How loud its standout's call was, heard last turn, in sight or out of it: a voice it knows among the rest.
    SenseStandoutHeard,
    // Its rank as a leader, and its standout's, as a share of MAX_RANK: 0 for none, a chief's 1, a king's all.
    SenseRank,
    SenseStandoutRank,
    // What it thinks of the group whose land it stands in, -1 to 1; 0 in its own land, in none, or holding no view.
    SenseLandOwnerRegard,
    // Archery: the uses left in the bow it carries, a share of a new one's; and its skill at hitting, 0..1.
    SenseBow,
    SenseArchery,
    SenseMind,  // then its current temperament, mind and social traits, each 0..7 scaled to 0..1
};
enum Action : int { Eat, Forage, Browse, Uproot, Scavenge, Feast, Rest, Court, Breed, Hunt, Attack, Defend, Flee, Herd,
                    GoNorth, GoSouth, GoEast, GoWest, WalkNorth, WalkSouth, WalkEast, WalkWest, Revisit, FeedYoung, Teach,
                    TakeMeat, TakeFruit, DropMeat, DropFruit, EatPile, EatCarried,
                    TakeStone, TakeBone, TakeWood, DropStone, DropBone, DropWood, Dress, MakeBoneAxe, MakeBoneArmour, MakeClub, MakeWoodArmour, MakeStoneAxe, MakeBow, MakeWagon, TakeGear, DropWeapon, DropArmour, Cut, Dig, LightFire, FeedFire, Cook, Construct, EatSeed, PlantSeed, BuildRoad, EatMarrow, Fertilize, Skin, Demand, Steal, Give, Offer, Shoot, Practise, Tutor, Hitch, Unhitch, StoreFood, CraftArrows, Address, Learn, Confide, Challenge, Cache };
constexpr int ACTION_COUNT = 76;
// Alongside its action, every animal that thinks keeps silent or calls: the alert, to its herd, of a hunter (grazers)
// or a fresh kill (hunters) it sees, or one of five calls that mean only what its kind come to make of them, heard by
// all close enough. A brain values them as it values its actions, after them, and learns them the same way.
enum Call : int { Silent, AlertCall, FirstCall };  // the five calls from FirstCall on
constexpr int CALL_COUNT = 5;
constexpr int CALL_OPTIONS = FirstCall + CALL_COUNT;
// Memory: a brain carries MEMORY_NEURONS values from one choice to the next, each read back the next time as a sense
// (SenseMemory). Each turn, beside valuing its actions and calls, it gives each a gate, z = sigmoid of its output, and a
// value to write, c = tanh of its output, and the neuron becomes (1 - z) times what it held plus z times c: kept as it
// was (z near 0), overwritten (z near 1), or cleared (writing 0). Its gates read the top hidden layer, which reads what
// the memory held with everything else it senses. They learn back in time (Brain::learn_memory): how a lesson's error
// moves with what the memory held is carried back to the gates that wrote it, as many choices back as Memory steps.
constexpr int MEMORY_NEURONS = 16;  // 8 until 3.206
constexpr int MEMORY_GATES = ACTION_COUNT + CALL_OPTIONS;   // the first gate's output, then each neuron's in turn,
constexpr int MEMORY_VALUES = MEMORY_GATES + MEMORY_NEURONS;  // then the first value to write, and each neuron's
// Foresight: last of all its outputs, what a brain expects of its next turn, each by how much it will change, about -1 to 1.
// They read what its actions' values read, but are taught by what then came about, no reward needed (see FORESIGHT_LEARNING).
enum Foreseen : int { ForeseenHunger, ForeseenHealth, ForeseenStamina, ForeseenFood };
constexpr int FORESEEN = 4;
constexpr int FORESIGHT = MEMORY_VALUES + MEMORY_NEURONS;  // the first of them
// A call may run on: after a first sound (one of the five calls, not the alert), a second, and after that a third, each
// one of the same five sounds, so a call is one sound, two or three in order. Each place after the first is valued apart:
// stopping there, or each sound, so the brain weighs going on as it weighs the first sound against silence.
constexpr int MAX_SOUNDS = 3;
constexpr int SOUND_CHOICES = 1 + CALL_COUNT;  // stopping, then the five sounds
constexpr int MORE_SOUNDS = FORESIGHT + FORESEEN;  // the second place's stopping and sounds, then the third's
// Foresight of the outside: last of all its outputs, what a brain expects to sense next turn of each thing about it it
// senses from afar, each as that sense's level, 0..1: the nearest hunter, prey, meat, and so on through every thing
// outside it, so anything may come to be named. They are taught by what it then senses, no reward needed (see
// OUTSIDE_FORESIGHT), so a call it heard may come to tell of what it has yet to see. New things go at the end.
enum Outside : int { OutsideThreat, OutsidePrey, OutsideCarrion };
constexpr int OUTSIDE_SEEN = 21;
constexpr std::array<int, OUTSIDE_SEEN> OUTSIDE_SENSES = {
    SenseThreatCloseness, SensePreyCloseness, SenseCarrionCloseness, SenseKillCloseness, SenseGrassCloseness,
    SensePlantCloseness, SenseMateCloseness, SenseHerdCloseness, SenseParentCloseness, SenseKnownCloseness,
    SenseElderCloseness, SenseFoeCloseness, SenseStandoutCloseness, SenseMeatPileCloseness, SenseFruitPileCloseness,
    SenseStonePileCloseness, SenseBonePileCloseness, SenseWoodPileCloseness, SenseGearPileCloseness, SenseFireCloseness,
    SenseComfortCloseness};
constexpr int OUTSIDE = MORE_SOUNDS + (MAX_SOUNDS - 1) * SOUND_CHOICES;  // the first of them
// Which kind of thing each outside thing is, for an animal's focus (see FOCUS and Simulation's FOCUS_DIM): threat and foe
// danger (0); prey, carrion, kill, grass, plant and the food piles food (1); mate, herd, parent, known, elder and standout
// company (2); stone, bone, wood, gear, fire and comfort things (3).
constexpr std::array<int, OUTSIDE_SEEN> FOCUS_OF = {0, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 0, 2, 1, 1, 3, 3, 3, 3, 3, 3};
// Wishes: last of all its outputs, what a caller expects to gain were one who heard its call then to do each of these:
// come nearer to it, go further off, flee, rest, eat, trade (give or offer) or fight. Each is taught, when its call is
// heard, by how the caller's own turn went against what it expected, for each of these its hearers then did (see
// WISH_LEARNING); so which deeds of others it wants is learnt, not given. The one it values most as it calls is its
// intent, and the call is taught the more the more of its hearers did that (see INTENT).
// And (the user's design, 3.267): breed with it (come near), attack what it points at, feed it, defend it, build.
enum Wish : int { WishNear, WishAway, WishFlee, WishRest, WishEat, WishTrade, WishFight, WishBreed, WishAttackThat, WishFeed, WishDefend, WishBuild };
constexpr int WISHES = 12;
constexpr int WISH = OUTSIDE + OUTSIDE_SEEN;  // the first of them
// Pointing: last of all its outputs, how a caller values pointing, as it calls, at each thing it foresees of the outside,
// the same 21 in the same order. It points at one by their odds, as it picks a sound; each is taught by how much less
// surprised by that thing its hearers then were (see POINTING), so what it points at, and when, is learnt, not given.
constexpr int POINT = WISH + WISHES;  // the first of them
// Attention: last of all its outputs, how it values turning its attention to the loudest caller it hears (or, hearing
// none, the nearest it sees pointing), and how it values not. Only one that attended sees that one's finger next turn,
// and while it attends its own sight of the outside is dimmed (see ATTENTION); so whether to attend is learnt.
enum AttendOutput : int { AttendYes, AttendNo };
constexpr int ATTEND_OPTIONS = 2;
constexpr int AttendForced = ATTEND_OPTIONS;  // not an output: turned to one it knows, unbidden (see KNOWN_ATTEND), so untaught
constexpr int ATTEND = POINT + OUTSIDE_SEEN;  // the first of them
// Pointing at one animal (names, the user's design): last of all its outputs, how a caller values pointing, as it
// calls, at one animal in its sight rather than a kind of thing: the nearest it holds a name for, else the nearest of
// its kind. That point is numbered PointOne, after the 21 things.
constexpr int POINT_ONE = ATTEND + ATTEND_OPTIONS;
constexpr int PointOne = OUTSIDE_SEEN;
// And pointing at itself (deed-words, the user's design): what it is doing as it calls. Numbered PointSelf.
constexpr int POINT_SELF = POINT_ONE + 1;
constexpr int PointSelf = OUTSIDE_SEEN + 1;
constexpr int point_output(int point) { return point == PointOne ? POINT_ONE : point == PointSelf ? POINT_SELF : POINT + point; }
// A second word (the user's design, see Simulation's CALL_WORDS): after its first word a call may go on to a second, a
// first sound and up to two more, in places four to six, each valued apart: stopping there, or each of the five sounds.
constexpr int SECOND_WORD = POINT_SELF + 1;
constexpr int word2_output(int place, int sound) { return SECOND_WORD + place * SOUND_CHOICES + 1 + sound; }  // place 0..2
// Messages (the user's design): after its words, a call may go on, unit by unit, all in the one turn: each unit one of the
// five sounds, or a word it holds said whole (its thing-word for what it points at, its deed-word for what it does, its
// name for the one it points at, its concept-word for what is on its mind), or stopping. Each is chosen by the same
// brain, sensing what it has said so far, so what comes next may hang on what came before (see Simulation's MESSAGE_UNITS).
enum Unit : int { UnitStop, UnitSound, UnitThing = UnitSound + 5, UnitDeed, UnitName, UnitConcept, UNIT_CHOICES };
constexpr int UNIT_KINDS = UNIT_CHOICES - 1;  // as sensed, said or heard: the five sounds, then the four kinds of word
constexpr int MAX_UNITS = 4;
constexpr int MESSAGE_UNIT = SECOND_WORD + MAX_SOUNDS * SOUND_CHOICES;  // the first of them: stopping, then each unit
constexpr int unit_output(int unit) { return MESSAGE_UNIT + unit; }
// Volume (the user's design): last of all its outputs, how it values saying its call in a whisper (heard by none but
// itself), spoken (heard by those beside it) or shouted (by all in its call's reach, and by hunters listening). A
// scream, as loud as a shout, is not chosen: it comes unbidden, crying out in fear or pain (see Simulation's VOLUME).
enum Volume : int { Whisper, Speak, Shout, Scream };
constexpr int VOLUME_CHOICES = 3;  // whisper, speak, shout
constexpr int VOLUME_OUTPUT = MESSAGE_UNIT + UNIT_CHOICES;  // the first of them
// The self-model (the user's milestone): last of all its outputs, what a brain foresees of itself and of another, each
// taught by what then came, no reward needed, as its foresight is (see Simulation's SELF_FORESIGHT):
// - its own choice this turn, the action it will in the end take, instincts, whims and all, as the bits of its number
//   (as imagining codes it), each -1 to 1;
constexpr int OWN_CHOICE = VOLUME_OUTPUT + VOLUME_CHOICES;
// - how surprised it will be by what comes of its choice, 0 foreseen exactly to 1 (see CERTAINTY_TRUST);
constexpr int UNSURE_OUTPUT = OWN_CHOICE + 7;  // IMAGINED_BITS
// - the choice this turn of the nearest it knows in its sight, likewise (see OTHER_FORESIGHT);
constexpr int OTHER_CHOICE = UNSURE_OUTPUT + 1;
// - where to turn its focus, one of four kinds of thing about it, valued as its actions are, the others sensed dimmer
//   next turn (see FOCUS_DIM);
enum Focus : int { FocusDanger, FocusFood, FocusCompany, FocusThings };
constexpr int FOCUS_KINDS = 4;
constexpr int FOCUS = OTHER_CHOICE + 7;
// - and its focus as it models it: which of the four it is turning to, 0 to 1 each, its only knowing of its focus (an
//   attention schema: it has no sense of its focus but this, last turn's, see FOCUS_DIM).
constexpr int SCHEMA = FOCUS + FOCUS_KINDS;
// - and the focus this turn of the one whose gaze it sees (see SenseGaze), as it foresees it, 0 to 1 each (see Simulation's
//   OTHER_FOCUS_FORESIGHT): another's attention modelled as its own is.
constexpr int OTHER_FOCUS = SCHEMA + FOCUS_KINDS;
// - and whether to hold its focus against capture this turn, at a cost, or let it go, valued as its actions are and
//   taught by how its turn went (see Simulation's CAPTURE_RATE, HOLD_COST).
enum HoldOutput : int { HoldOn, HoldLet };
constexpr int HOLD_OPTIONS = 2;
constexpr int HOLD = OTHER_FOCUS + FOCUS_KINDS;
constexpr int OUTPUT_COUNT = HOLD + HOLD_OPTIONS;
// The output valuing, at `place` (1 the second sound, 2 the third), stopping (sound -1) or a sound 0..4.
constexpr int sound_output(int place, int sound) { return MORE_SOUNDS + (place - 1) * SOUND_CHOICES + 1 + sound; }
// Whether an output values a second or third sound (not stopping): a new brain holds back from them as from calling.
constexpr bool later_sound(int output) {
    return (output >= MORE_SOUNDS && output < OUTSIDE && (output - MORE_SOUNDS) % SOUND_CHOICES != 0) ||
           (output >= SECOND_WORD && output < MESSAGE_UNIT && (output - SECOND_WORD) % SOUND_CHOICES != 0) ||  // and a second word's
           (output > MESSAGE_UNIT && output < VOLUME_OUTPUT);  // and a message's units
}
using Foresight = std::array<double, FORESEEN>;
static_assert(SenseMapFood == SenseMemory + MEMORY_NEURONS);
constexpr int MAX_MEMORY_STEPS = 4;  // the furthest back Memory steps may reach
using Held = std::array<double, MEMORY_NEURONS>;  // what memory neurons hold
// What it senses of each call it heard, of the loudest who made it: how loud, 1 from beside it, falling to 0 at the
// call's reach (the larger the caller, the further it carries); which way it lay, -1 to 1, west to east and north to
// south; and whether it was of its own species, 1 or 0. All 0 for a call it didn't hear.
enum Heard : int { HeardLoudness, HeardEast, HeardSouth, HeardKin };
constexpr int HEARD_SENSES = 4;
static_assert(SenseMemory == SenseHeardCall + HEARD_SENSES * CALL_COUNT);
constexpr int heard_sense(int call, int heard) { return SenseHeardCall + HEARD_SENSES * (call - FirstCall) + heard; }
constexpr int call_output(int call) { return ACTION_COUNT + call; }  // the output valuing a call (or silence)
constexpr std::array<std::string_view, ACTION_COUNT> ACTIONS = {
    "eat", "forage", "browse", "uproot", "scavenge", "feast", "rest", "court", "breed", "hunt", "attack", "defend",
    "flee", "herd", "go_north", "go_south", "go_east", "go_west", "walk_north", "walk_south", "walk_east", "walk_west",
    "revisit", "feed_young", "teach", "take_meat", "take_fruit", "drop_meat", "drop_fruit", "eat_pile", "eat_carried",
    "take_stone", "take_bone", "take_wood", "drop_stone", "drop_bone", "drop_wood", "dress", "make_bone_axe", "make_bone_armour", "make_club", "make_wood_armour", "make_stone_axe", "make_bow", "make_wagon", "take_gear", "drop_weapon", "drop_armour", "cut", "dig", "light_fire", "feed_fire", "cook", "construct", "eat_seed", "plant_seed", "build_road", "eat_marrow", "fertilize", "skin", "demand", "steal", "give", "offer", "shoot", "practise", "tutor", "hitch", "unhitch", "store_food", "craft_arrows", "address", "learn", "confide", "challenge", "cache"};
// A brain's outputs by name: its actions, then silence and the calls, then its memory's gates and values to write, then what it
// foresees, then a call's later sounds, then what it foresees of the outside, then its wishes of its hearers.
constexpr std::array<std::string_view, OUTPUT_COUNT> OUTPUTS = [] {
    std::array<std::string_view, OUTPUT_COUNT> names{};
    for (int action = 0; action < ACTION_COUNT; ++action) names[action] = ACTIONS[action];
    constexpr std::array<std::string_view, CALL_OPTIONS> calls = {"silent", "alert", "call_1", "call_2", "call_3", "call_4", "call_5"};
    for (int call = 0; call < CALL_OPTIONS; ++call) names[call_output(call)] = calls[call];
    constexpr std::array<std::string_view, 2 * MEMORY_NEURONS> memory = {
        "memory_gate_1", "memory_gate_2", "memory_gate_3", "memory_gate_4", "memory_gate_5", "memory_gate_6", "memory_gate_7", "memory_gate_8", "memory_gate_9", "memory_gate_10", "memory_gate_11", "memory_gate_12", "memory_gate_13", "memory_gate_14", "memory_gate_15", "memory_gate_16",
        "memory_value_1", "memory_value_2", "memory_value_3", "memory_value_4", "memory_value_5", "memory_value_6", "memory_value_7", "memory_value_8", "memory_value_9", "memory_value_10", "memory_value_11", "memory_value_12", "memory_value_13", "memory_value_14", "memory_value_15", "memory_value_16"};
    for (int output = 0; output < 2 * MEMORY_NEURONS; ++output) names[MEMORY_GATES + output] = memory[output];
    constexpr std::array<std::string_view, FORESEEN> foreseen = {"foresee_hunger", "foresee_health", "foresee_stamina", "foresee_food"};
    for (int output = 0; output < FORESEEN; ++output) names[FORESIGHT + output] = foreseen[output];
    constexpr std::array<std::string_view, (MAX_SOUNDS - 1) * SOUND_CHOICES> more = {
        "second_stop", "second_call_1", "second_call_2", "second_call_3", "second_call_4", "second_call_5",
        "third_stop", "third_call_1", "third_call_2", "third_call_3", "third_call_4", "third_call_5"};
    for (int output = 0; output < (MAX_SOUNDS - 1) * SOUND_CHOICES; ++output) names[MORE_SOUNDS + output] = more[output];
    constexpr std::array<std::string_view, OUTSIDE_SEEN> outside = {
        "foresee_threat", "foresee_prey", "foresee_carrion", "foresee_kill", "foresee_grass", "foresee_plant", "foresee_mate",
        "foresee_herd", "foresee_parent", "foresee_known", "foresee_elder", "foresee_foe", "foresee_standout",
        "foresee_meat_pile", "foresee_fruit_pile", "foresee_stone_pile", "foresee_bone_pile", "foresee_wood_pile",
        "foresee_gear_pile", "foresee_fire", "foresee_comfort"};
    for (int output = 0; output < OUTSIDE_SEEN; ++output) names[OUTSIDE + output] = outside[output];
    constexpr std::array<std::string_view, WISHES> wishes = {"wish_near", "wish_away", "wish_flee", "wish_rest", "wish_eat", "wish_trade", "wish_fight",
                                                              "wish_breed", "wish_attack_that", "wish_feed", "wish_defend", "wish_build"};
    for (int output = 0; output < WISHES; ++output) names[WISH + output] = wishes[output];
    constexpr std::array<std::string_view, OUTSIDE_SEEN> points = {
        "point_threat", "point_prey", "point_carrion", "point_kill", "point_grass", "point_plant", "point_mate",
        "point_herd", "point_parent", "point_known", "point_elder", "point_foe", "point_standout",
        "point_meat_pile", "point_fruit_pile", "point_stone_pile", "point_bone_pile", "point_wood_pile",
        "point_gear_pile", "point_fire", "point_comfort"};
    for (int output = 0; output < OUTSIDE_SEEN; ++output) names[POINT + output] = points[output];
    names[ATTEND + AttendYes] = "attend";
    names[ATTEND + AttendNo] = "ignore";
    names[POINT_ONE] = "point_one";
    names[POINT_SELF] = "point_self";
    constexpr std::array<std::string_view, MAX_SOUNDS * SOUND_CHOICES> second = {"fourth_stop", "fourth_call_1", "fourth_call_2", "fourth_call_3", "fourth_call_4", "fourth_call_5", "fifth_stop", "fifth_call_1", "fifth_call_2", "fifth_call_3", "fifth_call_4", "fifth_call_5", "sixth_stop", "sixth_call_1", "sixth_call_2", "sixth_call_3", "sixth_call_4", "sixth_call_5"};
    for (int output = 0; output < MAX_SOUNDS * SOUND_CHOICES; ++output) names[SECOND_WORD + output] = second[output];
    constexpr std::array<std::string_view, UNIT_CHOICES> units = {"unit_stop", "unit_sound_1", "unit_sound_2", "unit_sound_3", "unit_sound_4", "unit_sound_5", "unit_thing_word", "unit_deed_word", "unit_name", "unit_concept_word"};
    for (int unit = 0; unit < UNIT_CHOICES; ++unit) names[unit_output(unit)] = units[unit];
    constexpr std::array<std::string_view, VOLUME_CHOICES> volumes = {"volume_whisper", "volume_speak", "volume_shout"};
    for (int volume = 0; volume < VOLUME_CHOICES; ++volume) names[VOLUME_OUTPUT + volume] = volumes[volume];
    constexpr std::array<std::string_view, 7> own = {"own_choice_1", "own_choice_2", "own_choice_3", "own_choice_4", "own_choice_5", "own_choice_6", "own_choice_7"};
    constexpr std::array<std::string_view, 7> other = {"other_choice_1", "other_choice_2", "other_choice_3", "other_choice_4", "other_choice_5", "other_choice_6", "other_choice_7"};
    for (int bit = 0; bit < 7; ++bit) {
        names[OWN_CHOICE + bit] = own[bit];
        names[OTHER_CHOICE + bit] = other[bit];
    }
    names[UNSURE_OUTPUT] = "foresee_surprise";
    constexpr std::array<std::string_view, FOCUS_KINDS> focus = {"focus_danger", "focus_food", "focus_company", "focus_things"};
    constexpr std::array<std::string_view, FOCUS_KINDS> schema = {"schema_danger", "schema_food", "schema_company", "schema_things"};
    constexpr std::array<std::string_view, FOCUS_KINDS> other_focus = {"other_focus_danger", "other_focus_food", "other_focus_company", "other_focus_things"};
    for (int kind = 0; kind < FOCUS_KINDS; ++kind) {
        names[FOCUS + kind] = focus[kind];
        names[SCHEMA + kind] = schema[kind];
        names[OTHER_FOCUS + kind] = other_focus[kind];
    }
    names[HOLD + HoldOn] = "hold_focus";
    names[HOLD + HoldLet] = "let_focus_go";
    return names;
}();
constexpr int SenseInborn = SenseMind + TEMPERAMENT_COUNT;  // then its dot's and social background's traits, as born, 0..1
constexpr int SenseBody = SenseInborn + TEMPERAMENT_COUNT;  // then its ring's traits, 0..1 (species 0 plant to 1 predator)
constexpr int SenseHomeTemperature = SenseBody + BODY_TRAIT_COUNT;  // then its climate genes: home 0 hot to 1 very cold,
constexpr int SenseHeatTolerance = SenseHomeTemperature + 1;        // and the tolerance flags, 0 or 1
constexpr int SenseColdTolerance = SenseHeatTolerance + 1;
constexpr int SenseSwims = SenseColdTolerance + 1;  // then its terrain: whether it may go into the sea, 0 or 1,
constexpr int SenseWalks = SenseSwims + 1;          // onto the land,
constexpr int SenseFlies = SenseWalks + 1;          // and whether it flies
constexpr int SenseNocturnal = SenseFlies + 1;     // then its activity gene: 1 nocturnal, 0 diurnal
// Then the call of the loudest it heard, sound by sound: for each place, first to third, 1 for the sound made there, 0
// for the others and for a place the call didn't reach, so a listener may hear the order the sounds came in.
constexpr int SenseUtterance = SenseNocturnal + 1;
constexpr int utterance_sense(int place, int sound) { return SenseUtterance + CALL_COUNT * place + sound; }
// Then the tag every call carries, read by all who hear it, of the same loudest caller (all 0 when it heard none): how
// alike each of the caller's three colours (ring, dot, social background) is to its own, 1 the same; each of those
// colours as red, green and blue; and its pitch, harshness and urgency, each 0 to 1 (see Simulation's call_tag).
enum VoiceSense : int {
    VoiceRingLikeness, VoiceDotLikeness, VoiceSocialLikeness, VoiceRingRed, VoiceRingGreen, VoiceRingBlue, VoiceDotRed,
    VoiceDotGreen, VoiceDotBlue, VoiceSocialRed, VoiceSocialGreen, VoiceSocialBlue, VoicePitch, VoiceHarshness, VoiceUrgency
};
constexpr int VOICE_SENSES = 15;
constexpr int SenseVoice = SenseUtterance + MAX_SOUNDS * CALL_COUNT;
constexpr int voice_sense(int part) { return SenseVoice + part; }
// Then the loudest caller's pointing finger (see POINTING): 1 when it pointed at something as it called, and how close the
// thing it pointed at is to the hearer itself, as the hearer senses that kind of thing, 1 beside it falling to 0 at the
// edge of its sight, 0 when it can't see one: where to look, but not what it is. Only one attending to that caller
// sees its finger (see ATTENTION). Then whether it attends to someone this turn, 1 or 0; and how close the nearest it
// sees pointing is, 1 beside it falling to 0 at the edge of its sight, heard or not, so a point seen may draw it to listen;
// and whether one in its sight attends to it, 1 or 0 (see WATCHED_REPEAT); and whether the call it heard was one
// addressed to it alone, spoken from beside it (see Simulation's Address), 1 or 0.
enum PointSense : int { PointedAny, PointedCloseness, Attending, SeesPointing, Watched, Addressed };
constexpr int POINT_SENSES = 6;
constexpr int SensePointed = SenseVoice + VOICE_SENSES;
// Imagining: last of all its senses, the action it pictures itself taking, a -1 or 1 for each bit of its number, or all 0
// when it pictures nothing, as when it values its actions. Only its foresight is taught with them set.
// Then its goal (see Simulation's GOAL_JOY): 1 while it holds one; its urgency, 0..1; how close what it seeks is, 0 out
// of sight or for a deed; for an animal sought, how it regards it, -1..1, and 1 for family; 1 if it is a desire (see
// Simulation's DESIRE), not a need's; which way it lies, east and south, -1..1, where it was last seen (see PLACE_MEMORY),
// 0 when not known; how deep in a chain of steps it seeks (see OPENS_RATE), 0 for the goal itself, toward 1 the deeper;
// 1 while its goal is shut to it, stuck (see HELPED_JOY); 1 if it is a step of its project, or its leader's instruction
// (see PROJECT_PULL, INSTRUCTED_PULL); 1 if it is a vendetta, an enemy sought (see VENDETTA); which need it serves, one
// for each; then what it seeks: one of the outside things, one for each; 1 for an animal; or a deed, one for each.
enum GoalSense : int { Goal, GoalUrgency, GoalCloseness, GoalOneRegard, GoalOneFamily, GoalDesire, GoalEast, GoalSouth, GoalDepth, GoalStuck, GoalProject, GoalInstructed, GoalEnemy, GoalNeed };
constexpr int GOAL_NEEDS = 6;
constexpr int GoalThing = GoalNeed + GOAL_NEEDS;
constexpr int GoalOne = GoalThing + OUTSIDE_SEEN;
constexpr int GoalDeed = GoalOne + 1;
constexpr int GOAL_SENSES = GoalDeed + ACTION_COUNT;
constexpr int SenseGoal = SensePointed + POINT_SENSES;
// Then a word it holds in its lexicon, heard (see Simulation's LEXICON_SIZE): 1 when the loudest call it heard is one, and
// its own closeness to the thing that word means, as it sees it.
enum LexiconSense : int { Meant, MeantCloseness };
constexpr int LEXICON_SENSES = 2;
// Then its project (see Simulation's PROJECT_PULL): 1 its own, a half a plan confided to it; 1 if it moved the way it
// wants within the day; which way its site lies, east and south, -1..1; what it is about, one each for a site, a group,
// its kin, itself and a concept; and 1 to raise its aim, -1 to lower it.
enum PlanSense : int { PlanHeld, PlanProgressing, PlanEast, PlanSouth, PlanSite, PlanGroup, PlanKin, PlanSelf, PlanConcept, PlanRaise };
constexpr int PLAN_SENSES = 10;
constexpr int SensePlan = SenseGoal + GOAL_SENSES;
constexpr int SenseMeant = SensePlan + PLAN_SENSES;
// Then a name it holds, heard (see Simulation's NAMES_SIZE): 1 when the loudest call it heard is one; how close the one
// so named is, 0 out of sight; how it regards that one, -1 to 1; and 1 when the name is its own.
enum NameSense : int { Named, NamedCloseness, NamedRegard, NamedMe };
constexpr int NAME_SENSES = 4;
constexpr int SenseNamed = SenseMeant + LEXICON_SENSES;
// Then a deed-word it holds, heard (see Simulation's DEEDS_SIZE): 1 for the deed it means, one sense for each action.
constexpr int SenseMeantDeed = SenseNamed + NAME_SENSES;
// Then the second word of the loudest call heard, sound by sound, as the first (see CALL_WORDS): places four to six.
constexpr int SenseUtterance2 = SenseMeantDeed + ACTION_COUNT;
constexpr int utterance2_sense(int place, int sound) { return SenseUtterance2 + CALL_COUNT * place + sound; }
constexpr int SenseImagined = SenseUtterance2 + MAX_SOUNDS * CALL_COUNT;
constexpr int IMAGINED_BITS = 7;  // enough to number every action (65 since archery)
static_assert(ACTION_COUNT <= 1 << IMAGINED_BITS);
// A call (or silence) pictured is numbered after the actions, so foresight may learn what follows a call too.
constexpr int imagined_call(int call) { return ACTION_COUNT + call; }
static_assert(ACTION_COUNT + CALL_OPTIONS <= 1 << IMAGINED_BITS);
// Then a message's units (see MESSAGE_UNITS): what it has said so far as it chooses the next, place by place, each the
// unit said there, 1, of the five sounds and the four kinds of word; and, the same way, the units of the loudest call it
// heard, each the sound it began with and, for a word it holds, which kind of word it knows it as.
constexpr int SenseSaid = SenseImagined + IMAGINED_BITS;
constexpr int said_sense(int place, int kind) { return SenseSaid + UNIT_KINDS * place + kind; }  // kind 0..8, the unit less one
constexpr int SenseHeardUnit = SenseSaid + MAX_UNITS * UNIT_KINDS;
constexpr int heard_unit_sense(int place, int kind) { return SenseHeardUnit + UNIT_KINDS * place + kind; }
// Then a wish-word it holds, heard (see Simulation's WISH_WORDS): for each wish, how surely the call heard is the one it
// would say itself for that wish; what it would mean by it, which another may not.
constexpr int SenseHeardWish = SenseHeardUnit + MAX_UNITS * UNIT_KINDS;
// Then the self-model (see Simulation's SELF_FORESIGHT): its agency, how much better its own deed pictured foresaw what
// came than nothing pictured, -1 to 1, 0 unknown (see AGENCY); how surprised it was by its last turn and how surprised it
// foresaw it would be, each 0 to 1 (see CERTAINTY_TRUST); and its attention schema's last foresight of its focus, one for
// each kind of thing (see FOCUS_DIM; its focus itself is sensed since 3.296.0, see SenseOwnFocus).
constexpr int SenseAgency = SenseHeardWish + WISHES;
constexpr int SenseSurprised = SenseAgency + 1;
constexpr int SenseUnsure = SenseSurprised + 1;
constexpr int SenseSchema = SenseUnsure + 1;
// Then the raw gear (see Simulation's GEAR_SENSE, 1 only, else 0): its own weapon and armour, and the weapon, armour and
// hide of the one beside it it could demand or steal from, each on the game's own scale (a stone axe 1, another weapon a
// half; armour 1; a hide a third a step), never weighed against each other: any comparing is the brain's own.
constexpr int SenseMyWeapon = SenseSchema + FOCUS_KINDS;
constexpr int SenseMyArmour = SenseMyWeapon + 1;
constexpr int SenseTheirWeapon = SenseMyArmour + 1;
constexpr int SenseTheirArmour = SenseTheirWeapon + 1;
constexpr int SenseTheirHide = SenseTheirArmour + 1;
// Then two records of itself (the user's design, a self it can know): how often it has done what it last said it
// wished (see PROMISE_TURNS), and how often it has won the fights it was in (see FIGHT_DEFEAT), each fading 0 to 1 from
// a half at birth.
constexpr int SenseWordKept = SenseTheirHide + 1;
constexpr int SenseFightsWon = SenseWordKept + 1;
// Then gaze, body language (see Simulation's GAZE_SENSE): the kind of thing the nearest animal in its sight had its
// focus on last turn, 1 for that kind, and whether that focus was on it, 0 or 1.
constexpr int SenseGaze = SenseFightsWon + 1;
constexpr int SenseGazedAt = SenseGaze + FOCUS_KINDS;
constexpr int SenseCacheWatched = SenseGazedAt + 1;  // seen as it last cached (see CACHE_SPOIL)
constexpr int SenseStartle = SenseCacheWatched + 1;  // a sudden snap nearby, and from where (see STARTLE_RATE)
constexpr int SenseSurge = SenseStartle + 3;  // the surge after a turn far better than foreseen, fading (see SURGE_THRESHOLD)
// Then its own focus as it holds it (see FOCUS_DIM), 1 for the kind it turned to, held across turns its brain was idle;
// and how long it has held it, held / (held + FOCUS_HELD_SCALE) turns, rising without limit as tiring does (see
// FOCUS_BOREDOM). Bare facts of its attention, for the schema to foresee its moves from.
constexpr int SenseOwnFocus = SenseSurge + 1;
constexpr int SenseFocusHeld = SenseOwnFocus + FOCUS_KINDS;
constexpr double FOCUS_HELD_SCALE = 20.0;
constexpr int INPUT_SIZE = SenseFocusHeld + 1;
// The senses as a brain reads them: each that runs 0..1 centred, read as -1..1, so that a lesson moves a neuron's weights
// both ways (senses never below 0 push all its weights the same way, lesson after lesson, until the neuron jams at its
// limit, the same whatever it senses, and learns no more); those already running -1..1 read as they are.
constexpr bool signed_sense(int sense) {
    return sense == SenseLatitude || sense == SenseWarmth || sense == SenseWarmthNorth || sense == SenseWarmthSouth ||
           sense == SenseHomeDirection || sense == SenseParentEast || sense == SenseParentSouth ||
           (sense >= SenseHeardCall && sense < SenseMemory &&
            ((sense - SenseHeardCall) % HEARD_SENSES == HeardEast || (sense - SenseHeardCall) % HEARD_SENSES == HeardSouth)) ||
           (sense >= SenseMemory && sense < SenseMapFood) || sense == SenseMapFoodEast || sense == SenseMapFoodSouth ||
           sense == SenseMapDangerEast || sense == SenseMapDangerSouth || sense == SenseMapComfortEast || sense == SenseMapComfortSouth ||
           sense == SenseKnownRegard || sense == SenseKnownEast || sense == SenseKnownSouth || sense == SenseCallerRegard ||
           sense == SenseElderEast || sense == SenseElderSouth || sense == SenseOwnLandEast || sense == SenseOwnLandSouth ||
           sense == SenseWarStanding || sense == SenseStandoutEast || sense == SenseStandoutSouth || sense == SenseLandOwnerRegard || sense == SenseNamed + NamedRegard || sense == SenseGoal + GoalOneRegard || sense == SenseGoal + GoalEast || sense == SenseGoal + GoalSouth || sense == SensePlan + PlanEast || sense == SensePlan + PlanSouth || sense == SensePlan + PlanRaise || (sense >= SenseImagined && sense < SenseImagined + IMAGINED_BITS) || sense == SenseAgency;
}
constexpr std::array<std::string_view, INPUT_SIZE> SENSES = {
    "hunger", "health", "grass_here", "grass_seen", "grass_closeness", "mate_near", "mate_closeness",
    "ready_to_breed", "prey_near", "prey_frailty", "prey_closeness", "prey_pregnant", "threat_near", "threat_danger",
    "threat_closeness", "kin_near", "others_near", "carrion_closeness", "kill_closeness", "plant_closeness",
    "assailant_near", "counter_frailty", "rivalry", "herd_near", "herd_closeness", "alarm", "kill_alert", "herd_success", "herd_failure",
    "climate_discomfort", "comfort_closeness", "age", "time_of_year_a", "time_of_year_b", "latitude", "warmth",
    "warmth_north", "warmth_south", "food_remembered", "danger_remembered", "home_food", "home_direction", "home_distance", "young_near",
    "sea_here", "shore_north", "shore_south", "shore_east", "shore_west", "stamina", "night", "parent_closeness", "parent_east", "parent_south",
    "heard_call_1", "heard_call_1_east", "heard_call_1_south", "heard_call_1_kin",
    "heard_call_2", "heard_call_2_east", "heard_call_2_south", "heard_call_2_kin",
    "heard_call_3", "heard_call_3_east", "heard_call_3_south", "heard_call_3_kin",
    "heard_call_4", "heard_call_4_east", "heard_call_4_south", "heard_call_4_kin",
    "heard_call_5", "heard_call_5_east", "heard_call_5_south", "heard_call_5_kin",
    "memory_1", "memory_2", "memory_3", "memory_4", "memory_5", "memory_6", "memory_7", "memory_8", "memory_9", "memory_10", "memory_11", "memory_12", "memory_13", "memory_14", "memory_15", "memory_16",
    "map_food", "map_food_east", "map_food_south", "map_danger", "map_danger_east", "map_danger_south",
    "map_comfort", "map_comfort_east", "map_comfort_south",
    "known_closeness", "known_regard", "known_east", "known_south", "caller_known", "caller_regard", "known_danger", "known_skill",
    "elder_age", "elder_closeness", "elder_east", "elder_south", "student_near",
    "load", "meat_carried", "fruit_carried", "meat_pile_closeness", "fruit_pile_closeness",
    "stone_carried", "bone_carried", "wood_carried", "stone_pile_closeness", "bone_pile_closeness", "wood_pile_closeness", "gear_pile_closeness", "fire_closeness", "fire_friendly", "wielding", "armoured", "foe_sheltered", "shelter_here", "arable_here", "seed_carried", "boredom", "road_here", "fertilized_here", "hide_worn", "regarded", "envy", "fighting", "foe_closeness", "cooking_smell", "food_plenty", "prey_flanked", "own_land", "foreign_land", "own_land_east", "own_land_south", "trespasser", "war_standing", "marked", "mark_seen", "standout_esteem", "standout_closeness", "standout_east", "standout_south", "leader", "standout_leads", "standout_heard", "rank", "standout_rank", "land_owner_regard", "bow_carried", "archery", "aggression", "libido", "curiosity",
    "fear", "appetite", "patience", "intellect", "memory", "resilience", "moodiness", "sociability", "empathy",
    "tolerance", "loyalty", "dominance", "trust", "kinship", "inborn_aggression", "inborn_libido", "inborn_curiosity",
    "inborn_fear", "inborn_appetite", "inborn_patience", "inborn_intellect", "inborn_memory", "inborn_resilience",
    "inborn_moodiness", "inborn_sociability", "inborn_empathy", "inborn_tolerance", "inborn_loyalty",
    "inborn_dominance", "inborn_trust", "inborn_kinship", "species", "size", "strength",
    "armour", "weapons", "speed", "sight", "fertility", "litter", "carrion", "home_temperature",
    "heat_tolerance", "cold_tolerance", "swims", "walks", "flies", "nocturnal",
    "heard_first_1", "heard_first_2", "heard_first_3", "heard_first_4", "heard_first_5",
    "heard_second_1", "heard_second_2", "heard_second_3", "heard_second_4", "heard_second_5",
    "heard_third_1", "heard_third_2", "heard_third_3", "heard_third_4", "heard_third_5",
    "voice_ring_likeness", "voice_dot_likeness", "voice_social_likeness", "voice_ring_red", "voice_ring_green",
    "voice_ring_blue", "voice_dot_red", "voice_dot_green", "voice_dot_blue", "voice_social_red", "voice_social_green",
    "voice_social_blue", "voice_pitch", "voice_harshness", "voice_urgency", "pointed", "pointed_closeness",
    "attending", "sees_pointing", "watched", "addressed", "goal", "goal_urgency", "goal_closeness", "goal_one_regard", "goal_one_family", "goal_desire", "goal_east", "goal_south", "goal_depth", "goal_stuck", "goal_project", "goal_instructed", "goal_enemy", "goal_need_hunger", "goal_need_fatigue", "goal_need_pain", "goal_need_fear", "goal_need_loneliness", "goal_need_discomfort", "goal_threat", "goal_prey", "goal_carrion", "goal_kill", "goal_grass", "goal_plant", "goal_mate", "goal_herd", "goal_parent", "goal_known", "goal_elder", "goal_foe", "goal_standout", "goal_meat_pile", "goal_fruit_pile", "goal_stone_pile", "goal_bone_pile", "goal_wood_pile", "goal_gear_pile", "goal_fire", "goal_comfort", "goal_one", "goal_deed_eat", "goal_deed_forage", "goal_deed_browse", "goal_deed_uproot", "goal_deed_scavenge", "goal_deed_feast", "goal_deed_rest", "goal_deed_court", "goal_deed_breed", "goal_deed_hunt", "goal_deed_attack", "goal_deed_defend", "goal_deed_flee", "goal_deed_herd", "goal_deed_go_north", "goal_deed_go_south", "goal_deed_go_east", "goal_deed_go_west", "goal_deed_walk_north", "goal_deed_walk_south", "goal_deed_walk_east", "goal_deed_walk_west", "goal_deed_revisit", "goal_deed_feed_young", "goal_deed_teach", "goal_deed_take_meat", "goal_deed_take_fruit", "goal_deed_drop_meat", "goal_deed_drop_fruit", "goal_deed_eat_pile", "goal_deed_eat_carried", "goal_deed_take_stone", "goal_deed_take_bone", "goal_deed_take_wood", "goal_deed_drop_stone", "goal_deed_drop_bone", "goal_deed_drop_wood", "goal_deed_dress", "goal_deed_make_bone_axe", "goal_deed_make_bone_armour", "goal_deed_make_club", "goal_deed_make_wood_armour", "goal_deed_make_stone_axe", "goal_deed_make_bow", "goal_deed_make_wagon", "goal_deed_take_gear", "goal_deed_drop_weapon", "goal_deed_drop_armour", "goal_deed_cut", "goal_deed_dig", "goal_deed_light_fire", "goal_deed_feed_fire", "goal_deed_cook", "goal_deed_construct", "goal_deed_eat_seed", "goal_deed_plant_seed", "goal_deed_build_road", "goal_deed_eat_marrow", "goal_deed_fertilize", "goal_deed_skin", "goal_deed_demand", "goal_deed_steal", "goal_deed_give", "goal_deed_offer", "goal_deed_shoot", "goal_deed_practise", "goal_deed_tutor", "goal_deed_hitch", "goal_deed_unhitch", "goal_deed_store_food", "goal_deed_craft_arrows", "goal_deed_address", "goal_deed_learn", "goal_deed_confide", "goal_deed_challenge", "goal_deed_cache",
    "plan", "plan_progressing", "plan_east", "plan_south", "plan_site", "plan_group", "plan_kin", "plan_self", "plan_concept", "plan_raise",
    "meant", "meant_closeness", "named", "named_closeness", "named_regard", "named_me",
    "meant_eat", "meant_forage", "meant_browse", "meant_uproot", "meant_scavenge", "meant_feast", "meant_rest", "meant_court", "meant_breed", "meant_hunt", "meant_attack", "meant_defend", "meant_flee", "meant_herd", "meant_go_north", "meant_go_south", "meant_go_east", "meant_go_west", "meant_walk_north", "meant_walk_south", "meant_walk_east", "meant_walk_west", "meant_revisit", "meant_feed_young", "meant_teach", "meant_take_meat", "meant_take_fruit", "meant_drop_meat", "meant_drop_fruit", "meant_eat_pile", "meant_eat_carried", "meant_take_stone", "meant_take_bone", "meant_take_wood", "meant_drop_stone", "meant_drop_bone", "meant_drop_wood", "meant_dress", "meant_make_bone_axe", "meant_make_bone_armour", "meant_make_club", "meant_make_wood_armour", "meant_make_stone_axe", "meant_make_bow", "meant_make_wagon", "meant_take_gear", "meant_drop_weapon", "meant_drop_armour", "meant_cut", "meant_dig", "meant_light_fire", "meant_feed_fire", "meant_cook", "meant_construct", "meant_eat_seed", "meant_plant_seed", "meant_build_road", "meant_eat_marrow", "meant_fertilize", "meant_skin", "meant_demand", "meant_steal", "meant_give", "meant_offer", "meant_shoot", "meant_practise", "meant_tutor", "meant_hitch", "meant_unhitch", "meant_store_food", "meant_craft_arrows", "meant_address", "meant_learn", "meant_confide", "meant_challenge", "meant_cache",
    "heard_fourth_1", "heard_fourth_2", "heard_fourth_3", "heard_fourth_4", "heard_fourth_5", "heard_fifth_1", "heard_fifth_2", "heard_fifth_3", "heard_fifth_4", "heard_fifth_5", "heard_sixth_1", "heard_sixth_2", "heard_sixth_3", "heard_sixth_4", "heard_sixth_5", "imagined_1", "imagined_2", "imagined_3", "imagined_4", "imagined_5", "imagined_6", "imagined_7",
    "said_unit_1_sound_1", "said_unit_1_sound_2", "said_unit_1_sound_3", "said_unit_1_sound_4", "said_unit_1_sound_5", "said_unit_1_thing_word", "said_unit_1_deed_word", "said_unit_1_name", "said_unit_1_concept_word", "said_unit_2_sound_1", "said_unit_2_sound_2", "said_unit_2_sound_3", "said_unit_2_sound_4", "said_unit_2_sound_5", "said_unit_2_thing_word", "said_unit_2_deed_word", "said_unit_2_name", "said_unit_2_concept_word", "said_unit_3_sound_1", "said_unit_3_sound_2", "said_unit_3_sound_3", "said_unit_3_sound_4", "said_unit_3_sound_5", "said_unit_3_thing_word", "said_unit_3_deed_word", "said_unit_3_name", "said_unit_3_concept_word", "said_unit_4_sound_1", "said_unit_4_sound_2", "said_unit_4_sound_3", "said_unit_4_sound_4", "said_unit_4_sound_5", "said_unit_4_thing_word", "said_unit_4_deed_word", "said_unit_4_name", "said_unit_4_concept_word", "heard_unit_1_sound_1", "heard_unit_1_sound_2", "heard_unit_1_sound_3", "heard_unit_1_sound_4", "heard_unit_1_sound_5", "heard_unit_1_thing_word", "heard_unit_1_deed_word", "heard_unit_1_name", "heard_unit_1_concept_word", "heard_unit_2_sound_1", "heard_unit_2_sound_2", "heard_unit_2_sound_3", "heard_unit_2_sound_4", "heard_unit_2_sound_5", "heard_unit_2_thing_word", "heard_unit_2_deed_word", "heard_unit_2_name", "heard_unit_2_concept_word", "heard_unit_3_sound_1", "heard_unit_3_sound_2", "heard_unit_3_sound_3", "heard_unit_3_sound_4", "heard_unit_3_sound_5", "heard_unit_3_thing_word", "heard_unit_3_deed_word", "heard_unit_3_name", "heard_unit_3_concept_word", "heard_unit_4_sound_1", "heard_unit_4_sound_2", "heard_unit_4_sound_3", "heard_unit_4_sound_4", "heard_unit_4_sound_5", "heard_unit_4_thing_word", "heard_unit_4_deed_word", "heard_unit_4_name", "heard_unit_4_concept_word", "heard_wish_near", "heard_wish_away", "heard_wish_flee", "heard_wish_rest", "heard_wish_eat", "heard_wish_trade", "heard_wish_fight", "heard_wish_breed", "heard_wish_attack_that", "heard_wish_feed", "heard_wish_defend", "heard_wish_build",
    "agency", "surprised", "unsure", "schema_danger_sensed", "schema_food_sensed", "schema_company_sensed", "schema_things_sensed",
    "my_weapon", "my_armour", "their_weapon", "their_armour", "their_hide", "word_kept", "fights_won",
    "gaze_danger", "gaze_food", "gaze_company", "gaze_things", "gazed_at", "cache_watched", "startle", "startle_east", "startle_south", "surge",
    "own_focus_danger", "own_focus_food", "own_focus_company", "own_focus_things", "focus_held"};
// Senses that are mostly nothing, an event or a thing near, carried or worn, read as 0..2: off, they push nothing and
// teach nothing, where read as -1 each was a steady push that, over dozens of them, jammed neurons; on, they count as
// the centred senses do. Those off for 70% of the animals of every species, 135,000 turns into a world (2026-11-10).
constexpr std::array<std::string_view, 172> SPARSE_SENSES = {
    "prey_pregnant", "threat_near", "threat_danger", "carrion_closeness", "kill_closeness", "assailant_near",
    "counter_frailty", "alarm", "kill_alert", "young_near", "shore_north", "shore_south", "shore_east", "shore_west",
    "parent_closeness", "heard_call_5", "heard_call_5_kin", "map_comfort", "caller_known", "known_skill",
    "student_near", "meat_carried", "fruit_carried", "meat_pile_closeness", "stone_carried", "wood_carried",
    "gear_pile_closeness", "fire_closeness", "fire_friendly", "wielding", "foe_sheltered", "shelter_here",
    "seed_carried", "road_here", "hide_worn", "envy", "fighting", "cooking_smell", "leader", "standout_leads", "standout_heard", "rank", "standout_rank",
    "bow_carried", "archery",
    "heard_first_1", "heard_first_2", "heard_first_3", "heard_first_4", "heard_first_5",
    "heard_second_1", "heard_second_2", "heard_second_3", "heard_second_4", "heard_second_5",
    "heard_third_1", "heard_third_2", "heard_third_3", "heard_third_4", "heard_third_5", "pointed", "pointed_closeness", "attending", "sees_pointing", "watched", "addressed",
    "meant", "meant_closeness", "named", "named_closeness", "named_me",
    "meant_eat", "meant_forage", "meant_browse", "meant_uproot", "meant_scavenge", "meant_feast", "meant_rest", "meant_court", "meant_breed", "meant_hunt", "meant_attack", "meant_defend", "meant_flee", "meant_herd", "meant_go_north", "meant_go_south", "meant_go_east", "meant_go_west", "meant_walk_north", "meant_walk_south", "meant_walk_east", "meant_walk_west", "meant_revisit", "meant_feed_young", "meant_teach", "meant_take_meat", "meant_take_fruit", "meant_drop_meat", "meant_drop_fruit", "meant_eat_pile", "meant_eat_carried", "meant_take_stone", "meant_take_bone", "meant_take_wood", "meant_drop_stone", "meant_drop_bone", "meant_drop_wood", "meant_dress", "meant_make_bone_axe", "meant_make_bone_armour", "meant_make_club", "meant_make_wood_armour", "meant_make_stone_axe", "meant_make_bow", "meant_make_wagon", "meant_take_gear", "meant_drop_weapon", "meant_drop_armour", "meant_cut", "meant_dig", "meant_light_fire", "meant_feed_fire", "meant_cook", "meant_construct", "meant_eat_seed", "meant_plant_seed", "meant_build_road", "meant_eat_marrow", "meant_fertilize", "meant_skin", "meant_demand", "meant_steal", "meant_give", "meant_offer", "meant_shoot", "meant_practise", "meant_tutor", "meant_hitch", "meant_unhitch", "meant_store_food", "meant_craft_arrows", "meant_address", "meant_learn", "meant_confide", "meant_challenge", "meant_cache",
    "heard_fourth_1", "heard_fourth_2", "heard_fourth_3", "heard_fourth_4", "heard_fourth_5", "heard_fifth_1", "heard_fifth_2", "heard_fifth_3", "heard_fifth_4", "heard_fifth_5", "heard_sixth_1", "heard_sixth_2", "heard_sixth_3", "heard_sixth_4", "heard_sixth_5",
    "my_weapon", "my_armour", "their_weapon", "their_armour", "their_hide", "gazed_at", "cache_watched", "startle", "startle_east", "startle_south"};
enum SenseReading : std::uint8_t { CentredReading, SignedReading, SparseReading };
inline constexpr std::array<std::uint8_t, INPUT_SIZE> SENSE_READINGS = [] {
    std::array<std::uint8_t, INPUT_SIZE> readings{};
    for (int sense = 0; sense < INPUT_SIZE; ++sense) {
        readings[static_cast<std::size_t>(sense)] = signed_sense(sense) ? SignedReading : CentredReading;
        if (sense >= SenseGoal && sense < SenseGoal + GOAL_SENSES && !signed_sense(sense)) readings[static_cast<std::size_t>(sense)] = SparseReading;
        if (sense >= SenseSaid && sense < SenseAgency) readings[static_cast<std::size_t>(sense)] = SparseReading;  // a message's units, said and heard, and wishes heard; not the self-model's after them
        for (const std::string_view name : SPARSE_SENSES) {
            if (SENSES[static_cast<std::size_t>(sense)] == name) readings[static_cast<std::size_t>(sense)] = SparseReading;
        }
    }
    return readings;
}();
static_assert([] {
    int found = 0;
    for (const SenseReading reading : {SparseReading}) {
        for (const std::uint8_t each : SENSE_READINGS) found += each == reading;
    }
    return found;
}() == static_cast<int>(SPARSE_SENSES.size()) + GOAL_SENSES - 3 + 2 * MAX_UNITS * UNIT_KINDS + WISHES);  // each a sense it has, and the goal's but its signed three
inline double read_sense(int sense, double value) {
    const std::uint8_t reading = SENSE_READINGS[static_cast<std::size_t>(sense)];
    return reading == SignedReading ? value : reading == SparseReading ? value * 2.0 : value * 2.0 - 1.0;
}
int action_index(std::string_view name);  // -1 when unknown
int sense_index(std::string_view name);   // -1 when unknown

constexpr int MAX_DEPTH = 4;    // hidden layers: one for each point of inborn intellect, at least one and up to this many
constexpr int BASE_WIDTH = 38;  // neurons in each hidden layer, up to an intellect of MAX_DEPTH
constexpr int WIDTH_STEP = 5;   // neurons more in each layer for each point of intellect beyond MAX_DEPTH
constexpr int MAX_WIDTH = BASE_WIDTH + WIDTH_STEP * (TRAIT_MAX - MAX_DEPTH);  // the widest intellect alone gives
// The open ceiling: brain genes (see Dna) carry a brain beyond intellect's shape, as deep as BRAIN_MAX_DEPTH and
// from BRAIN_MIN_WIDTH to BRAIN_MAX_WIDTH neurons a layer.
constexpr int BRAIN_MAX_DEPTH = 16;
constexpr int BRAIN_MIN_WIDTH = 18;
constexpr int BRAIN_MAX_WIDTH = 64;
inline double FLAT_SPOT = 0.1;  // added to each hidden neuron's slope when it learns, so one pinned at either end of tanh still learns a little
// Skip connections: a brain with skips has each hidden layer after the first add its work to what it was given,
// h + tanh(W h + b), rather than replace it, so a layer with nothing to add passes the signal on and a lesson's error
// reaches the first layer undimmed. Inherited from the mother; SKIP_MUTATION of births flip it. BRAIN_SKIPS 0: no
// child has skips (brains that have them keep them). A brain that gains skips has its layers after the first start at
// SKIP_START of their size, so it begins calm; layers a skip brain has beyond its parents' start silent.
inline double BRAIN_SKIPS = 1.0;
inline double SKIP_MUTATION = 0.02;
inline double SKIP_START = 0.1;
inline double LESSON_LIMIT = 2.0;  // the most one lesson's error counts for, so a rare but large surprise teaches, but no lesson runs wild
inline double TEMPERATURE = 0.5;  // loose enough that an action valued a little below the best is still tried
inline double MUTATION = 0.0;
inline double SMART_TRACE_DECAY = 0.95;  // lambda at the highest intellect: the clever trace credit further back
inline double PATIENT_DISCOUNT = 0.99;  // gamma at the highest patience: how far ahead the patient look
inline double IMPATIENT_DISCOUNT = 0.9;  // and at the lowest: even the least patient look some ten turns ahead
inline double TRACE_DECAY = 0.7;  // lambda: how much of each earlier choice's credit carries on to the next, beside the discount
// A new brain values setting off in a direction this much below its other actions, so an untaught
// brain doesn't march straight away from its range, its herd and its food before it has learned where to go.
inline double HEADING_RELUCTANCE = 0.5;
// And values each call this much below silence, so an untaught world isn't all calling at once.
inline double CALL_RELUCTANCE = 0.5;
// And its memory gates this far below their middle, a fifth open, so what it holds fades slowly until it learns otherwise.
inline double MEMORY_PERSISTENCE = 1.4;
// What a new brain's bias holds an output at, whole: below stopping, a call's later sounds; a memory gate, a fifth open; else
// nothing. An output a brain from an older version never had starts so.
inline double fresh_bias(int output) {
    if (later_sound(output)) return -CALL_RELUCTANCE;
    if (output == VOLUME_OUTPUT + Whisper || output == VOLUME_OUTPUT + Speak) return -CALL_RELUCTANCE;  // new, it shouts as all once did
    if (output >= MEMORY_GATES && output < MEMORY_VALUES) return -MEMORY_PERSISTENCE;
    return 0.0;
}
// A brain holds its values in hundredths: what an action is worth over the turns it looks ahead runs to ten and more,
// and its neurons, each between -1 and 1, would jam at their limits to make that much, the same whatever it senses.
// Held small, the output layer makes them of neurons free to follow the senses. It gives and learns them whole.
constexpr double VALUE_SCALE = 0.01;
constexpr int RECORD_DIGITS = 6;  // decimal places kept when a brain is exported
// A new brain's output weights are drawn within this of zero: smaller the wider its layers, so its
// untaught values spread as they did when layers were twelve neurons wide.
inline double output_spread(int width) { return 0.3 * std::sqrt(12.0 / width); }

using Senses = std::array<double, INPUT_SIZE>;
using Values = std::array<double, OUTPUT_COUNT>;  // its actions', then its calls'
// The same senses, picturing itself taking `action`.
inline Senses imagining(Senses senses, int action) {
    for (int bit = 0; bit < IMAGINED_BITS; ++bit) senses[SenseImagined + bit] = (action >> bit & 1) ? 1.0 : -1.0;
    return senses;
}

// How many hidden layers a brain has, by its owner's inborn intellect: one a point, from one to MAX_DEPTH.
inline int depth_for(int intellect) { return std::max(1, std::min(MAX_DEPTH, intellect)); }
// How many neurons each of its hidden layers has: BASE_WIDTH, and WIDTH_STEP more for each point of
// intellect beyond MAX_DEPTH.
inline int width_for(int intellect) { return BASE_WIDTH + WIDTH_STEP * std::max(0, intellect - MAX_DEPTH); }
// Fill in the inputs for a genome's traits, ring, dot and social background, its climate genes and its terrain.
void gene_senses(Dna dna, Senses& senses);

// What memory neurons hold after a choice valued so, holding `held` before it.
Held memory_after(const Values& values, const Held& held);

// Softmax over the available actions' values, in the options' order.
std::vector<std::pair<int, double>> choice_odds(const Values& values, std::span<const int> options);
std::vector<std::pair<int, double>> choice_odds(const Values& values, std::span<const int> options, double temperature);
// How loosely it picks among silence and calls, and each later sound (see Call temperature).
inline double CALL_TEMPERATURE = 0.1;

// One hidden layer: a row of weights for each neuron, reading the senses (the first layer) or the
// layer before.
struct Layer {
    int reads = 0;
    std::vector<double> weights;  // a row of `reads` for each neuron
    std::vector<double> biases;   // one for each neuron

    int neurons() const { return static_cast<int>(biases.size()); }
    double* row(int neuron) { return weights.data() + static_cast<std::size_t>(neuron) * reads; }
    const double* row(int neuron) const { return weights.data() + static_cast<std::size_t>(neuron) * reads; }
    static Layer zeros(int neurons, int reads);  // every weight and bias zero
    static Layer identity(int width);  // passes its input on, near enough
    // A copy cut down or padded with zeros to `neurons` of `reads`: neurons, and weights from neurons, it no
    // longer has are dropped, and those it gains are idle until mutation moves them.
    Layer fitted(int neurons, int reads) const;
    bool operator==(const Layer&) const = default;
};

// A tanh network of hidden layers estimating the long-run value of each action. It learns online
// from temporal-difference targets and is inherited neuron by neuron. Learning from its own choices,
// it keeps an eligibility trace for every weight (TD(lambda)), so what comes of a choice reaches back
// to the choices that led to it; the traces belong to one life and are neither inherited nor exported.
class Brain {
public:
    using OutputWeights = std::array<std::vector<double>, OUTPUT_COUNT>;  // a row of the brain's width for each output
    using OutputBiases = std::array<double, OUTPUT_COUNT>;
    struct Traces {
        std::vector<Layer> layers;  // shaped as the brain's own
        OutputWeights output_weights{};
        OutputBiases output_biases{};
    };

    std::vector<Layer> layers;
    OutputWeights output_weights{};
    OutputBiases output_biases{};
    std::optional<Traces> traces;  // none until it first learns from its own choice
    bool skips = false;  // its layers after the first add to what they were given (see BRAIN_SKIPS)

    int depth() const { return static_cast<int>(layers.size()); }
    int width() const { return layers.empty() ? 0 : layers.front().neurons(); }  // neurons in each hidden layer
    static Brain random(PyRandom& rng, int depth = 1, int width = BASE_WIDTH);
    // A child's brain, `depth` layers of `width` neurons. Where both parents have a layer, each of its
    // neurons comes from one parent or the other, or from the one that has it where only one does;
    // where only one has the layer, from that one; deeper still, it starts passing its input on. A
    // parent's layers are fitted to the child's width (see Layer::fitted). Each action's output comes
    // from one parent or the other. Then it mutates.
    static Brain inherit(const Brain& first, const Brain& second, PyRandom& rng, int depth = 1, int width = BASE_WIDTH,
                         double mutation = MUTATION);
    // The same from a seed drawn already: every choice and mutation comes from the child's own stream.
    static Brain inherit(const Brain& first, const Brain& second, std::uint64_t seed, int depth = 1, int width = BASE_WIDTH,
                         double mutation = MUTATION);
    // A copy `depth` layers of `width` neurons: deeper with layers that pass their input on, or
    // shallower without its last layers, and each layer fitted (see Layer::fitted).
    Brain resized(int depth, int width) const;
    // Made to read the senses centred (read_sense), from a brain that read them as they were, choosing just as before;
    // what it was learning from lets go.
    void centre_inputs();
    // Made to hold its values in hundredths (VALUE_SCALE), from a brain that held them whole, valuing just as before;
    // what it was learning from lets go.
    void scale_values();
    // Made a brain with skips (see BRAIN_SKIPS): its layers after the first cut to SKIP_START of their size.
    void start_skipping();

    Values values(const Senses& inputs) const;
    // Move one action's value toward a target, with the error clipped for stability, back through
    // every layer.
    void learn(const Senses& inputs, int action, double target, double learning_rate);
    // Learn from its own choice by TD(lambda): every weight's eligibility fades by the discount times
    // TRACE_DECAY and gains how this action's value moves with it; then every weight moves by the
    // clipped error times its eligibility, so the choices before this one share in it.
    // Lambda runs from TRACE_DECAY up to SMART_TRACE_DECAY with `sharpness`, its owner's intellect, 0 to 1.
    void learn_traced(const Senses& inputs, int action, double target, double learning_rate, double discount,
                      double sharpness = 0.0);
    // The same, with the traces' decay (the discount times lambda) worked out already, as the GPUs are given it.
    void learn_traced_by(const Senses& inputs, int action, double target, double learning_rate, double decay);
    // Learn back in time, after the lesson on `inputs` (its senses at its choice): how that action's value, with its
    // error, moves with what its memory held then is carried back to the gates that wrote it, at `past` (its senses at
    // the choices before, most recent first, each the memory was written at), each moving its gates and values to write,
    // and the layers beneath them, to hold what would have valued the choice after rightly; and so on back.
    void learn_memory(const Senses& inputs, std::span<const Senses* const> past, int action, double target, double learning_rate);

    nlohmann::ordered_json to_record() const;
    // Weights are matched to senses and outputs by name; a brain saved with a single hidden
    // layer loads one layer deep. It keeps the width it was saved with, and the Bitzkey given it
    // resizes it to its own. Throws std::invalid_argument.
    static Brain from_record(const nlohmann::json& record);
    // The senses, then each hidden layer's output: for the probe to see which neurons have jammed at either end.
    std::vector<std::vector<double>> activations(const Senses& inputs) const;
    void activate(const Senses& inputs, std::vector<std::vector<double>>& found) const;  // the same, into memory already held

    // The same weights; traces don't count.
    bool operator==(const Brain& other) const {
        return layers == other.layers && output_weights == other.output_weights && output_biases == other.output_biases &&
               skips == other.skips;
    }
};

}  // namespace bitzkey

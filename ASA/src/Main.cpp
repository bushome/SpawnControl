// SpawnControl - keeps wild creature populations in check per map: blocked classes, per-class limits and
// shared group limits, without touching tamed, player-owned or mission creatures.
//
// How it works:
//   - A census walks the level actor lists a slice every frame (CensusActorsPerTick a second), counts every wild
//     creature by class and, at the end of each pass, plans which ones to remove so every rule holds.
//     Blocked classes go first, then the creatures farthest from any player.
//   - APrimalDinoCharacter::BeginPlay is hooked. Once a census has finished, a creature that appears over
//     its limit (or of a blocked class) is queued straight away instead of waiting for the next pass.
//   - ANPCZoneManager::IsValidNPCEntry is hooked. When a zone weighs a spawn entry whose creatures are all
//     blocked or at their limit, the entry is refused, so the zone spawns something else instead of a
//     creature that would only be removed again (RefuseFullEntries).
//   - Refresh.TurnoverHours (off by default) replaces wild creatures a few at a time, oldest first, so the
//     zones respawn them with fresh levels instead of a full wipe. Each census queues its share; nothing
//     near a player, recently hurt, unconscious, being tamed or young is refreshed.
//   - Removals never happen in the hook or in bulk: a queue drains RemovalsPerTick creatures per second,
//     each re-checked before it is destroyed (still wild, still not a mission creature, rule still set).
//
// Hooks, commands and gameplay state stay on the game thread. The save worker and the census planner receive copied data only.

#include "API/ARK/Ark.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cwctype>
#include <deque>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <map>
#include <mutex>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FrameWork.h"
#include "SpawnLogic.h"
#include "PluginGuards.h"

#ifndef PROJECT_NAME
#define PROJECT_NAME "SpawnControl"
#endif

namespace
{
	// General.Logging = false silences every line this plugin writes to the API log and the console.
	bool g_logging_enabled = true;

	struct GatedLog
	{
		template <typename... Args> void info(Args&&... args) const { if (g_logging_enabled) Log::GetLog()->info(std::forward<Args>(args)...); }
		template <typename... Args> void warn(Args&&... args) const { if (g_logging_enabled) Log::GetLog()->warn(std::forward<Args>(args)...); }
		template <typename... Args> void error(Args&&... args) const { if (g_logging_enabled) Log::GetLog()->error(std::forward<Args>(args)...); }
	};
	const GatedLog* PluginLog() { static const GatedLog gate; return &gate; }

	using namespace SpawnControl;
	using Clock = std::chrono::steady_clock;

	const char* const kCmdReload = "SpawnControl.Reload";
	const char* const kCmdList = "SpawnControl.List";
	const char* const kCmdMeshHere = "SpawnControl.MeshHere";
	const char* const kCmdZones = "SpawnControl.Zones";
	const char* const kCmdRules = "SpawnControl.Rules";
	const char* const kCmdExportSpots = "SpawnControl.ExportSpots";
	const char* const kTimerId = "SpawnControl.Timer";
	const char* const kHookEntry = "ANPCZoneManager.IsValidNPCEntry(FNPCSpawnEntry&)";
	const char* const kHookBeginPlay = "APrimalDinoCharacter.BeginPlay()";
	const char* const kHookZoneSpawn = "ANPCZoneManager.SpawnNPCs()";
	const char* const kLevelActorsField = "ULevel.Actors2";
	const wchar_t* const kMapSwitch = L"-SpawnControlMap=";
	const wchar_t* const kServerKeySwitch = L"-ServerKey=";  // shared with the other plugins

	// A queued creature that keeps turning up near players is removed anyway after this many deferrals.
	constexpr int kMaxNearPlayerDeferrals = 30;

	// ------------------------------------------------------------------------------------------
	// State
	// ------------------------------------------------------------------------------------------

	struct ClassEntry
	{
		ClassInfo info;
		ClassRule rule;
		bool skip_refresh_path = false;
	};

	struct QueueItem
	{
		TWeakObjectPtr<APrimalDinoCharacter> creature;
		int class_index = 0;
		int deferrals = 0;
		bool refresh = false;  // a rolling refresh pick, not a rule removal
		bool area = false;     // inside a block area: removed whatever its class's rules
		bool mesh = false;     // confirmed under-mesh: may bypass buff protection
	};

	struct CensusItem
	{
		TWeakObjectPtr<APrimalDinoCharacter> creature;
		int class_index = 0;
		double player_distance = 0;
		double x = 0, y = 0, z = 0;
		bool in_cave = false;
		bool in_block_area = false;
		bool in_band = false;      // in the ASA Genesis 1 ocean band (queued only with its Remove)
		double radius = 0;
		bool attached = false;
		bool buff_protected = false;
		bool taming = false;       // knocked out or being tamed
	};

	struct Report
	{
		Clock::time_point finished{};
		double seconds = 0;
		size_t actors = 0;
		size_t wild = 0;
		size_t mission = 0;
		size_t summoned = 0;                  // wild, summoned by another creature, outside the rules
		size_t too_dense = 0;                 // planned by density rules
		size_t in_block_area = 0;             // planned because they are inside a block area
		size_t overlapping = 0;               // planned because they sit inside another creature
		double plan_ms = 0;                   // time to plan the removals at the end of the census
		std::vector<OverlapSample> overlap_samples;
		std::vector<std::vector<DensityHotspot>> hotspots; // fullest cubes per density rule
		std::vector<int> buff_protected_by_class; // wild, non-summoned creatures excluded from normal rules
		std::vector<int> summoned_by_class;   // the summoned part of wild_by_class
		std::vector<int> wild_by_class;       // every class, protected included
		std::vector<int> mission_by_class;
		std::vector<size_t> family_wild;      // per report family, without a mission
		std::vector<size_t> family_mission;
	};

	std::atomic<DWORD> g_game_thread{0};
	Settings g_settings;
	bool g_settings_loaded = false;
	const MapRules* g_rules = nullptr; // points into g_settings
	std::string g_map_name;
	bool g_map_known = false;          // a map name was read once the world existed
	std::string g_section_source;      // how the section was chosen, for List

	std::vector<ClassEntry> g_classes;
	// The weak pointer tells whether the address still holds that class: the game can unload one nobody uses.
	struct KnownClass
	{
		TWeakObjectPtr<UClass> cls;
		int index = 0;
	};
	std::unordered_map<UClass*, KnownClass> g_class_index;
	std::unordered_map<UClass*, bool> g_buff_class_matches;

	// Live counts: set by each finished census, adjusted by spawns and removals in between.
	bool g_counts_ready = false;
	std::vector<int> g_class_counts;
	// Usual count per class for the underpopulation report (see UpdateUsualCounts).
	std::vector<UsualCount> g_usual;
	int g_usual_censuses = 0;
	Clock::time_point g_usual_last{};
	std::vector<int> g_group_counts;

	// Wild spawns the hook counted while a census was running. The census result replaces the live
	// counts when it finishes, so these are added back on top or they would be lost until the next pass.
	SpawnsDuringCensus<TWeakObjectPtr<APrimalDinoCharacter>> g_spawned_during_census;

	std::deque<QueueItem> g_queue;
	std::unordered_set<uint64_t> g_queued; // weak pointer keys already in the queue

	// Census in progress.
	bool g_census_running = false;
	int g_seconds_since_census = 0;
	// A census counts the creatures a few per frame, then checks which of them have gone since, then plans the
	// removals on another thread. Under-mesh checks and removals wait during the last two (a few frames), so
	// the plan still fits the world when it is applied.
	enum class CensusPhase { Counting, Checking, Planning };
	CensusPhase g_census_phase = CensusPhase::Counting;
	std::vector<char> g_item_leaving;             // per census item: gone, or already queued for removal
	std::unordered_set<uint64_t> g_leaving;       // creatures queued when the counting ended
	constexpr size_t kLeavingChecksPerFrame = 5000;
	size_t g_census_level = 0;
	int32 g_census_actor = 0;
	Clock::time_point g_census_started{};
	std::vector<CensusItem> g_census_items;
	std::vector<FVector> g_player_positions;
	Report g_building;
	Report g_last;
	bool g_have_report = false;

	// Rolling refresh: when each wild creature was first seen (seconds since load), carried from census to
	// census by weak pointer key, and the creatures this census found eligible.
	struct RefreshItem
	{
		TWeakObjectPtr<APrimalDinoCharacter> creature;
		int class_index = 0;
		uint64_t key = 0;
		double player_distance = 0;
		double first_seen = 0;   // seconds since load
	};
	std::unordered_map<uint64_t, double> g_first_seen;
	std::unordered_map<uint64_t, double> g_first_seen_building;
	std::vector<RefreshItem> g_refresh_items;
	double g_refresh_carry = 0;
	double g_last_refresh_plan = -1;
	size_t g_refreshed_total = 0;
	std::unordered_map<int, size_t> g_refreshed_since_log;
	const Clock::time_point g_loaded_at = Clock::now();

	// Statistics.
	size_t g_removed_total = 0;
	size_t g_removed_skipped = 0; // gone, owned or protected by the time their turn came
	std::unordered_map<int, size_t> g_removed_since_log;
	int g_seconds_since_log = 0;
	constexpr int kLogIntervalSeconds = 60;
	double g_hook_total_us = 0;
	double g_hook_max_us = 0;

	// Time the timer callback spends on each job, in milliseconds. This is the whole of the plugin's
	// per-tick cost, so a hitch caused by it shows up here as a high max.
	struct Timing
	{
		double total_ms = 0;
		double max_ms = 0;
		size_t ticks = 0;
		void Add(double ms)
		{
			total_ms += ms;
			max_ms = (std::max)(max_ms, ms);
			++ticks;
		}
		double Average() const { return ticks > 0 ? total_ms / ticks : 0.0; }
	};
	Timing g_frame_timing;   // everything below together, frames with work to do
	Timing g_census_timing;  // frames that ran a census slice
	Timing g_mesh_timing;    // frames that ran under-mesh checks
	Timing g_drain_timing;   // frames that removed at least one creature
	Clock::time_point g_last_frame{};
	FrameShare g_census_share, g_mesh_share, g_mesh_pop_share, g_drain_share;
	int g_drain_budget = 0;     // removals left this second
	size_t g_drain_to_look = 0; // queue entries left to look at this second: each gets one try a second
	size_t g_hook_calls = 0;

	bool g_hook_installed = false;
	bool g_zone_hook_installed = false;
	int g_zone_spawn_depth = 0;                         // > 0 while a zone is spawning its creatures
	uint64_t g_zone_spawn_calls = 0;
	ANPCZoneManager* g_current_zone = nullptr;          // the zone whose SpawnNPCs is running
	// Per zone, for the Zones command: SpawnNPCs passes since load, and how many of them returned true.
	struct ZoneCalls
	{
		uint64_t calls = 0;
		uint64_t returned_true = 0;
		int64_t base_failures = 0;  // the game's counters at its first pass since load (they may come from the save)
		int64_t base_spawned = 0;
		uint64_t refused = 0;       // its entries SpawnControl refused (creatures at their limit, or zone stopped)
	};
	std::unordered_map<ANPCZoneManager*, ZoneCalls> g_zone_calls;

	struct ZoneStats
	{
		int inside = 0;       // spawned into a block area
		int outside = 0;
		bool stopped = false;
		std::string area;     // the block area it spawned into
		int under = 0;        // its creatures removed under the mesh
		int clear = 0;        // its creatures that tested clear
		bool by_mesh = false; // stopped for spawning under the mesh, not into a block area
		double x = 0, y = 0, z = 0; // where its last counted creature was: zone managers have no useful location
	};

	// Zones whose spawns are mostly removed on arrival for being over a limit (see ChurnWindow and
	// General.ChurnRemoved). Kept across reloads: a held zone re-checks its classes against the current
	// limits on every spawn pass, so a raised limit releases it by itself.
	struct ZoneChurn
	{
		ChurnWindow window;
		std::vector<int> classes;   // classes it spawned over their limit, newest kept
		bool holding = false;       // spawning held back while those classes are full
		int holds = 0;              // times it was held back since load
		uint64_t spawned = 0;       // its spawns seen since load, kept or not
		uint64_t removed = 0;       // ...of which removed on arrival for being over a limit
		double x = 0, y = 0, z = 0;
	};
	std::unordered_map<ANPCZoneManager*, ZoneChurn> g_zone_churn;
	uint64_t g_churn_held_calls = 0;      // zone spawn passes skipped for churning zones
	uint64_t g_entry_unloaded_class = 0;  // entries that could not be judged: a class not loaded through that entry
	// Zones that spawned into a block area or under the mesh since the last reload.
	std::unordered_map<ANPCZoneManager*, ZoneStats> g_zone_stats;
	size_t g_zones_stopped = 0;        // by block areas
	size_t g_mesh_zones_stopped = 0;   // by under-mesh removals

	// The zone each creature spawned from, while UnderMesh.StopZones is on. Pruned each census.
	struct CreatureOrigin
	{
		ANPCZoneManager* zone = nullptr;
		bool counted_clear = false;
		uint32_t last_seen = 0;   // census number
	};
	std::unordered_map<uint64_t, CreatureOrigin> g_creature_zone;

	// Under-mesh report: each census queues the creatures to test; the timer tests the awake ones at
	// UnderMesh.ChecksPerSecond with the game's own under-mesh test. Nothing is removed.
	struct MeshCandidate
	{
		TWeakObjectPtr<APrimalDinoCharacter> creature;
		int class_index = 0;
	};
	struct MeshSuspect
	{
		int class_index = 0;
		double x = 0, y = 0, z = 0;
		bool overlapping = false;   // the game says it overlaps geometry, not only that it is below it
		bool in_stasis = false;     // asleep, far from any player, when tested
		std::string hit;            // the kind of component the test hit
		double hit_above = 0;       // where the test hit, relative to the creature (units; negative is below it)
		GroundBelow ground = GroundBelow::NotTraced;
		double ground_below = 0;    // with TraceGround: how far below the creature the first surface is (units)
	};
	constexpr size_t kMeshRecent = 10;
	constexpr int kMeshPopsPerSecond = 5000;     // stasised creatures are skipped cheaply, but not without end
	constexpr size_t kMeshLogsPerMinute = 20;          // report mode: suspect lines; removing: removal lines
	std::vector<MeshCandidate> g_mesh_queue;    // in random order, taken from the back

	// What the planning thread gets and gives back. Copies only: it never touches a game object.
	struct CensusPlanInput
	{
		std::vector<CensusItem> items;
		std::vector<char> leaving;
		std::vector<ClassRule> rules;
		std::vector<GroupRule> groups;
		std::vector<DensityRule> density;
		DensitySkip density_skip;
		double overlap_fraction = 0.5;
		bool under_mesh = false;
		std::vector<RefreshItem> refresh_items;
		size_t refresh_quota = 0;
		double now = 0, refresh_min_age = 0, refresh_player_distance = 0;
		std::unordered_map<uint64_t, double> old_first_seen; // only to be freed over there
		std::unordered_set<uint64_t> old_summoned;           // the same
	};
	struct CensusPlan
	{
		std::vector<CensusItem> items;
		Plan plan;
		std::vector<MeshCandidate> mesh_queue;
		std::vector<RefreshItem> refresh;
		double plan_ms = 0;
	};
	std::unordered_map<uint64_t, double> g_old_first_seen;
	std::unordered_set<uint64_t> g_old_summoned;
	BackgroundTask<CensusPlan> g_planner;   // cancelled in Plugin_Unload

	// Drops a running census, whatever it is doing; a new one starts within a second.
	void RestartCensus()
	{
		g_planner.Cancel();
		g_census_running = false;
		g_census_phase = CensusPhase::Counting;
		g_seconds_since_census = g_settings.census_interval_seconds;
	}
	std::deque<MeshSuspect> g_mesh_recent;
	std::unordered_set<uint64_t> g_mesh_reported;
	uint64_t g_mesh_checks = 0;
	uint64_t g_mesh_suspects = 0;
	std::unordered_map<int, uint32_t> g_mesh_suspects_by_class;   // class index -> suspects since load
	uint64_t g_mesh_in_exclusion_zone = 0;
	uint64_t g_mesh_foliage_clear = 0;   // foliage hits with ground below, counted clear (UnderMesh.IgnoreFoliage)
	double g_mesh_total_us = 0;
	double g_mesh_max_us = 0;
	size_t g_mesh_logged_this_minute = 0;
	size_t g_mesh_unlogged_this_minute = 0;            // removals past the per-minute line cap, summed in one line
	uint32_t g_census_number = 0;                       // finished censuses since load
	std::unordered_map<uint64_t, uint32_t> g_mesh_first_below; // creature -> census it was first found below in
	uint64_t g_mesh_removal_queued = 0;                 // creatures (and their followers) queued for removal
	std::deque<RemovalPoint> g_mesh_removal_points;     // where under-mesh removals happened, newest last
	std::deque<RemovalPoint> g_mesh_suspect_points;     // where suspects were found (not overlapping), newest last
	constexpr size_t kRemovalPointsKept = 1500;
	// Every confirmed under-mesh removal since load, for SpawnControl.ExportSpots. Not trimmed by new block areas.
	std::deque<SpotEvent> g_spot_events;
	constexpr uint32_t kMeshStrikeCensuses = 30;          // a first "below" is kept this many censuses for its second
	constexpr double kRepeatSpotReach = 10 * kFoundation;
	constexpr int kRepeatSpotMinimum = 3;
	uint64_t g_stopped_zone_refusals = 0;
	uint64_t g_block_area_queued = 0;                   // creatures queued for being inside a block area

	// ASA Genesis 1 only: the empty gap between the ocean floor and the biomes stacked under it. Nothing
	// playable is there, so a creature in it has fallen through the ocean floor or spawned under it. Turned
	// on by "AsaGen1OceanBand" in the GenesisSimulation section; reported only unless its "Remove" is true.
	const char* const kOceanBandKey = "AsaGen1OceanBand";
	const char* const kOceanBandSection = "GenesisSimulation";
	// The ocean biome's horizontal extent; its playable floor lies flat at Z 255,156-255,284.
	constexpr double kBandOceanMinX = -1064334.0, kBandOceanMaxX = 1165061.0;
	constexpr double kBandOceanMinY = -1113644.0, kBandOceanMaxY = 1115730.0;
	// The coral zone sinks deeper (lowest playable point Z 183,353), so its gap ends lower.
	constexpr double kBandCoralMinX = -128036.0, kBandCoralMaxX = 126996.0;
	constexpr double kBandCoralMinY = -202655.0, kBandCoralMaxY = 203305.0;
	// Bottom of the gap: above the highest biome under the ocean (volcanic top at Z 76,843).
	constexpr double kBandBottomZ = 80000.0;
	constexpr double kBandTopZ = 254250.0;       // under the ocean floor
	constexpr double kBandCoralTopZ = 182450.0;  // under the coral zone's lowest floor
	constexpr size_t kBandRecent = 10;

	struct OceanBandRule
	{
		bool enabled = false;
		bool remove = false;
	};
	OceanBandRule g_ocean_band;
	struct BandSpot
	{
		int class_index = 0;
		double x = 0, y = 0, z = 0;
	};
	size_t g_band_building = 0;                                   // found by the census in progress
	size_t g_band_last = 0;                                       // found by the last census
	std::unordered_map<int, size_t> g_band_building_by_class;
	std::unordered_map<int, size_t> g_band_last_by_class;
	std::unordered_set<uint64_t> g_band_seen_building;            // creatures in the band, this census
	std::unordered_set<uint64_t> g_band_seen;                     // ...and the last one: already logged
	std::deque<BandSpot> g_band_recent;                           // newest first, one per creature
	uint64_t g_band_queued = 0;                                   // queued for removal since load

	// AutoBlockRepeats: repeat spots of under-mesh removals turned into block areas, kept in <Map>.auto.json.
	uint64_t g_auto_areas_added = 0;        // since load
	bool g_auto_block_warned = false;       // "cannot run here" said once per load
	// AutoDisableZones: zones that keep failing on their own, switched off and kept in <Map>.auto.json.
	uint64_t g_auto_zones_disabled = 0;     // since load
	bool g_auto_disable_warned = false;     // "cannot run here" said once per load
	size_t g_band_logged_this_minute = 0;
	uint64_t g_summoned_seen = 0;                       // creatures marked summoned since load
	std::unordered_set<uint64_t> g_summoned;            // wild creatures that appeared outside a zone spawn
	std::unordered_set<uint64_t> g_summoned_building;   // the same, seen by the census in progress
	bool g_entry_hook_installed = false;

	// Zone spawn entries weighed and refused, and the time spent deciding.
	size_t g_entry_checks = 0;
	size_t g_entry_refused = 0;
	double g_entry_total_us = 0;
	double g_entry_max_us = 0;
	std::unordered_map<int, size_t> g_refused_since_log;  // first full class of each refused entry

	// ------------------------------------------------------------------------------------------
	// Helpers
	// ------------------------------------------------------------------------------------------

	std::string ToUtf8(const FString& text)
	{
		return AsaApi::Tools::Utf8Encode(std::wstring(*text));
	}

	UWorld* World()
	{
		return AsaApi::GetApiUtils().GetWorld();
	}

	template <typename T>
	uint64_t WeakKey(const TWeakObjectPtr<T>& weak)
	{
		return (static_cast<uint64_t>(static_cast<uint32_t>(weak.ObjectIndex)) << 32) |
			static_cast<uint32_t>(weak.ObjectSerialNumber);
	}

	double DistanceSquared(const FVector& a, const FVector& b)
	{
		const double dx = a.X - b.X;
		const double dy = a.Y - b.Y;
		const double dz = a.Z - b.Z;
		return dx * dx + dy * dy + dz * dz;
	}

	std::vector<FVector> PlayerPositions()
	{
		std::vector<FVector> positions;
		UWorld* world = World();
		if (world == nullptr)
			return positions;
		for (TWeakObjectPtr<APlayerController> controller : world->PlayerControllerListField())
		{
			APlayerController* player = controller.Get();
			if (player != nullptr && player->PawnField().Get() != nullptr)
				positions.push_back(AsaApi::IApiUtils::GetPosition(player));
		}
		return positions;
	}

	double NearestPlayerDistance(const FVector& location, const std::vector<FVector>& players)
	{
		if (players.empty())
			return 1.0e12; // nobody online: everything counts as far away
		double best = -1;
		for (const FVector& player : players)
		{
			const double d = DistanceSquared(location, player);
			if (best < 0 || d < best)
				best = d;
		}
		return std::sqrt(best);
	}

	double SecondsSinceLoad()
	{
		return std::chrono::duration<double>(Clock::now() - g_loaded_at).count();
	}

	// Knocked out, or a player is taming it. It stays on the wild team until the tame completes.
	bool BeingTamed(APrimalDinoCharacter* dino)
	{
		return !dino->IsConscious() || dino->TamingTeamIDField() != 0;
	}

	// May this wild creature be refreshed right now? Not while unconscious, being tamed, recently hurt or
	// young (wild babies follow a parent).
	bool RefreshAllowedNow(APrimalDinoCharacter* dino)
	{
		if (BeingTamed(dino))
			return false;
		const float baby_age = dino->BabyAgeField();
		if (baby_age > 0.0f && baby_age < 1.0f)
			return false;
		if (dino->WildFollowingParentRefField() != nullptr)
			return false;
		UWorld* world = World();
		if (world != nullptr && g_settings.refresh_recent_damage_seconds > 0 && dino->LastTookDamageTimeField() > 0 &&
			world->TimeSecondsField() - dino->LastTookDamageTimeField() < g_settings.refresh_recent_damage_seconds)
			return false;
		return true;
	}

	// EnableZones / DisableZones: named zones kept switched on or off (found once per load, checked each census).
	struct EnabledZone
	{
		ANPCZoneManager* zone = nullptr;
		std::string name;
		bool on = true;   // the state SpawnControl keeps it in
		bool is_auto = false; // from AutoDisableZones (<Map>.auto.json), not the map file
	};
	std::vector<EnabledZone> g_enable_zone_list;

	// Zones are remembered by address. A mod can remove one, so each is also held as a weak pointer; DropGoneZones forgets
	// those that are gone before anything reads them, and TrackZone starts over when an address is used for another zone.
	std::unordered_map<ANPCZoneManager*, TWeakObjectPtr<UObject>> g_zone_refs;

	void ForgetZone(ANPCZoneManager* zone)
	{
		g_zone_calls.erase(zone);
		g_zone_churn.erase(zone);
		g_zone_stats.erase(zone);
		std::erase_if(g_creature_zone, [zone](const auto& entry) { return entry.second.zone == zone; });
		std::erase_if(g_enable_zone_list, [zone](const EnabledZone& entry) { return entry.zone == zone; });
	}

	void TrackZone(ANPCZoneManager* zone)
	{
		UObject* object = reinterpret_cast<UObject*>(zone);
		const auto [found, is_new] = g_zone_refs.try_emplace(zone);
		if (!is_new && found->second.Get() == object)
			return;
		if (!is_new)
			ForgetZone(zone);
		found->second = GetWeakReference(object);
	}

	void DropGoneZones()
	{
		for (auto it = g_zone_refs.begin(); it != g_zone_refs.end();)
		{
			if (it->second.Get() != nullptr)
			{
				++it;
				continue;
			}
			ForgetZone(it->first);
			it = g_zone_refs.erase(it);
		}
	}

	void ResolveEntryRules(ClassEntry& entry)
	{
		entry.rule = ResolveClass(g_settings, g_rules, entry.info);
		entry.skip_refresh_path = SkipsRefresh(g_settings, entry.info);
	}

	// Class entry for a creature class: path, name chain and resolved rule, built once and cached.
	int ClassIndexFor(UClass* cls)
	{
		const auto found = g_class_index.find(cls);
		if (found != g_class_index.end() && found->second.cls.Get() == cls)
			return found->second.index;

		ClassEntry entry;
		int depth = 0;
		for (UStruct* current = cls; current != nullptr && depth < 32; current = current->SuperStructField(), ++depth)
			entry.info.chain.push_back(current->NameField().ToString().ToString());
		entry.info.path = ClassPathFromReference(AsaApi::IApiUtils::GetClassBlueprint(cls).ToString());
		entry.info.short_name = !entry.info.chain.empty() ? entry.info.chain.front() : ShortNameFromPath(entry.info.path);
		if (entry.info.path.empty())
			entry.info.path = entry.info.short_name;

		// A class the game loaded again keeps its entry, and with it its counts.
		for (size_t i = 0; i < g_classes.size(); ++i)
		{
			if (g_classes[i].info.path == entry.info.path && g_classes[i].info.chain == entry.info.chain)
			{
				g_class_index[cls] = KnownClass{ GetWeakReference(cls), static_cast<int>(i) };
				return static_cast<int>(i);
			}
		}
		ResolveEntryRules(entry);

		const int index = static_cast<int>(g_classes.size());
		g_classes.push_back(std::move(entry));
		g_class_index[cls] = KnownClass{ GetWeakReference(cls), index };
		g_class_counts.push_back(0);
		return index;
	}

	// Buff presence belongs to this creature, never to its species. Cache only class matching;
	// scan the live buff list again before removal so buffs gained while queued are respected.
	bool HasProtectedBuff(APrimalDinoCharacter* dino)
	{
		if (g_settings.protected_buffs.empty())
			return false;
		for (APrimalBuff* buff : dino->BuffsField())
		{
			if (buff == nullptr || buff->bActorIsBeingDestroyed()())
				continue;
			UClass* cls = buff->ClassField();
			if (cls == nullptr)
				continue;
			auto found = g_buff_class_matches.find(cls);
			if (found == g_buff_class_matches.end())
			{
				ClassInfo info;
				int depth = 0;
				for (UStruct* current = cls; current != nullptr && depth < 32; current = current->SuperStructField(), ++depth)
					info.chain.push_back(current->NameField().ToString().ToString());
				info.path = ClassPathFromReference(AsaApi::IApiUtils::GetClassBlueprint(cls).ToString());
				info.short_name = info.chain.empty() ? ShortNameFromPath(info.path) : info.chain.front();
				found = g_buff_class_matches.emplace(cls, ExcludedBy(g_settings.protected_buffs, info)).first;
			}
			if (found->second)
				return true;
		}
		return false;
	}

	enum class Kind
	{
		Other,    // not a wild creature: tamed, owned, dead
		Mission,  // wild but belongs to a mission or outpost
		Summoned, // wild but summoned by another creature (a Gloon's escort); outside the rules
		Wild,
	};

	// Summoned by another creature: it appeared after startup without a zone spawning it. A Gloon's
	// Revenant escorts do; their summoner keeps no link the API can read, so where they came from is
	// the test. Removing one only makes its summoner replace it.
	int InBlockArea(const FVector& location)
	{
		if (g_rules == nullptr || g_rules->block_areas.empty())
			return -1;
		return BlockAreaAt(g_rules->block_areas, static_cast<double>(location.X), static_cast<double>(location.Y),
			static_cast<double>(location.Z));
	}

	bool IsSummoned(APrimalDinoCharacter* dino)
	{
		return !g_summoned.empty() && g_summoned.count(WeakKey(GetWeakReference(dino))) > 0;
	}

	void NoteAppearance(APrimalDinoCharacter* dino)
	{
		if (!g_zone_hook_installed || !g_settings.ignore_summoned || !g_have_report || g_zone_spawn_depth > 0)
			return; // before the first census, creatures are still loading from the save
		if (dino == nullptr || dino->TargetingTeamField() >= kFirstPlayerTeam || dino->OwnerMissionField() != nullptr)
			return;
		const uint64_t key = WeakKey(GetWeakReference(dino));
		if (g_summoned.insert(key).second)
			++g_summoned_seen;
		g_summoned_building.insert(key);
	}

	Kind Classify(APrimalDinoCharacter* dino)
	{
		if (dino == nullptr || dino->IsDead() || dino->bActorIsBeingDestroyed()())
			return Kind::Other; // dead or on its way out: its fields (bounds among them) are no longer trustworthy
		if (dino->TargetingTeamField() >= kFirstPlayerTeam)
			return Kind::Other;
		if (dino->OwnerMissionField() != nullptr)
			return Kind::Mission;
		if (g_settings.ignore_summoned && IsSummoned(dino))
			return Kind::Summoned;
		return Kind::Wild;
	}

	// ------------------------------------------------------------------------------------------
	// Config
	// ------------------------------------------------------------------------------------------

	// Value of a -Name=value switch on the server command line, or empty. The name matches in any case
	// (-ServerKey=, -serverkey=), the same way the other plugins read it.
	std::string SwitchValue(const wchar_t* name)
	{
		const std::wstring line = GetCommandLineW();
		std::wstring lower = line;
		std::wstring needle = name;
		std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
		std::transform(needle.begin(), needle.end(), needle.begin(), ::towlower);
		const size_t at = lower.find(needle);
		if (at == std::wstring::npos)
			return {};
		size_t start = at + needle.size();
		size_t end = std::wstring::npos;
		if (start < line.size() && line[start] == L'"')
		{
			++start;
			end = line.find(L'"', start);
		}
		else
		{
			end = line.find_first_of(L" \t\"?", start);
		}
		return AsaApi::Tools::Utf8Encode(line.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start));
	}

	std::string CurrentMapName()
	{
		UWorld* world = World();
		if (world == nullptr)
			return {};
		FString name;
		world->GetMapName(&name);
		return ToUtf8(name);
	}

	// Picks the map section and re-resolves every known class against it.
	void AdjustCounts(int class_index, int delta);
	void EnableNamedZones(bool search);
	void RunSpawnPoints();

	// SpawnPoints: per set in the map's rules, what was loaded, counted and spawned since load.
	struct SpawnSetState
	{
		// Per class, once loaded. Weak: with its last creature gone the game may unload the class.
		std::vector<TWeakObjectPtr<UClass>> loaded;
		std::vector<bool> load_failed;     // per class: its blueprint did not load (said once)
		int count = 0;                     // its classes in the area at the last census
		Clock::time_point last_spawn{};
		bool spawned_once = false;
		uint64_t spawned = 0;
		uint64_t failed = 0;
		std::vector<int> point_ok;         // per point: spawns that worked there
		std::vector<int> point_failed;     // ...and that the game could not place
		std::string last;                  // the last spawn, for List
	};
	std::vector<SpawnSetState> g_spawn_states;
	std::mt19937 g_spawn_rng{ std::random_device{}() };
	template <typename T>
	T& ZoneField(ANPCZoneManager* zone, const char* name);
	bool IsZoneManager(AActor* actor, std::unordered_map<UClass*, bool>& known);

	uint64_t g_zones_switched_on = 0;   // times a listed zone was found in the wrong state and switched, since load
	std::unordered_map<UClass*, bool> g_zone_class_known;

	// "AsaGen1OceanBand": { "Remove": false } in the GenesisSimulation section (its own file, not Default).
	// The shared parser does not know the key; ReloadSettings drops its unknown-key warning for map sections.
	void ReadOceanBand()
	{
		const bool was_enabled = g_ocean_band.enabled, was_removing = g_ocean_band.remove;
		g_ocean_band = OceanBandRule();
		if (g_rules == nullptr || !g_rules->own.is_object() || !g_rules->own.contains(kOceanBandKey))
		{
			if (was_enabled)
				PluginLog()->info("Genesis ocean band: off");
			return;
		}
		if (!EqualsNoCase(g_rules->name, kOceanBandSection))
		{
			PluginLog()->warn("Config: {}.{} is only for the {} section (its coordinates are ASA Genesis 1's); ignored", g_rules->name,
				kOceanBandKey, kOceanBandSection);
			return;
		}
		const nlohmann::json& band = g_rules->own[kOceanBandKey];
		if (!band.is_object())
		{
			PluginLog()->warn("Config: {}.{} must be an object such as {{ \"Remove\": false }}; ignored", g_rules->name, kOceanBandKey);
			return;
		}
		g_ocean_band.enabled = true;
		for (auto it = band.begin(); it != band.end(); ++it)
		{
			if (it.key() == "Remove")
			{
				if (it.value().is_boolean())
					g_ocean_band.remove = it.value().get<bool>();
				else
					PluginLog()->warn("Config: {}.{}.Remove must be true or false; using false", g_rules->name, kOceanBandKey);
			}
			else
				PluginLog()->warn("Config: {}.{}.{} is not a known setting here; ignored", g_rules->name, kOceanBandKey, it.key());
		}
		if (!was_enabled || was_removing != g_ocean_band.remove)
			PluginLog()->info("Genesis ocean band: on ({})", g_ocean_band.remove ? "removing" : "report only");
	}

	void ApplyRules()
	{
		g_map_name = CurrentMapName();
		const bool was_known = g_map_known;
		g_map_known = !g_map_name.empty();
		const std::string forced = SwitchValue(kMapSwitch);
		// -ServerKey=x as a flag, or ?ServerKey=x in the map URL; the other plugins accept both.
		std::string server_key = SwitchValue(kServerKeySwitch);
		if (server_key.empty())
			server_key = SwitchValue(L"?ServerKey=");
		if (!forced.empty())
		{
			g_rules = FindMapRules(g_settings, forced);
			g_section_source = "-SpawnControlMap=" + forced;
		}
		else if (!server_key.empty() && FindMapRules(g_settings, server_key) != nullptr)
		{
			g_rules = FindMapRules(g_settings, server_key);
			g_section_source = "-ServerKey=" + server_key;
		}
		else
		{
			g_rules = FindMapRules(g_settings, g_map_name);
			g_section_source = "map " + g_map_name;
		}
		if (g_rules == nullptr && g_settings.has_default)
		{
			g_rules = &g_settings.default_rules;
			g_section_source += ", which has no section of its own";
		}
		ReadOceanBand();
		g_auto_block_warned = false;
		g_auto_disable_warned = false;
		EnableNamedZones(true);
		g_spawn_states.clear(); // the sets may have changed; counters start again
		if (g_map_known && !was_known)
			PluginLog()->info("Map {}: using section {} ({})", g_map_name, g_rules != nullptr ? g_rules->name : std::string("none"),
				g_section_source);

		// A queued removal was planned under the old rules. Live counts treat queued creatures as gone,
		// so they are counted again before the queue is dropped.
		if (g_counts_ready)
		{
			for (QueueItem& item : g_queue)
			{
				if (!item.refresh && item.creature.Get() != nullptr && !HasProtectedBuff(item.creature.Get()))
					AdjustCounts(item.class_index, +1);
			}
		}
		g_queue.clear();
		g_queued.clear();
		g_zone_stats.clear(); // block areas may have changed; stopped zones are learned again
		g_mesh_queue.clear(); // classes may have left the under-mesh rule; the next census queues again
		g_usual.clear(); // rules changed: usual counts start over
		g_usual_censuses = 0;
		g_zones_stopped = 0;
		g_mesh_zones_stopped = 0;
		// g_zone_churn is kept: clearing it let every churning zone run free until it was learned again.
		for (auto& [key, origin] : g_creature_zone)
			origin.counted_clear = false; // zone counts start over with the stats

		std::vector<bool> had_rule(g_classes.size(), false);
		for (size_t c = 0; c < g_classes.size(); ++c)
			had_rule[c] = HasAnyRule(g_classes[c].rule);
		for (ClassEntry& entry : g_classes)
			ResolveEntryRules(entry);

		// Keep enforcing through a reload: classes that were counted keep their live count, classes that
		// just got a rule start from the last census, groups are summed from their members. The next
		// census replaces all of it with real counts. Before the first census there is nothing to keep.
		g_group_counts.assign(g_rules != nullptr ? g_rules->groups.size() : 0, 0);
		if (g_counts_ready && g_have_report)
		{
			g_class_counts.resize(g_classes.size(), 0);
			for (size_t c = 0; c < g_classes.size(); ++c)
			{
				if (!had_rule[c] && c < g_last.wild_by_class.size())
					g_class_counts[c] = g_last.wild_by_class[c] -
						(c < g_last.summoned_by_class.size() ? g_last.summoned_by_class[c] : 0) -
						(c < g_last.buff_protected_by_class.size() ? g_last.buff_protected_by_class[c] : 0);
				for (int g : g_classes[c].rule.groups)
				{
					if (g >= 0 && static_cast<size_t>(g) < g_group_counts.size())
						g_group_counts[g] += g_class_counts[c];
				}
			}
		}
		else
		{
			g_counts_ready = false; // limits wait for the first census to have real counts
		}
	}

	// The plugin's config.json, or the shared file or folder its SharedConfig points to. Comments are
	// allowed, and a comma before a closing ] or } is dropped with a warning.
	Settings LoadSettings()
	{
		return LoadConfigFiles(SpawnControl::detail::PathFromUtf8(AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/" PROJECT_NAME));
	}

	std::string SourcesText()
	{
		std::string text;
		for (const std::string& source : g_settings.sources)
			text += (text.empty() ? "" : ", ") + source;
		return text.empty() ? std::string("?") : text;
	}

	void FinishAutoAreaSaves();

	// Loads config.json. On failure the previous settings stay in force.
	bool ReloadSettings(std::string& error)
	{
		try
		{
			FinishAutoAreaSaves();
			Settings settings = LoadSettings();
			// The ocean band key is read here (ReadOceanBand), not by the shared parser.
			const std::string band_warning = std::string(".") + kOceanBandKey + " is not a known setting here";
			settings.warnings.erase(std::remove_if(settings.warnings.begin(), settings.warnings.end(),
				[&](const std::string& warning) { return warning.rfind("Maps.", 0) == 0 && warning.find(band_warning) != std::string::npos; }),
				settings.warnings.end());
			g_logging_enabled = settings.logging; // before the warnings below, so they honour it too
			for (const std::string& warning : settings.warnings)
				PluginLog()->warn("Config: {}", warning);
			const bool buffs_changed = g_settings.protected_buffs != settings.protected_buffs;
			const bool families_changed = g_settings.report_families != settings.report_families;
			g_buff_class_matches.clear();
			g_settings = std::move(settings);
			g_settings_loaded = true;
			ApplyRules();
			if (g_census_running && g_census_phase != CensusPhase::Counting)
				RestartCensus(); // it is planning with the old rules
			if (buffs_changed)
			{
				// Recount before enforcing limits with a different protected population.
				g_counts_ready = false;
				RestartCensus();
			}
			if (families_changed && (g_census_running || g_have_report))
			{
				// The running census and the last report count families by their place in the old list.
				RestartCensus();
				g_last.family_wild.clear();
				g_last.family_mission.clear();
			}
			PluginLog()->info("Config loaded from {}: {} map section(s){}; using {} for {}", SummarizeSources(g_settings.sources),
				g_settings.maps.size(), g_settings.has_default ? " and Default" : "",
				g_rules != nullptr ? g_rules->name : std::string("no section"), g_section_source);
			return true;
		}
		catch (const std::exception& exception)
		{
			error = exception.what();
			return false;
		}
	}

	// ------------------------------------------------------------------------------------------
	// Queue
	// ------------------------------------------------------------------------------------------

	// Returns false when already queued for removal or buff-protected against an ordinary removal.
	bool Enqueue(APrimalDinoCharacter* dino, int class_index, bool refresh = false, bool area = false, bool mesh = false)
	{
		if (!mesh && HasProtectedBuff(dino))
			return false;
		QueueItem item;
		item.mesh = mesh;
		item.creature = GetWeakReference(dino);
		item.class_index = class_index;
		item.refresh = refresh;
		item.area = area;
		const uint64_t key = WeakKey(item.creature);
		if (!g_queued.insert(key).second)
		{
			// A pending refresh can become an ordinary removal, and either a confirmed mesh removal.
			if (!mesh && !refresh)
			{
				for (QueueItem& queued : g_queue)
				{
					if (WeakKey(queued.creature) != key)
						continue;
					if (!queued.refresh)
						return false;
					queued.refresh = false;
					queued.area = area;
					return true;
				}
			}
			if (mesh)
			{
				for (QueueItem& queued : g_queue)
				{
					if (WeakKey(queued.creature) != key)
						continue;
					const bool was_refresh = queued.refresh;
					queued.refresh = false;
					queued.area = true;
					queued.mesh = true;
					if (was_refresh && g_counts_ready && !HasProtectedBuff(dino) && HasAnyRule(g_classes[class_index].rule))
						AdjustCounts(class_index, -1);
					break;
				}
			}
			return false;
		}
		g_queue.push_back(item);
		return true;
	}

	void AdjustCounts(int class_index, int delta)
	{
		if (class_index < 0 || static_cast<size_t>(class_index) >= g_classes.size())
			return;
		g_class_counts[class_index] += delta;
		for (int g : g_classes[class_index].rule.groups)
		{
			if (g >= 0 && static_cast<size_t>(g) < g_group_counts.size())
				g_group_counts[g] += delta;
		}
	}

	// One summary line per minute: how many were removed and of which classes, largest first.
	std::string RefusedSummary()
	{
		std::vector<std::pair<size_t, int>> rows;
		size_t total = 0;
		for (const auto& [class_index, count] : g_refused_since_log)
		{
			rows.emplace_back(count, class_index);
			total += count;
		}
		std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		std::ostringstream text;
		text << total << " (";
		for (size_t i = 0; i < rows.size() && i < 8; ++i)
			text << (i == 0 ? "" : ", ") << rows[i].first << " " << g_classes[rows[i].second].info.short_name;
		text << ")";
		return text.str();
	}

	void LogRemovals()
	{
		if (g_mesh_unlogged_this_minute > 0)
		{
			if (g_settings.log_removals)
				PluginLog()->info("Under mesh: {} more removed in the last {} s without a line each; {} verbose shows where they cluster",
					g_mesh_unlogged_this_minute, kLogIntervalSeconds, kCmdList);
			g_mesh_unlogged_this_minute = 0;
		}
		if (!g_refused_since_log.empty())
		{
			if (g_settings.log_removals)
				PluginLog()->info("Spawn entries refused in the last {} s: {}", kLogIntervalSeconds, RefusedSummary());
			g_refused_since_log.clear();
		}
		if (!g_refreshed_since_log.empty())
		{
			if (g_settings.log_removals)
			{
				size_t total = 0;
				for (const auto& [class_index, count] : g_refreshed_since_log)
					total += count;
				PluginLog()->info("Refreshed in the last {} s: {} wild creature(s) (rolling refresh, {} total)",
					kLogIntervalSeconds, total, g_refreshed_total);
			}
			g_refreshed_since_log.clear();
		}
		if (g_removed_since_log.empty())
			return;
		if (g_settings.log_removals)
		{
			std::vector<std::pair<size_t, int>> rows;
			size_t total = 0;
			for (const auto& [class_index, count] : g_removed_since_log)
			{
				rows.emplace_back(count, class_index);
				total += count;
			}
			std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

			std::ostringstream text;
			for (size_t i = 0; i < rows.size(); ++i)
				text << (i == 0 ? "" : ", ") << rows[i].first << " " << g_classes[rows[i].second].info.short_name;
			PluginLog()->info("Removed in the last {} s: {} ({}); queue {}", kLogIntervalSeconds, total, text.str(),
				g_queue.size());
		}
		g_removed_since_log.clear();
	}

	// Removes up to `allowance` queued creatures. Each entry is looked at once a second at most, so a creature
	// near a player still gets its tries a second apart.
	void DrainQueue(int allowance)
	{
		int budget = (std::min)(allowance, g_drain_budget);
		if (budget <= 0 || g_queue.empty() || g_drain_to_look == 0)
			return;
		const std::vector<FVector> players = PlayerPositions();

		while (budget > 0 && !g_queue.empty() && g_drain_to_look > 0)
		{
			QueueItem item = g_queue.front();
			g_queue.pop_front();
			--g_drain_to_look;

			APrimalDinoCharacter* dino = item.creature.Get();
			const bool valid_class = item.class_index >= 0 && static_cast<size_t>(item.class_index) < g_classes.size();
			if (item.refresh)
			{
				// A refresh pick that no longer qualifies is dropped; the next census picks another.
				g_queued.erase(WeakKey(item.creature));
				if (dino == nullptr || !valid_class || Classify(dino) != Kind::Wild || g_classes[item.class_index].rule.is_protected ||
					HasProtectedBuff(dino) || g_classes[item.class_index].skip_refresh_path || !RefreshAllowedNow(dino) ||
					NearestPlayerDistance(dino->GetLocation(), players) < g_settings.refresh_player_distance)
					continue;
				dino->Destroy(false, true);
				if (g_counts_ready && HasAnyRule(g_classes[item.class_index].rule))
					AdjustCounts(item.class_index, -1);
				++g_refreshed_total;
				++g_refreshed_since_log[item.class_index];
				--budget;
				--g_drain_budget;
				continue;
			}
			if (dino == nullptr || !valid_class || Classify(dino) != Kind::Wild || g_classes[item.class_index].rule.is_protected ||
				(!item.mesh && HasProtectedBuff(dino)) || (!item.area && !HasAnyRule(g_classes[item.class_index].rule)))
			{
				g_queued.erase(WeakKey(item.creature));
				++g_removed_skipped;
				continue;
			}

			// Knocked out or being tamed since it was picked. It stays, so it counts again.
			if (!item.mesh && !g_classes[item.class_index].rule.blocked && BeingTamed(dino))
			{
				g_queued.erase(WeakKey(item.creature));
				++g_removed_skipped;
				if (g_counts_ready)
					AdjustCounts(item.class_index, +1);
				continue;
			}

			// Keep removals out of players' sight while there is anything else to do.
			if (item.deferrals < kMaxNearPlayerDeferrals &&
				NearestPlayerDistance(dino->GetLocation(), players) < g_settings.near_player_distance)
			{
				++item.deferrals;
				g_queue.push_back(item);
				continue;
			}

			g_queued.erase(WeakKey(item.creature));
			dino->Destroy(false, true);
			++g_removed_total;
			++g_removed_since_log[item.class_index];
			--budget;
			--g_drain_budget;
		}
	}

	// ------------------------------------------------------------------------------------------
	// Census
	// ------------------------------------------------------------------------------------------

	void StartCensus()
	{
		g_census_running = true;
		g_census_phase = CensusPhase::Counting;
		g_buff_class_matches.clear(); // by address: looked up again each census
		g_census_level = 0;
		g_census_actor = 0;
		g_census_started = Clock::now();
		g_census_items.clear();
		g_refresh_items.clear();
		g_first_seen_building.clear();
		// Room for about as many as last time, so no frame has to move the whole list to make space.
		g_census_items.reserve(g_last.wild + g_last.wild / 8);
		g_refresh_items.reserve(g_first_seen.size() + g_first_seen.size() / 8);
		g_first_seen_building.reserve(g_first_seen.size() + g_first_seen.size() / 8);
		g_band_building = 0; // a reload can stop a census half way
		g_band_building_by_class.clear();
		g_band_seen_building.clear();
		g_player_positions = PlayerPositions();
		g_spawned_during_census.Start();

		g_building = Report();
		g_building.family_wild.assign(g_settings.report_families.size(), 0);
		g_building.family_mission.assign(g_settings.report_families.size(), 0);
	}

	bool InOceanBand(const FVector& location)
	{
		const double x = static_cast<double>(location.X), y = static_cast<double>(location.Y), z = static_cast<double>(location.Z);
		if (x < kBandOceanMinX || x > kBandOceanMaxX || y < kBandOceanMinY || y > kBandOceanMaxY || z <= kBandBottomZ)
			return false;
		const bool coral = x >= kBandCoralMinX && x <= kBandCoralMaxX && y >= kBandCoralMinY && y <= kBandCoralMaxY;
		return z < (coral ? kBandCoralTopZ : kBandTopZ);
	}

	void NoteOceanBand(APrimalDinoCharacter* dino, int class_index, const FVector& location)
	{
		++g_band_building;
		++g_band_building_by_class[class_index];
		const uint64_t key = WeakKey(GetWeakReference(dino));
		g_band_seen_building.insert(key);
		if (g_band_seen.count(key) > 0)
			return; // seen by the last census too: already listed and logged
		BandSpot spot;
		spot.class_index = class_index;
		spot.x = static_cast<double>(location.X);
		spot.y = static_cast<double>(location.Y);
		spot.z = static_cast<double>(location.Z);
		g_band_recent.push_front(spot);
		if (g_band_recent.size() > kBandRecent)
			g_band_recent.pop_back();
		if (g_settings.log_removals && g_band_logged_this_minute < kMeshLogsPerMinute)
		{
			++g_band_logged_this_minute;
			PluginLog()->info("Genesis ocean band: {} at {:.0f} {:.0f} {:.0f} ({})", g_classes[class_index].info.short_name, spot.x, spot.y,
				spot.z, g_ocean_band.remove ? "queued for removal" : "report only");
		}
	}

	void CountCreature(APrimalDinoCharacter* dino)
	{
		g_spawned_during_census.Seen(WeakKey(GetWeakReference(dino)));
		const Kind kind = Classify(dino);
		if (kind == Kind::Other)
			return;

		const int class_index = ClassIndexFor(dino->ClassField());
		if (g_building.wild_by_class.size() < g_classes.size())
		{
			g_building.wild_by_class.resize(g_classes.size(), 0);
			g_building.mission_by_class.resize(g_classes.size(), 0);
			g_building.summoned_by_class.resize(g_classes.size(), 0);
			g_building.buff_protected_by_class.resize(g_classes.size(), 0);
		}
		const ClassRule& rule = g_classes[class_index].rule;

		if (kind == Kind::Mission)
		{
			++g_building.mission;
			++g_building.mission_by_class[class_index];
			if (rule.report_family >= 0)
				++g_building.family_mission[rule.report_family];
			return;
		}

		++g_building.wild;
		++g_building.wild_by_class[class_index];
		if (rule.report_family >= 0)
			++g_building.family_wild[rule.report_family];
		if (kind == Kind::Summoned)
		{
			g_summoned_building.insert(WeakKey(GetWeakReference(dino)));
			++g_building.summoned;
			++g_building.summoned_by_class[class_index];
			return;
		}

		const bool buff_protected = HasProtectedBuff(dino);
		if (buff_protected)
			++g_building.buff_protected_by_class[class_index];

		struct RefreshPosition
		{
			FVector location;
			double player_distance;
		};
		std::optional<RefreshPosition> refresh_position;
		if (g_settings.refresh_hours > 0 && !buff_protected && !rule.is_protected && !g_classes[class_index].skip_refresh_path)
		{
			RefreshItem refresh;
			refresh.creature = GetWeakReference(dino);
			refresh.key = WeakKey(refresh.creature);
			const auto seen = g_first_seen.find(refresh.key);
			refresh.first_seen = seen != g_first_seen.end() ? seen->second : SecondsSinceLoad();
			g_first_seen_building[refresh.key] = refresh.first_seen;
			if (RefreshAllowedNow(dino))
			{
				const FVector location = dino->GetLocation();
				refresh.class_index = class_index;
				refresh.player_distance = NearestPlayerDistance(location, g_player_positions);
				refresh_position = RefreshPosition{ location, refresh.player_distance };
				g_refresh_items.push_back(refresh);
			}
		}

		const FVector location = refresh_position ? refresh_position->location : dino->GetLocation();
		const bool in_band = g_ocean_band.enabled && !rule.is_protected && !buff_protected && InOceanBand(location);
		if (in_band)
			NoteOceanBand(dino, class_index, location);
		// With its Remove, a creature in the ocean band goes like one in a block area: whatever its class.
		const bool in_block_area = InBlockArea(location) >= 0 || (in_band && g_ocean_band.remove);
		if ((!HasAnyRule(rule) && !in_block_area) || rule.is_protected)
			return;

		CensusItem item;
		item.creature = GetWeakReference(dino);
		item.class_index = class_index;
		item.buff_protected = buff_protected;
		item.taming = BeingTamed(dino);
		item.player_distance = refresh_position ? refresh_position->player_distance : NearestPlayerDistance(location, g_player_positions);
		item.x = static_cast<double>(location.X);
		item.y = static_cast<double>(location.Y);
		item.z = static_cast<double>(location.Z);
		item.in_cave = dino->bWasSpawnedInACaveOrBossArea()();
		item.in_block_area = in_block_area;
		item.in_band = in_band && g_ocean_band.remove;
		if (rule.overlap)
		{
			// The root component is the collision capsule; its bounds' horizontal extent is the radius.
			if (USceneComponent* root = dino->RootComponentField().Get())
			{
				// FBoxSphereBounds is { FVector Origin; FVector BoxExtent; double SphereRadius; } in doubles.
				const double* bounds = reinterpret_cast<const double*>(&root->BoundsField());
				item.radius = (std::max)(bounds[3], bounds[4]);
				item.attached = root->AttachParentField().Get() != nullptr;
			}
		}
		g_census_items.push_back(item);
		if (!g_creature_zone.empty())
		{
			// This census gets the next number once it is done.
			const auto origin = g_creature_zone.find(WeakKey(item.creature));
			if (origin != g_creature_zone.end())
				origin->second.last_seen = g_census_number + 1;
		}
	}

	// This census's share of the rolling refresh: enough that the wild population turns over in
	// Refresh.TurnoverHours, oldest first. Ages only count from plugin load. The planning thread picks them.
	size_t RefreshShareOfCensus(double now)
	{
		if (g_settings.refresh_hours <= 0)
		{
			g_refresh_items.clear();
			g_last_refresh_plan = -1;
			return 0;
		}
		const double elapsed = g_last_refresh_plan < 0 ? 0 : now - g_last_refresh_plan;
		g_last_refresh_plan = now;
		return RefreshQuota(g_first_seen.size(), elapsed, g_settings.refresh_hours, g_refresh_carry);
	}

	struct AutoAreaSave
	{
		std::filesystem::path path;
		std::vector<BlockArea> areas;
		std::vector<std::string> disabled_zones;
	};

	class AutoAreaWriter
	{
	public:
		void Submit(AutoAreaSave save)
		{
			std::lock_guard lock(mutex_);
			if (!worker_.joinable())
				worker_ = std::jthread([this](std::stop_token stop) { Run(stop); });
			// Each snapshot is complete. A newer save supersedes a pending one for the same map.
			pending_ = std::move(save);
			ready_.notify_one();
		}

		std::string TakeError()
		{
			std::lock_guard lock(mutex_);
			return std::exchange(error_, {});
		}

		// What an unreadable file was renamed to before it was replaced.
		std::string TakeSetAside()
		{
			std::lock_guard lock(mutex_);
			return std::exchange(set_aside_, {});
		}

		void Finish()
		{
			if (worker_.joinable())
			{
				worker_.request_stop();
				worker_.join();
			}
		}

	private:
		void Write(const AutoAreaSave& save)
		{
			if (std::string kept = SetAsideBrokenAutoFile(save.path); !kept.empty())
			{
				std::lock_guard lock(mutex_);
				set_aside_ = std::move(kept);
			}
			auto temporary_path = save.path;
			temporary_path += "." + std::to_string(GetCurrentProcessId()) + ".tmp";
			std::ofstream file(temporary_path, std::ios::binary | std::ios::trunc);
			file << AutoAreasJson(save.areas, save.disabled_zones).dump(2) << "\n";
			file.close();
			if (!file)
				throw std::runtime_error("write failed for " + SpawnControl::detail::Utf8FromPath(temporary_path));
			std::filesystem::rename(temporary_path, save.path);
		}

		void Run(std::stop_token stop)
		{
			for (;;)
			{
				std::optional<AutoAreaSave> save;
				{
					std::unique_lock lock(mutex_);
					if (!ready_.wait(lock, stop, [this] { return pending_.has_value(); }))
						return;
					save.swap(pending_);
				}
				try
				{
					Write(*save);
				}
				catch (const std::exception& error)
				{
					std::lock_guard lock(mutex_);
					error_ = SpawnControl::detail::Utf8FromPath(save->path) + ": " + error.what();
				}
			}
		}

		std::mutex mutex_;
		std::condition_variable_any ready_;
		std::optional<AutoAreaSave> pending_;
		std::string error_;
		std::string set_aside_;
		std::jthread worker_;
	};

	AutoAreaWriter& AreaWriter()
	{
		static AutoAreaWriter writer;
		return writer;
	}

	void ReportAutoAreaSaveError()
	{
		if (const std::string kept = AreaWriter().TakeSetAside(); !kept.empty())
			PluginLog()->warn("The auto areas file could not be read, so it was kept as {} and a new one was started. Correct it, copy its "
				"entries back and reload", kept);
		if (const std::string error = AreaWriter().TakeError(); !error.empty())
			PluginLog()->error("Could not save {}; the new auto areas and zones hold until the next reload", error);
	}

	void FinishAutoAreaSaves()
	{
		// A reload reads the same file. Finish the last write before opening it.
		AreaWriter().Finish();
		ReportAutoAreaSaveError();
	}

	void SaveAutoAreas()
	{
		auto path = SpawnControl::detail::PathFromUtf8(g_settings.auto_folder) /
			SpawnControl::detail::PathFromUtf8(AutoAreasFileName(g_rules->name));
		AreaWriter().Submit({ std::move(path), g_rules->block_areas, g_rules->auto_disabled_zones });
	}

	// After each census: repeat spots of under-mesh removals become block areas, so their zones are stopped
	// and anything still inside is removed, the same as an area pasted into the map file.
	void RunAutoBlock()
	{
		if (g_rules == nullptr || !g_rules->auto_block.enabled)
			return;
		const char* reason = nullptr;
		if (g_rules == &g_settings.default_rules)
			reason = "this map has no map file of its own to keep auto areas for";
		else if (g_settings.auto_folder.empty())
			reason = "it needs a SharedConfig folder to keep <Map>.auto.json in";
		else if (!g_rules->under_mesh.enabled || !g_rules->under_mesh.remove)
			reason = "it works from under-mesh removals, so it needs UnderMesh with Remove";
		if (reason != nullptr)
		{
			if (!g_auto_block_warned)
				PluginLog()->warn("AutoBlockRepeats is on for {} but {}; nothing added", g_rules->name, reason);
			g_auto_block_warned = true;
			return;
		}

		size_t auto_now = 0;
		int next_number = 1;
		for (const BlockArea& area : g_rules->block_areas)
		{
			if (!area.is_auto)
				continue;
			++auto_now;
			int number = 0;
			if (std::sscanf(area.name.c_str(), "Auto %d", &number) == 1 && number >= next_number)
				next_number = number + 1;
		}
		const std::vector<RemovalPoint> points(g_mesh_removal_points.begin(), g_mesh_removal_points.end());
		const std::vector<RepeatSpot> spots = AutoBlockSpots(points, kRepeatSpotReach, g_rules->auto_block, g_rules->block_areas, auto_now);
		if (spots.empty())
			return;

		MapRules& rules = const_cast<MapRules&>(*g_rules); // g_rules points into g_settings, which is not const
		for (const RepeatSpot& spot : spots)
		{
			const int c = spot.classes.empty() ? -1 : spot.classes[0].second;
			const std::string first_class = c >= 0 && static_cast<size_t>(c) < g_classes.size() ? g_classes[c].info.short_name : "spot";
			BlockArea area;
			area.name = "Auto " + std::to_string(next_number++) + " " + first_class;
			area.x = std::round(spot.x);
			area.y = std::round(spot.y);
			area.z = std::round(spot.z);
			area.has_z = true;
			area.radius = spot.radius_foundations * kFoundation;
			area.is_auto = true;
			std::string classes;
			for (size_t k = 0; k < spot.classes.size() && k < 3; ++k)
			{
				const int kc = spot.classes[k].second;
				classes += (k == 0 ? "" : ", ") + std::to_string(spot.classes[k].first) + " " +
					(kc >= 0 && static_cast<size_t>(kc) < g_classes.size() ? g_classes[kc].info.short_name : std::string("?"));
			}
			PluginLog()->info("AutoBlockRepeats: added block area \"{}\" at {:.0f} {:.0f} {:.0f}, {} foundations ({} removed there: {})",
				area.name, area.x, area.y, area.z, spot.radius_foundations, spot.count, classes);
			// Removals inside the new area are done with: they must not seed another area next to it.
			const std::vector<BlockArea> just_this{ area };
			const auto inside = [&](const RemovalPoint& point) { return BlockAreaAt(just_this, point.x, point.y, point.z) >= 0; };
			g_mesh_removal_points.erase(std::remove_if(g_mesh_removal_points.begin(), g_mesh_removal_points.end(), inside),
				g_mesh_removal_points.end());
			g_mesh_suspect_points.erase(std::remove_if(g_mesh_suspect_points.begin(), g_mesh_suspect_points.end(), inside),
				g_mesh_suspect_points.end());
			rules.block_areas.push_back(std::move(area));
			++g_auto_areas_added;
		}
		SaveAutoAreas();
	}

	// Defined further down, next to EntryAt; ApplyCensusPlan calls it once to log the struct sizes.
	template <typename T>
	size_t GameStride(const char* name);
	struct SpawnEntryLayout;
	const SpawnEntryLayout& SpawnEntryOffsets();
	void RunAutoDisableZones();

	// Underpopulation (report only; see UsualCount): logs a class that falls below half its usual count, and
	// again when it recovers. List shows the classes low now. Protected and blocked classes are skipped.
	void UpdateUsualCounts(const std::vector<int>& counts)
	{
		const auto now = Clock::now();
		const double seconds = g_usual_censuses > 0 ? std::chrono::duration<double>(now - g_usual_last).count() : 0.0;
		g_usual_last = now;
		++g_usual_censuses;
		if (g_usual.size() < counts.size())
			g_usual.resize(counts.size());
		for (size_t c = 0; c < counts.size() && c < g_classes.size(); ++c)
		{
			if (g_classes[c].rule.is_protected || g_classes[c].rule.blocked)
				continue;
			const double usual = g_usual[c].usual;
			switch (UpdateUsualCount(g_usual[c], counts[c], seconds, g_usual_censuses))
			{
			case UsualChange::BecameLow:
				PluginLog()->warn("Underpopulated: {} at {}, usually {:.0f} (report only)", g_classes[c].info.short_name, counts[c], usual);
				break;
			case UsualChange::Recovered:
				PluginLog()->info("Underpopulated no more: {} back to {}, usually {:.0f}", g_classes[c].info.short_name, counts[c], usual);
				break;
			default:
				break;
			}
		}
	}

	void AppendUnderpopulated(std::ostringstream& out)
	{
		std::vector<std::pair<double, size_t>> low;
		for (size_t c = 0; c < g_usual.size() && c < g_classes.size(); ++c)
		{
			if (g_usual[c].low && g_usual[c].usual > 0)
			{
				const int now = c < g_class_counts.size() ? g_class_counts[c] : 0;
				low.emplace_back(now / g_usual[c].usual, c);
			}
		}
		if (low.empty())
			return;
		std::sort(low.begin(), low.end());
		out << "Underpopulated classes (report only; below " << static_cast<int>(kUnderpopulatedShare * 100) << "% of their usual count, usual "
			<< kUsualMinCount << "+, reported again at " << static_cast<int>(kRecoveredShare * 100) << "%): " << low.size() << "\n";
		for (const auto& [share, c] : low)
			out << "  " << g_classes[c].info.short_name << ": " << (c < g_class_counts.size() ? g_class_counts[c] : 0) << " now, usually "
				<< static_cast<int>(g_usual[c].usual + 0.5) << " (" << static_cast<int>(share * 100 + 0.5) << "%)\n";
	}

	std::unordered_set<uint64_t> QueuedForRemoval()
	{
		std::unordered_set<uint64_t> keys;
		for (const QueueItem& item : g_queue)
		{
			if (!item.refresh)
				keys.insert(WeakKey(item.creature));
		}
		return keys;
	}

	// Runs on the planning thread: works on its input alone, no globals and no game objects.
	CensusPlan PlanCensus(CensusPlanInput input)
	{
		const auto start = Clock::now();
		CensusPlan result;
		result.items = std::move(input.items);

		std::vector<Creature> creatures;
		creatures.reserve(result.items.size());
		for (size_t i = 0; i < result.items.size(); ++i)
		{
			const CensusItem& item = result.items[i];
			creatures.push_back({ i, item.class_index, item.player_distance, item.x, item.y, item.z, item.in_cave, item.in_block_area,
				item.radius, item.attached, item.buff_protected, input.leaving[i] != 0, item.taming });
		}
		result.plan = PlanRemovals(input.rules, input.groups, creatures, input.density, input.density_skip, input.overlap_fraction);

		if (input.under_mesh)
		{
			for (const CensusItem& item : result.items)
			{
				const ClassRule& rule = input.rules[item.class_index];
				if (rule.under_mesh && !rule.is_protected && !item.in_cave && (!item.in_block_area || item.buff_protected))
					result.mesh_queue.push_back({ item.creature, item.class_index });
			}
			// Shuffled, so when the budget does not reach the end before the next census, a different part
			// of the map goes untested each time instead of always the same one.
			std::mt19937 rng(std::random_device{}());
			std::shuffle(result.mesh_queue.begin(), result.mesh_queue.end(), rng);
		}

		std::vector<RefreshCandidate> candidates;
		candidates.reserve(input.refresh_items.size());
		for (size_t i = 0; i < input.refresh_items.size(); ++i)
			candidates.push_back({ i, input.now - input.refresh_items[i].first_seen, input.refresh_items[i].player_distance });
		for (size_t i : PlanRefresh(std::move(candidates), input.refresh_quota, input.refresh_min_age, input.refresh_player_distance))
			result.refresh.push_back(input.refresh_items[i]);

		result.plan_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
		return result;
	}

	// Every actor has been looked at.
	void FinishCounting()
	{
		g_band_last = g_band_building;
		g_band_building = 0;
		g_band_last_by_class.swap(g_band_building_by_class);
		g_band_building_by_class.clear();
		g_band_seen.swap(g_band_seen_building); // drops creatures that left the band or are gone
		g_band_seen_building.clear();
		RunAutoBlock(); // new areas apply from the next census
		RunAutoDisableZones();
		EnableNamedZones(false);
		RunSpawnPoints();

		g_first_seen.swap(g_first_seen_building);
		g_old_first_seen = std::exchange(g_first_seen_building, {});
		g_summoned.swap(g_summoned_building); // drops creatures that are gone
		g_old_summoned = std::exchange(g_summoned_building, {});

		// Picked by an earlier census and still waiting. Refresh picks may be dropped again, so those count.
		g_leaving = QueuedForRemoval();
		g_item_leaving.clear();
		g_item_leaving.reserve(g_census_items.size());
		g_census_phase = CensusPhase::Checking;
	}

	void StartPlanning()
	{
		CensusPlanInput input;
		input.items = std::move(g_census_items);
		input.leaving = std::move(g_item_leaving);
		input.rules.reserve(g_classes.size());
		for (const ClassEntry& entry : g_classes)
			input.rules.push_back(entry.rule);
		if (g_rules != nullptr)
		{
			input.groups = g_rules->groups;
			input.density = g_rules->density;
			input.density_skip = g_rules->density_skip;
			input.overlap_fraction = g_rules->overlap.fraction;
			input.under_mesh = g_rules->under_mesh.enabled;
		}
		input.now = SecondsSinceLoad();
		input.refresh_quota = RefreshShareOfCensus(input.now);
		input.refresh_items = std::move(g_refresh_items);
		input.refresh_min_age = g_settings.refresh_min_age_minutes * 60.0;
		input.refresh_player_distance = g_settings.refresh_player_distance;
		input.old_first_seen = std::move(g_old_first_seen);
		input.old_summoned = std::move(g_old_summoned);
		g_census_items.clear();
		g_item_leaving.clear();
		g_refresh_items.clear();
		g_old_first_seen.clear();
		g_old_summoned.clear();
		g_leaving.clear();

		g_planner.Start([input = std::move(input)]() mutable { return PlanCensus(std::move(input)); });
		g_census_phase = CensusPhase::Planning;
	}

	// Which counted creatures are gone or on their way out, a few thousand per frame.
	void StepChecking()
	{
		for (size_t n = 0; n < kLeavingChecksPerFrame && g_item_leaving.size() < g_census_items.size(); ++n)
		{
			CensusItem& item = g_census_items[g_item_leaving.size()];
			g_item_leaving.push_back(item.creature.Get() == nullptr ||
				(!g_leaving.empty() && g_leaving.count(WeakKey(item.creature)) > 0));
		}
		if (g_item_leaving.size() == g_census_items.size())
			StartPlanning();
	}

	// The plan is back: take over its counts and queue its removals.
	void ApplyCensusPlan(CensusPlan& result)
	{
		g_census_running = false;
		g_census_phase = CensusPhase::Counting;
		g_seconds_since_census = 0;
		g_census_items = std::move(result.items);
		const Plan& plan = result.plan;
		const double plan_ms = result.plan_ms;
		const std::unordered_set<uint64_t> leaving = QueuedForRemoval();

		// Live counts start from what each rule leaves after the planned removals.
		g_class_counts.assign(g_classes.size(), 0);
		for (size_t c = 0; c < plan.class_counts.size() && c < g_class_counts.size(); ++c)
			g_class_counts[c] = plan.class_counts[c];
		g_group_counts = plan.group_counts;
		g_spawned_during_census.Finish(
			[&](uint64_t key, TWeakObjectPtr<APrimalDinoCharacter>& creature) { return creature.Get() == nullptr || leaving.count(key) > 0; },
			[](int class_index) { AdjustCounts(class_index, +1); });
		g_counts_ready = true;

		size_t newly_queued = 0;
		for (size_t id : plan.remove)
		{
			APrimalDinoCharacter* dino = g_census_items[id].creature.Get();
			if (dino != nullptr && Enqueue(dino, g_census_items[id].class_index, false, g_census_items[id].in_block_area))
			{
				++newly_queued;
				if (g_census_items[id].in_band)
					++g_band_queued;
				else if (g_census_items[id].in_block_area)
					++g_block_area_queued;
			}
		}

		g_building.finished = Clock::now();
		g_building.seconds = std::chrono::duration<double>(g_building.finished - g_census_started).count();
		g_building.too_dense = plan.too_dense;
		g_building.in_block_area = plan.in_block_area;
		g_building.overlapping = plan.overlapping;
		g_building.plan_ms = plan_ms;
		g_building.overlap_samples = plan.overlap_samples;

		++g_census_number;
		UpdateUsualCounts(plan.class_counts);
		if (g_census_number == 1)
		{
			// Logs whether the game's spawn structs still match the API headers (see GameStride).
			GameStride<FNPCSpawnEntry>("FNPCSpawnEntry");
			GameStride<FLinkedZoneSpawnVolumeEntry>("FLinkedZoneSpawnVolumeEntry");
			SpawnEntryOffsets();
		}
		if (!g_creature_zone.empty())
		{
			// Gone since the census before last (spawns during a census carry the number they spawned at).
			for (auto it = g_creature_zone.begin(); it != g_creature_zone.end();)
				it = it->second.last_seen + 1 < g_census_number ? g_creature_zone.erase(it) : std::next(it);
		}
		for (auto it = g_mesh_first_below.begin(); it != g_mesh_first_below.end();)
			// Forgotten only after many censuses: on a map where tests are expensive (Aberration: ~260 us each) a low
			// ChecksPerSecond reaches each creature only every several censuses, and the second strike must still count.
			it = it->second + kMeshStrikeCensuses < g_census_number ? g_mesh_first_below.erase(it) : std::next(it);
		g_mesh_queue = std::move(result.mesh_queue);
		g_building.hotspots = plan.hotspots;
		g_building.wild_by_class.resize(g_classes.size(), 0);
		g_building.mission_by_class.resize(g_classes.size(), 0);
		g_building.summoned_by_class.resize(g_classes.size(), 0);
		g_building.buff_protected_by_class.resize(g_classes.size(), 0);
		g_last = g_building;
		g_have_report = true;
		g_census_items.clear();

		for (RefreshItem& pick : result.refresh)
		{
			APrimalDinoCharacter* dino = pick.creature.Get();
			if (dino != nullptr)
				Enqueue(dino, pick.class_index, true);
		}

		if (plan.remove.size() > 0)
			PluginLog()->info("Census: {} wild ({} summoned), {} mission; {} over the rules ({} blocked, {} over limit, {} over group, "
				"{} too dense, {} overlapping, {} in block areas), {} newly queued, queue {}", g_last.wild, g_last.summoned, g_last.mission,
				plan.remove.size(), plan.blocked, plan.over_limit, plan.over_group, plan.too_dense, plan.overlapping, plan.in_block_area,
				newly_queued, g_queue.size());
	}

	// One frame's slice of the count: up to `budget` level actors.
	void StepCounting(int budget)
	{
		UWorld* world = World();
		if (world == nullptr)
			return;

		UClass* dino_class = APrimalDinoCharacter::GetPrivateStaticClass();
		auto& levels = world->LevelsField();

		while (budget > 0)
		{
			if (g_census_level >= static_cast<size_t>(levels.Num()))
			{
				FinishCounting();
				return;
			}

			ULevel* level = levels[static_cast<int32>(g_census_level)].Get();
			if (level == nullptr)
			{
				++g_census_level;
				g_census_actor = 0;
				continue;
			}

			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			while (budget > 0 && g_census_actor < actors.Num())
			{
				AActor* actor = actors[g_census_actor++];
				--budget;
				++g_building.actors;
				if (actor != nullptr && actor->IsA(dino_class))
					CountCreature(static_cast<APrimalDinoCharacter*>(actor));
			}
			if (g_census_actor >= actors.Num())
			{
				++g_census_level;
				g_census_actor = 0;
			}
		}
	}

	// ------------------------------------------------------------------------------------------
	// Spawn hook
	// ------------------------------------------------------------------------------------------

	std::string ObjectName(ANPCZoneManager* zone)
	{
		UObject* object = reinterpret_cast<UObject*>(zone);
		return object != nullptr ? object->NameField().ToString().ToString() : std::string("?");
	}

	// Under-mesh zone stopping: on with UnderMesh Remove and StopZones, and only when spawns can be traced to
	// their zone.
	bool MeshZoneStopping()
	{
		return g_zone_hook_installed && g_rules != nullptr && g_rules->under_mesh.enabled && g_rules->under_mesh.remove &&
			g_rules->under_mesh.stop_zones;
	}

	void NoteMeshZoneClear(uint64_t creature_key)
	{
		const auto origin = g_creature_zone.find(creature_key);
		if (origin == g_creature_zone.end() || origin->second.counted_clear)
			return;
		origin->second.counted_clear = true;
		++g_zone_stats[origin->second.zone].clear;
	}

	// A creature removed under the mesh counts against the zone that spawned it; a zone whose creatures end up
	// there and hardly anywhere else is stopped.
	void NoteMeshZoneRemoval(uint64_t creature_key, const FVector& location)
	{
		const auto origin = g_creature_zone.find(creature_key);
		if (origin == g_creature_zone.end())
			return;
		ANPCZoneManager* const zone = origin->second.zone;
		g_creature_zone.erase(origin);
		if (!MeshZoneStopping())
			return;
		ZoneStats& stats = g_zone_stats[zone];
		++stats.under;
		stats.x = static_cast<double>(location.X);
		stats.y = static_cast<double>(location.Y);
		stats.z = static_cast<double>(location.Z);
		if (stats.stopped || !MeshZoneShouldStop(stats.under, stats.clear))
			return;
		stats.stopped = true;
		stats.by_mesh = true;
		++g_mesh_zones_stopped;
		PluginLog()->warn("Zone {} had {} of its creatures removed under the mesh and {} test clear; its spawn entries are "
			"refused from now on (last removal at {:.0f} {:.0f} {:.0f})", ObjectName(zone), stats.under, stats.clear, stats.x, stats.y,
			stats.z);
	}

	// Spawns by a zone into a block area, and the zone that keeps doing only that is stopped.
	void NoteZoneSpawn(ANPCZoneManager* zone, int area, const FVector& location)
	{
		ZoneStats& stats = g_zone_stats[zone];
		if (area >= 0)
		{
			++stats.inside;
			stats.area = g_rules->block_areas[area].name;
			stats.x = static_cast<double>(location.X);
			stats.y = static_cast<double>(location.Y);
			stats.z = static_cast<double>(location.Z);
		}
		else
			++stats.outside;
		if (!stats.stopped && ZoneShouldStop(stats.inside, stats.outside))
		{
			stats.stopped = true;
			++g_zones_stopped;
			PluginLog()->warn("Zone {} spawned {} creatures only inside block area {}; its spawn entries are refused from now on "
				"(last one at {:.0f} {:.0f} {:.0f})", ObjectName(zone), stats.inside, stats.area.empty() ? std::string("(unnamed)") : stats.area,
				stats.x, stats.y, stats.z);
		}
	}

	// Each zone spawn, kept or removed on arrival for being over a limit. A zone that only feeds the removal
	// queue is held back (Hook_ANPCZoneManager_SpawnNPCs) while the classes it churned are full.
	void NoteZoneOutcome(ANPCZoneManager* zone, int class_index, bool removed, const FVector& location)
	{
		ZoneChurn& churn = g_zone_churn[zone];
		churn.window.Add(removed);
		++churn.spawned;
		if (removed)
		{
			++churn.removed;
			auto known = std::find(churn.classes.begin(), churn.classes.end(), class_index);
			if (known != churn.classes.end())
				churn.classes.erase(known);
			churn.classes.insert(churn.classes.begin(), class_index);
			if (churn.classes.size() > 4)
				churn.classes.pop_back();
			churn.x = static_cast<double>(location.X);
			churn.y = static_cast<double>(location.Y);
			churn.z = static_cast<double>(location.Z);
		}
		if (churn.holding || !churn.window.Churning(g_settings.churn_removed))
			return;
		churn.holding = true;
		if (++churn.holds == 1)
		{
			std::string names;
			for (int c : churn.classes)
				names += (names.empty() ? "" : ", ") + g_classes[c].info.short_name;
			PluginLog()->warn("Zone {}: {} of its last {} spawns were over a limit and removed on arrival ({}); its spawning is held "
				"back while they are full (last one at {:.0f} {:.0f} {:.0f})", ObjectName(zone), churn.window.Removed(), kChurnWindow, names,
				churn.x, churn.y, churn.z);
		}
	}

	// A held zone resumes as soon as any class it churned has room again.
	bool ChurnStillFull(const ZoneChurn& churn)
	{
		if (!g_counts_ready || g_rules == nullptr || churn.classes.empty())
			return false;
		for (int c : churn.classes)
		{
			if (c < 0 || static_cast<size_t>(c) >= g_classes.size() || static_cast<size_t>(c) >= g_class_counts.size())
				return false;
			if (!IsFull(g_classes[c].rule, g_class_counts[c], g_group_counts, g_rules->groups))
				return false;
		}
		return true;
	}

	void OnCreatureAppeared(APrimalDinoCharacter* dino)
	{
		if (!g_settings_loaded || g_rules == nullptr || !g_counts_ready)
			return;
		if (Classify(dino) != Kind::Wild)
			return;

		const int class_index = ClassIndexFor(dino->ClassField());
		const ClassRule& rule = g_classes[class_index].rule;
		if (rule.is_protected)
			return;

		if (MeshZoneStopping() && g_zone_spawn_depth > 0 && g_current_zone != nullptr)
		{
			CreatureOrigin origin;
			origin.zone = g_current_zone;
			origin.last_seen = g_census_number;
			g_creature_zone[WeakKey(GetWeakReference(dino))] = origin;
		}

		if (HasProtectedBuff(dino))
			return; // mesh origin was recorded above; ordinary rules do not count this creature

		if (!g_rules->block_areas.empty())
		{
			const int area = InBlockArea(dino->GetLocation());
			if (g_zone_spawn_depth > 0 && g_current_zone != nullptr)
				NoteZoneSpawn(g_current_zone, area, dino->GetLocation());
			if (area >= 0)
			{
				if (Enqueue(dino, class_index, false, true))
					++g_block_area_queued;
				return;
			}
		}
		ANPCZoneManager* const zone = g_zone_spawn_depth > 0 ? g_current_zone : nullptr;
		if (!HasAnyRule(rule))
		{
			if (zone != nullptr)
				NoteZoneOutcome(zone, class_index, false, dino->GetLocation());
			return;
		}

		// Live counts always mean "after everything already queued is gone".
		AdjustCounts(class_index, +1);
		bool kept = true;
		if (OverOnSpawn(rule, g_class_counts[class_index], g_group_counts, g_rules->groups))
		{
			if (Enqueue(dino, class_index))
			{
				AdjustCounts(class_index, -1);
				kept = false;
			}
		}
		if (zone != nullptr)
			NoteZoneOutcome(zone, class_index, !kept, dino->GetLocation());
		if (kept && g_census_running)
		{
			const TWeakObjectPtr<APrimalDinoCharacter> weak = GetWeakReference(dino);
			g_spawned_during_census.Spawned(WeakKey(weak), weak, class_index);
		}
	}

	// Every field of a game struct as the game lays it out (name, offset, size), logged once when the struct's
	// size differs from the API header's, so the header can be corrected.
	void LogStructLayout(UScriptStruct* script_struct, const char* name)
	{
		int count = 0;
		for (FField* field = script_struct->ChildPropertiesField(); field != nullptr && count < 200; field = field->NextField(), ++count)
		{
			FProperty* property = static_cast<FProperty*>(field);
			PluginLog()->info("{} layout: offset {:4} size {:3} {}", name, property->Offset_InternalField(),
				property->ElementSizeField() * (std::max)(property->ArrayDimField(), 1), field->NamePrivateField().ToString().ToString());
		}
	}

	// A missing or changed reflection description disables the affected spawn inspection.
	std::string FieldKind(FProperty* property)
	{
		const auto* type = *GetNativePointerField<void**>(property, "FField.ClassPrivate");
		return type ? GetNativePointerField<FName*>(type, "FFieldClass.Name")->ToString().ToString() : std::string{};
	}

	template <typename T>
	size_t GameStride(const char* name)
	{
		static const size_t stride = [name]
		{
			auto* script = FindScriptStruct<T>();
			const int size = script ? script->PropertiesSizeField() : 0;
			const int align = script ? script->MinAlignmentField() : 0;
			if (size <= 0 || align <= 0 || (align & (align - 1)) != 0)
			{
				PluginLog()->warn("{} reflection is unavailable; skipping spawn inspection for it", name);
				return size_t{0};
			}
			return (static_cast<size_t>(size) + align - 1) & ~(static_cast<size_t>(align) - 1);
		}();
		return stride;
	}

	FNPCSpawnEntry* EntryAt(TArray<FNPCSpawnEntry>& entries, int index)
	{
		const size_t stride = GameStride<FNPCSpawnEntry>("FNPCSpawnEntry");
		return stride && entries.IsValidIndex(index)
			? reinterpret_cast<FNPCSpawnEntry*>(reinterpret_cast<char*>(entries.GetData()) + index * stride)
			: nullptr;
	}

	bool ValidateField(FProperty* property, int size, size_t stride, const char* kind)
	{
		return property && property->ArrayDimField() == 1 && property->ElementSizeField() == size &&
		       property->Offset_InternalField() >= 0 && stride >= static_cast<size_t>(size) &&
		       static_cast<size_t>(property->Offset_InternalField()) <= stride - size && FieldKind(property) == kind;
	}

	AActor* ZoneSpawnVolumeAt(TArray<FLinkedZoneSpawnVolumeEntry>& volumes, int index)
	{
		const size_t stride = GameStride<FLinkedZoneSpawnVolumeEntry>("FLinkedZoneSpawnVolumeEntry");
		static const int offset = [stride]()
		{
			auto* script = FindScriptStruct<FLinkedZoneSpawnVolumeEntry>();
			auto* property = script ? script->FindPropertyByName(FName("LinkedZoneSpawnVolume")) : nullptr;
			if (!ValidateField(property, sizeof(AActor*), stride, "ObjectProperty"))
				return -1;
			const auto* object_class = *GetNativePointerField<UClass**>(property, "FObjectPropertyBase.PropertyClass");
			return object_class && const_cast<UClass*>(object_class)->IsChildOf(AActor::StaticClass())
				? property->Offset_InternalField() : -1;
		}();
		if (offset < 0 || !volumes.IsValidIndex(index))
			return nullptr;
		const auto* bytes = reinterpret_cast<const char*>(volumes.GetData()) + index * stride + offset;
		return *reinterpret_cast<AActor* const*>(bytes);
	}

	struct SpawnEntryLayout
	{
		int name = -1;
		int classes = -1;
		int weight = -1;
	};

	const SpawnEntryLayout& SpawnEntryOffsets()
	{
		static const auto layout = []
		{
			SpawnEntryLayout offsets;
			const auto stride = GameStride<FNPCSpawnEntry>("FNPCSpawnEntry");
			if (auto* script = FindScriptStruct<FNPCSpawnEntry>(); script && stride)
			{
				auto* name = script->FindPropertyByName(FName("AnEntryName"));
				auto* classes = script->FindPropertyByName(FName("NPCsToSpawn"));
				auto* weight = script->FindPropertyByName(FName("EntryWeight"));
				if (ValidateField(name, sizeof(FString), stride, "StrProperty"))
					offsets.name = name->Offset_InternalField();
				if (ValidateField(weight, sizeof(float), stride, "FloatProperty"))
					offsets.weight = weight->Offset_InternalField();
				if (ValidateField(classes, sizeof(FNPCSpawnEntry::NPCsToSpawn), stride, "ArrayProperty"))
				{
					auto* inner = *GetNativePointerField<FProperty**>(classes, "FArrayProperty.Inner");
					if (inner && inner->ElementSizeField() == sizeof(TSoftClassPtr<APrimalDinoCharacter>) &&
					    FieldKind(inner) == "SoftClassProperty")
						offsets.classes = classes->Offset_InternalField();
				}
			}
			if (offsets.name < 0 || offsets.classes < 0 || offsets.weight < 0)
				PluginLog()->warn("Some spawn entry fields do not match reflection; those fields will be skipped");
			return offsets;
		}();
		return layout;
	}

	template <typename F>
	F* EntryField(FNPCSpawnEntry* entry, int offset)
	{
		return entry && offset >= 0 ? reinterpret_cast<F*>(reinterpret_cast<char*>(entry) + offset) : nullptr;
	}

	float EntryWeight(FNPCSpawnEntry* entry)
	{
		const auto* weight = EntryField<float>(entry, SpawnEntryOffsets().weight);
		return weight ? *weight : 0.0f;
	}

	std::string EntryName(FNPCSpawnEntry* entry)
	{
		const auto* name = EntryField<FString>(entry, SpawnEntryOffsets().name);
		return name && **name ? name->ToString() : std::string("?");
	}

	// True when every creature class an entry would spawn is blocked or at its limit. An entry with no
	// readable class, or with any class that still has room, is left to the game.
	bool EntryIsFull(FNPCSpawnEntry* entry, int& first_full)
	{
		first_full = -1;
		bool any = false;
		const auto* classes = EntryField<decltype(FNPCSpawnEntry::NPCsToSpawn)>(entry, SpawnEntryOffsets().classes);
		if (!classes)
			return false;
		for (const auto& soft : *classes)
		{
			UClass* cls = soft.Get();
			if (cls == nullptr)
			{
				++g_entry_unloaded_class;
				return false;
			}
			const int class_index = ClassIndexFor(cls);
			const ClassRule& rule = g_classes[class_index].rule;
			if (!IsFull(rule, g_class_counts[class_index], g_group_counts, g_rules->groups))
				return false;
			if (first_full < 0)
				first_full = class_index;
			any = true;
		}
		return any;
	}

	DECLARE_HOOK(ANPCZoneManager_IsValidNPCEntry, bool, ANPCZoneManager*, FNPCSpawnEntry*);

	bool Hook_ANPCZoneManager_IsValidNPCEntry(ANPCZoneManager* _this, FNPCSpawnEntry* entry)
	{
		const bool valid = ANPCZoneManager_IsValidNPCEntry_original(_this, entry);
		if (g_game_thread.load() != GetCurrentThreadId())
			return valid;
		if (valid && !g_zone_stats.empty())
		{
			const auto zone = g_zone_stats.find(_this);
			if (zone != g_zone_stats.end() && zone->second.stopped)
			{
				++g_stopped_zone_refusals;
				if (const auto calls = g_zone_calls.find(_this); calls != g_zone_calls.end())
					++calls->second.refused;
				return false;
			}
		}
		if (!valid || entry == nullptr || !g_settings_loaded || !g_settings.refuse_full_entries || g_rules == nullptr ||
			!g_counts_ready)
			return valid;

		const auto start = Clock::now();
		bool refuse = false;
		try
		{
			int first_full = -1;
			refuse = EntryIsFull(entry, first_full);
			if (refuse)
			{
				++g_entry_refused;
				++g_refused_since_log[first_full];
				if (const auto calls = g_zone_calls.find(_this); calls != g_zone_calls.end())
					++calls->second.refused;
			}
		}
		catch (const std::exception& exception)
		{
			PluginLog()->error("Spawn entry check failed: {}", exception.what());
		}
		catch (...)
		{
			PluginLog()->error("Spawn entry check failed: {}", "unknown exception");
		}
		const double us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
		g_entry_total_us += us;
		g_entry_max_us = (std::max)(g_entry_max_us, us);
		++g_entry_checks;
		return refuse ? false : valid;
	}

	DECLARE_HOOK(ANPCZoneManager_SpawnNPCs, bool, ANPCZoneManager*);

	bool Hook_ANPCZoneManager_SpawnNPCs(ANPCZoneManager* _this)
	{
		if (g_game_thread.load() != GetCurrentThreadId())
			return ANPCZoneManager_SpawnNPCs_original(_this);
		ZoneCalls* calls = nullptr;
		const bool held = PluginGuards::Guarded("SpawnNPCs", [&]
			{
				TrackZone(_this);
				const auto churn = g_zone_churn.find(_this);
				if (churn != g_zone_churn.end() && churn->second.holding)
				{
					if (ChurnStillFull(churn->second))
					{
						++g_churn_held_calls;
						return true;
					}
					churn->second.holding = false;
				}
				calls = &g_zone_calls[_this];
				if (calls->calls == 0)
				{
					calls->base_failures = ZoneField<int>(_this, "NumSpawnFailures");
					calls->base_spawned = ZoneField<int>(_this, "NumNPCSpawned");
				}
				return false;
			}, [] { return false; });
		if (held)
			return false;
		struct ZoneScope
		{
			ANPCZoneManager* outer;
			explicit ZoneScope(ANPCZoneManager* zone) : outer(g_current_zone)
			{
				g_current_zone = zone;
				++g_zone_spawn_depth;
			}
			~ZoneScope()
			{
				g_current_zone = outer;
				--g_zone_spawn_depth;
			}
		};
		++g_zone_spawn_calls;
		const ZoneScope scope(_this);
		const bool spawn_returned_true = ANPCZoneManager_SpawnNPCs_original(_this);
		if (calls != nullptr)
		{
			++calls->calls;
			if (spawn_returned_true)
				++calls->returned_true;
		}
		return spawn_returned_true;
	}

	DECLARE_HOOK(APrimalDinoCharacter_BeginPlay, void, APrimalDinoCharacter*);

	void Hook_APrimalDinoCharacter_BeginPlay(APrimalDinoCharacter* _this)
	{
		APrimalDinoCharacter_BeginPlay_original(_this);
		if (g_game_thread.load() != GetCurrentThreadId())
			return;

		const auto start = Clock::now();
		try
		{
			NoteAppearance(_this);
			OnCreatureAppeared(_this);
		}
		catch (const std::exception& exception)
		{
			PluginLog()->error("Spawn check failed: {}", exception.what());
		}
		catch (...)
		{
			PluginLog()->error("Spawn check failed: {}", "unknown exception");
		}
		const double us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
		g_hook_total_us += us;
		g_hook_max_us = (std::max)(g_hook_max_us, us);
		++g_hook_calls;
	}

	// ------------------------------------------------------------------------------------------
	// Timer
	// ------------------------------------------------------------------------------------------

	void MeshTick(double seconds);

	void StepCensus(double seconds)
	{
		switch (g_census_phase)
		{
		case CensusPhase::Counting:
			StepCounting(g_census_share.Take(g_settings.census_actors_per_tick, seconds));
			break;
		case CensusPhase::Checking:
			StepChecking();
			break;
		case CensusPhase::Planning:
			if (const std::unique_ptr<CensusPlan> plan = g_planner.Take())
				ApplyCensusPlan(*plan);
			break;
		}
	}

	double MsSince(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

	// Every frame: this frame's share of the census, the under-mesh checks and the removals.
	void OnFrame()
	{
		const auto start = Clock::now();
		const double seconds = g_last_frame == Clock::time_point{} ? 0.0 : std::chrono::duration<double>(start - g_last_frame).count();
		g_last_frame = start;
		if (!g_settings_loaded || !g_map_known || World() == nullptr)
			return;
		if (!g_census_running && g_mesh_queue.empty() && g_queue.empty())
			return;

		if (g_census_running)
		{
			StepCensus(seconds);
			g_census_timing.Add(MsSince(start));
		}
		if (!g_census_running || g_census_phase == CensusPhase::Counting)
		{
			const size_t checks_before = g_mesh_checks;
			const auto mesh_start = Clock::now();
			MeshTick(seconds);
			if (g_mesh_checks != checks_before)
				g_mesh_timing.Add(MsSince(mesh_start));

			const size_t removed_before = g_removed_total + g_refreshed_total;
			const auto drain_start = Clock::now();
			DrainQueue(g_drain_share.Take(g_settings.removals_per_tick, seconds));
			if (g_removed_total + g_refreshed_total != removed_before)
				g_drain_timing.Add(MsSince(drain_start));
		}
		g_frame_timing.Add(MsSince(start));
	}

	void ReportRemovalInterval()
	{
		if (++g_seconds_since_log < kLogIntervalSeconds)
			return;
		g_seconds_since_log = 0;
		g_mesh_logged_this_minute = 0;
		g_band_logged_this_minute = 0;
		LogRemovals();
	}

	void OnTimer()
	{
		if (!g_settings_loaded || World() == nullptr)
			return;
		// The map name is only known once the world exists; pick the section then.
		if (!g_map_known)
			ApplyRules();

		DropGoneZones();
		if (!g_census_running && (++g_seconds_since_census >= g_settings.census_interval_seconds || !g_have_report))
			StartCensus();
		ReportRemovalInterval();
		g_drain_budget = g_settings.removals_per_tick;
		g_drain_to_look = g_queue.size();
	}

	// A creature found below the surface on two censuses is queued for removal like a block-area creature.
	// Notes a confirmed under-mesh removal for the spot report, with the zone that spawned it when traced.
	void RecordSpotEvent(int class_index, const FVector& location, GroundBelow ground, double ground_below, uint64_t key)
	{
		SpotEvent event;
		event.point = { static_cast<double>(location.X), static_cast<double>(location.Y), static_cast<double>(location.Z), class_index,
			ground, ground_below };
		const auto origin = g_creature_zone.find(key);
		if (origin != g_creature_zone.end() && origin->second.zone != nullptr)
			event.zone = ObjectName(origin->second.zone);
		event.time = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
		g_spot_events.push_back(std::move(event));
		if (g_spot_events.size() > kSpotEventsKept)
			g_spot_events.pop_front();
	}

	void RemoveUnderMesh(APrimalDinoCharacter* dino, int class_index, const FVector& location, GroundBelow ground, double ground_below,
		uint64_t key)
	{
		size_t queued = 0;
		if (Enqueue(dino, class_index, false, true, true))
		{
			++queued;
			if (g_counts_ready && !HasProtectedBuff(dino) && HasAnyRule(g_classes[class_index].rule))
				AdjustCounts(class_index, -1);
		}
		// Young and pack members following it go too, or they would be left wandering where it was.
		UClass* dino_class = APrimalDinoCharacter::GetPrivateStaticClass();
		auto& followers = dino->WildFollowerRefsField();
		for (int32 f = 0; f < followers.Num(); ++f)
		{
			AActor* follower = followers[f];
			if (follower == nullptr || !follower->IsA(dino_class))
				continue;
			APrimalDinoCharacter* follower_dino = static_cast<APrimalDinoCharacter*>(follower);
			if (Classify(follower_dino) != Kind::Wild)
				continue;
			const int follower_class = ClassIndexFor(follower_dino->ClassField());
			if (g_classes[follower_class].rule.is_protected)
				continue;
			if (Enqueue(follower_dino, follower_class, false, true))
			{
				++queued;
				if (g_counts_ready && HasAnyRule(g_classes[follower_class].rule))
					AdjustCounts(follower_class, -1);
			}
		}
		if (queued == 0)
			return;
		g_mesh_removal_queued += queued;
		g_mesh_removal_points.push_back({ static_cast<double>(location.X), static_cast<double>(location.Y), static_cast<double>(location.Z), class_index });
		if (g_mesh_removal_points.size() > kRemovalPointsKept)
			g_mesh_removal_points.pop_front();
		RecordSpotEvent(class_index, location, ground, ground_below, key);
		if (!g_settings.log_removals)
			return;
		if (g_mesh_logged_this_minute >= kMeshLogsPerMinute)
		{
			++g_mesh_unlogged_this_minute;
			return;
		}
		++g_mesh_logged_this_minute;
		PluginLog()->info("Under mesh: removing {} at {:.0f} {:.0f} {:.0f} (below on two censuses){}", g_classes[class_index].info.short_name,
			static_cast<double>(location.X), static_cast<double>(location.Y), static_cast<double>(location.Z),
			queued > 1 ? " with " + std::to_string(queued - 1) + " follower(s)" : std::string());
	}

	// Class name of the component the under-mesh test hit, or "nothing".
	std::string HitClassName(UActorComponent* hit)
	{
		UObject* object = reinterpret_cast<UObject*>(hit);
		return object != nullptr && object->ClassField() != nullptr ? object->ClassField()->NameField().ToString().ToString() :
			std::string("nothing");
	}

	// The first surface straight below a creature, ignoring the creature itself, up to kGroundTraceReach.
	// The API declares FHitResult only through its field accessors, so the trace writes into a zeroed buffer
	// far larger than the engine's own struct.
	GroundBelow TraceGroundBelow(APrimalDinoCharacter* dino, const FVector& location, double& distance)
	{
		alignas(16) unsigned char buffer[4096] = {};
		FHitResult* hit = reinterpret_cast<FHitResult*>(buffer);
		const FVector start = location;
		const FVector end(location.X, location.Y, location.Z - kGroundTraceReach);
		if (!UVictoryCore::VTraceSingleBP(World(), hit, &start, &end, ECollisionChannel::ECC_Visibility, 0, FName(), false, dino, 0.0f))
			return GroundBelow::None;
		const FVector impact = hit->ImpactPointField();
		distance = static_cast<double>(location.Z) - static_cast<double>(impact.Z);
		return GroundBelow::Found;
	}

	void MeshTick(double seconds)
	{
		if (g_rules == nullptr || !g_rules->under_mesh.enabled || g_mesh_queue.empty())
			return;
		int budget = g_mesh_share.Take(g_rules->under_mesh.checks_per_second, seconds);
		int pops = g_mesh_pop_share.Take(kMeshPopsPerSecond, seconds);
		while (budget > 0 && pops > 0 && !g_mesh_queue.empty())
		{
			MeshCandidate candidate = g_mesh_queue.back();
			g_mesh_queue.pop_back();
			--pops;
			APrimalDinoCharacter* dino = candidate.creature.Get();
			if (dino == nullptr || Classify(dino) != Kind::Wild)
				continue; // gone or tamed
			const bool in_stasis = dino->bStasised()();
			if (in_stasis && !g_rules->under_mesh.include_stasis)
				continue; // asleep in stasis: tested when a later census finds it awake
			const uint64_t key = WeakKey(candidate.creature);
			const bool removing = g_rules->under_mesh.remove;
			// RemoveNoGround without Remove: only creatures with no ground under them are removed.
			const bool removing_fallen = !removing && g_rules->under_mesh.remove_no_ground;
			if (g_mesh_reported.count(key) > 0 && !removing && !removing_fallen)
				continue; // reported once is enough when nothing is removed; otherwise it is tested again to confirm
			FVector location = dino->GetLocation();
				// Places the mapmaker marked as allowed below the surface (caves and the like).
				if (UVictoryCore::IsBoundsInUndermeshExclusionZone(World(), &location, 200.0f))
				{
					++g_mesh_in_exclusion_zone;
					continue;
				}

			FVector hit_location(0, 0, 0);
			bool overlapping = false;
			UActorComponent* hit = nullptr;
			const auto start = Clock::now();
			bool under = UVictoryCore::IsUnderMesh(dino, &hit_location, &overlapping, &hit, false, 0.0f);
			// Trees and bushes above a creature standing on the ground are not the map's surface. A foliage hit
			// with no ground below is still a creature out of the world, so it stays under.
			if (under && g_rules->under_mesh.ignore_foliage && IsFoliageHit(HitClassName(hit)))
			{
				double below = 0;
				if (TraceGroundBelow(dino, location, below) == GroundBelow::Found)
				{
					under = false;
					++g_mesh_foliage_clear;
				}
			}
			if (!under && !g_creature_zone.empty())
				NoteMeshZoneClear(key);
			const double us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
			g_mesh_total_us += us;
			g_mesh_max_us = (std::max)(g_mesh_max_us, us);
			++g_mesh_checks;
			--budget;

			GroundBelow ground = GroundBelow::NotTraced;
			double ground_below = 0;
			if (under && !overlapping && (removing_fallen || g_rules->under_mesh.trace_ground))
				ground = TraceGroundBelow(dino, location, ground_below);

			bool confirmed = false;
			if (removing || removing_fallen)
			{
				uint32_t first = 0;
				const auto seen = g_mesh_first_below.find(key);
				if (seen != g_mesh_first_below.end())
					first = seen->second;
				const bool counts = removing ? under : under && ground == GroundBelow::None;
				confirmed = ConfirmUnderMesh(counts, overlapping, g_census_number, first);
				if (first == 0 || confirmed)
					g_mesh_first_below.erase(key);
				else
					g_mesh_first_below[key] = first;
			}
			if (confirmed)
			{
				RemoveUnderMesh(dino, candidate.class_index, location, ground, ground_below, key);
				NoteMeshZoneRemoval(key, location);
			}
			if (!under || !g_mesh_reported.insert(key).second)
				continue;

			++g_mesh_suspects;
			++g_mesh_suspects_by_class[candidate.class_index];
			MeshSuspect suspect;
			suspect.class_index = candidate.class_index;
			suspect.x = static_cast<double>(location.X);
			suspect.y = static_cast<double>(location.Y);
			suspect.z = static_cast<double>(location.Z);
			suspect.overlapping = overlapping;
			suspect.in_stasis = in_stasis;
			suspect.hit = HitClassName(hit);
			suspect.hit_above = static_cast<double>(hit_location.Z) - static_cast<double>(location.Z);
			suspect.ground = ground;
			suspect.ground_below = ground_below;
			g_mesh_recent.push_front(suspect);
			if (!overlapping)
			{
				g_mesh_suspect_points.push_back({ suspect.x, suspect.y, suspect.z, candidate.class_index, ground, ground_below });
				if (g_mesh_suspect_points.size() > kRemovalPointsKept)
					g_mesh_suspect_points.pop_front();
			}
			if (g_mesh_recent.size() > kMeshRecent)
				g_mesh_recent.pop_back();
			// While removing, the removal line says the same thing a census later.
			if (g_settings.log_removals && !g_rules->under_mesh.remove && g_mesh_logged_this_minute < kMeshLogsPerMinute)
			{
				++g_mesh_logged_this_minute;
				PluginLog()->info("Under mesh: {} at {:.0f} {:.0f} {:.0f} ({}{}, hit {}; {})", g_classes[candidate.class_index].info.short_name,
					suspect.x, suspect.y, suspect.z, overlapping ? "overlapping" : "below", in_stasis ? ", in stasis" : "", suspect.hit,
					MeshHeights(suspect.hit_above, suspect.ground, suspect.ground_below));
			}
		}
	}

	void SafeTimer()
	{
		try
		{
			ReportAutoAreaSaveError();
			OnTimer();
		}
		catch (const std::exception& exception)
		{
			PluginLog()->error("Timer failed: {}", exception.what());
		}
	}

	void SafeFrame()
	{
		static Clock::time_point last_logged{};
		try
		{
			OnFrame();
		}
		catch (const std::exception& exception)
		{
			// Start over with a fresh census. Logged once a minute at most: this runs every frame.
			RestartCensus();
			const auto now = Clock::now();
			if (last_logged == Clock::time_point{} || now - last_logged > std::chrono::minutes(1))
			{
				last_logged = now;
				PluginLog()->error("Census or removal step failed: {}", exception.what());
			}
		}
	}

	// ------------------------------------------------------------------------------------------
	// Commands
	// ------------------------------------------------------------------------------------------

	// Zones that keep trying and almost never spawn (IsFailingZone), worst first, each with where its first
	// spawn volume is, so the spot can be looked at with Zones. Spawns are the larger of the game's counter
	// and the spawns this plugin traced to the zone. A zone switched off stops adding to its count.
	// Shows at most `shown` zones; returns how many qualify.
	size_t AppendFailingZones(std::ostringstream& out, size_t shown)
	{
		if (!g_zone_hook_installed)
			return 0;
		struct Failing
		{
			ANPCZoneManager* zone = nullptr;
			int64_t failures = 0;
			int64_t spawned = 0;
			uint64_t passes = 0;
		};
		std::vector<Failing> failing;
		for (const auto& [zone, calls] : g_zone_calls)
		{
			Failing row;
			row.zone = zone;
			row.failures = ZoneField<int>(zone, "NumSpawnFailures") - calls.base_failures;
			row.spawned = ZoneField<int>(zone, "NumNPCSpawned") - calls.base_spawned;
			const auto churn = g_zone_churn.find(zone);
			if (churn != g_zone_churn.end())
				row.spawned = (std::max)(row.spawned, static_cast<int64_t>(churn->second.spawned));
			row.passes = calls.calls;
			if (IsFailingZone(row.failures, row.spawned))
				failing.push_back(row);
		}
		if (failing.empty())
			return 0;
		std::sort(failing.begin(), failing.end(), [](const Failing& a, const Failing& b) {
			return a.failures != b.failures ? a.failures > b.failures : ObjectName(a.zone) < ObjectName(b.zone); });
		out << "Failing zones (since load, " << kFailingZoneMinFailures << "+ failed spawn passes and at most 1 spawn per "
			<< kFailingZoneSpawnShare << "; DisableZones or AutoDisableZones switches one off): " << failing.size()
			<< (failing.size() > shown ? std::string("; ") + kCmdList + " failing shows all" : std::string()) << "\n";
		for (size_t i = 0; i < failing.size() && i < shown; ++i)
		{
			const Failing& row = failing[i];
			out << "  " << ObjectName(row.zone) << ": " << row.failures << " failures, " << (std::max)(row.spawned, int64_t{ 0 })
				<< " spawned, " << row.passes << " spawn passes" << (ZoneField<bool>(row.zone, "bEnabled") ? "" : "; now DISABLED")
				<< (ZoneField<bool>(row.zone, "bOnlySpawnInWater") ? "; only in water" : "");
			TArray<FNPCSpawnEntry>& entries = row.zone->NPCSpawnEntriesField();
			for (int e = 0; e < entries.Num() && e < 3; ++e)
				out << (e == 0 ? "; spawns \"" : ", \"") << EntryName(EntryAt(entries, e)) << "\"";
			if (entries.Num() > 3)
				out << " +" << entries.Num() - 3;
			auto& volumes = ZoneField<TArray<FLinkedZoneSpawnVolumeEntry>>(row.zone, "LinkedZoneSpawnVolumeEntries");
			for (int v = 0; v < volumes.Num() && v < 64; ++v)
			{
				AActor* volume = ZoneSpawnVolumeAt(volumes, v);
				if (volume == nullptr)
					continue;
				FVector origin{}, extent{};
				volume->GetActorBounds(false, &origin, &extent, false);
				out << "; first spawn volume at " << static_cast<int>(origin.X) << " " << static_cast<int>(origin.Y) << " "
					<< static_cast<int>(origin.Z);
				break;
			}
			out << "\n";
		}
		if (failing.size() > shown)
			out << "  ... and " << failing.size() - shown << " more\n";
		return failing.size();
	}

	void AppendMatchingClasses(std::ostringstream& out, std::string_view filter)
	{
		// Every class whose name or path contains the filter, with its rule.
		const std::string needle = ToLower(filter);
		for (size_t c = 0; c < g_classes.size() && c < g_last.wild_by_class.size(); ++c)
		{
			const ClassEntry& entry = g_classes[c];
			if (ToLower(entry.info.path).find(needle) == std::string::npos)
				continue;
			out << "  " << entry.info.short_name << ": " << g_last.wild_by_class[c] << " wild";
			if (g_last.mission_by_class[c] > 0)
				out << ", " << g_last.mission_by_class[c] << " mission";
			if (g_last.summoned_by_class[c] > 0)
				out << " (" << g_last.summoned_by_class[c] << " of them summoned)";
			if (entry.rule.is_protected)
				out << " [protected]";
			if (entry.rule.blocked)
				out << " [blocked]";
			if (entry.rule.limit != kNoLimit)
				out << " [limit " << entry.rule.limit << "]";
			out << "\n    " << entry.info.path << "\n";
			// Parent classes up to the base creature class, for Exclude and Protect.Families entries.
			std::string parents;
			for (size_t p = 1; p < entry.info.chain.size(); ++p)
			{
				parents += (parents.empty() ? "" : " > ") + entry.info.chain[p];
				if (entry.info.chain[p] == "PrimalDinoCharacter")
					break;
			}
			if (!parents.empty())
				out << "    parents: " << parents << "\n";
		}
	}

	std::string ListText(std::string_view filter)
	{
		DropGoneZones();
		constexpr std::string_view whitespace = " \t\r\n";
		const size_t first = filter.find_first_not_of(whitespace);
		filter = first == std::string_view::npos ? std::string_view{} : filter.substr(first, filter.find_last_not_of(whitespace) - first + 1);
		const bool verbose = EqualsNoCase(filter, "verbose");
		std::ostringstream out;
		out << "SpawnControl on " << (g_map_name.empty() ? std::string("?") : g_map_name) << ": section "
			<< (g_rules != nullptr ? g_rules->name : std::string("none")) << " (" << g_section_source << ")\n";

		if (EqualsNoCase(filter, "failing"))
		{
			if (!g_zone_hook_installed)
				out << "Zone spawn hook not installed: failing zones can't be tracked.\n";
			else if (AppendFailingZones(out, (std::numeric_limits<size_t>::max)()) == 0)
				out << "No failing zones yet (" << kFailingZoneMinFailures << "+ failed spawn passes since load needed).\n";
			if (g_rules != nullptr && !g_rules->auto_disabled_zones.empty())
			{
				out << "Auto-disabled zones (" << AutoAreasFileName(g_rules->name) << "): " << g_rules->auto_disabled_zones.size() << "\n";
				for (const EnabledZone& entry : g_enable_zone_list)
					if (entry.is_auto)
						out << "  " << entry.name << ": " << (ZoneField<bool>(entry.zone, "bEnabled") ? "enabled" : "DISABLED") << "\n";
			}
			return out.str();
		}

		if (!g_settings_loaded)
		{
			out << "Config failed to load. Check the server log and run " << kCmdReload << " after fixing it.\n";
			return out.str();
		}
		if (!g_have_report)
		{
			out << "Waiting for the first census.\n";
			return out.str();
		}

		const double age = std::chrono::duration<double>(Clock::now() - g_last.finished).count();
		out << "Census " << static_cast<int>(age) << " s ago";
		if (verbose)
		{
			out << std::fixed;
			out.precision(1);
			out << " (" << g_last.seconds << " s, " << g_last.actors << " actors, planned in " << g_last.plan_ms << " ms in the background)";
		}
		out << ": " << g_last.wild << " wild, " << g_last.mission << " mission-owned";
		if (g_last.summoned > 0)
			out << ", " << g_last.summoned << " of the wild summoned by another creature (not limited)";
		size_t buff_protected = 0;
		for (int count : g_last.buff_protected_by_class)
			buff_protected += count;
		if (buff_protected > 0)
			out << ", " << buff_protected << " buff-protected (under-mesh checks still apply)";
		out << "\n";
		out << "Queue " << g_queue.size() << ", removed " << g_removed_total;
		if (!verbose)
		{
			out << " since load\n";
			if (!filter.empty())
			{
				AppendMatchingClasses(out, filter);
				return out.str();
			}
			if (!g_settings.warnings.empty())
				out << "Config warnings at last load: " << g_settings.warnings.size() << "\n";
			const bool entry_hook_missing = g_settings.refuse_full_entries && !g_entry_hook_installed;
			if (!g_hook_installed || entry_hook_missing || !g_zone_hook_installed)
			{
				out << "Unavailable hooks:"
					<< (g_hook_installed ? "" : " creature spawn")
					<< (entry_hook_missing ? " spawn entry" : "")
					<< (g_zone_hook_installed ? "" : " zone spawn") << "\n";
			}
			const auto low = std::count_if(g_usual.begin(), g_usual.end(), [](const UsualCount& usual) { return usual.low && usual.usual > 0; });
			if (low > 0)
				out << "Underpopulated classes: " << low << "\n";
			out << "For details, run " << kCmdList << " verbose.\n";
			return out.str();
		}
		out << " (skipped " << g_removed_skipped << "), spawn check avg " << (g_hook_calls > 0 ? g_hook_total_us / g_hook_calls : 0.0) << " us, max "
			<< g_hook_max_us << " us\n";
		out << "Per frame: all work avg " << g_frame_timing.Average() << " ms, max " << g_frame_timing.max_ms << " ms; census avg "
			<< g_census_timing.Average() << " ms, max " << g_census_timing.max_ms << " ms; under-mesh checks avg "
			<< g_mesh_timing.Average() << " ms, max " << g_mesh_timing.max_ms << " ms; removals avg " << g_drain_timing.Average()
			<< " ms, max " << g_drain_timing.max_ms << " ms (" << g_drain_timing.ticks << " frames)\n";
		if (g_settings.refresh_hours > 0)
			out << "Rolling refresh: turnover " << g_settings.refresh_hours << " h, " << g_refreshed_total << " refreshed\n";
		out << "Zone entries: " << g_entry_checks << " checked, " << g_entry_refused << " refused, avg "
			<< (g_entry_checks > 0 ? g_entry_total_us / g_entry_checks : 0.0) << " us, max " << g_entry_max_us << " us"
			<< (g_entry_hook_installed ? "" : " (hook not installed)")
			<< (g_settings.refuse_full_entries ? "" : " (RefuseFullEntries off)") << "; " << g_entry_unloaded_class
			<< " left to the game (a class not loaded through that entry)\n";
		{
			size_t holding = 0, ever = 0;
			for (const auto& [zone, churn] : g_zone_churn)
			{
				holding += churn.holding ? 1 : 0;
				ever += churn.holds > 0 ? 1 : 0;
			}
			out << "Churning zones (spawns over a limit, removed on arrival): " << holding << " held back now, " << ever
				<< " since load, " << g_churn_held_calls << " spawn passes skipped; a zone is held at "
				<< g_settings.churn_removed << " of its last " << kChurnWindow << " spawns removed\n";
			size_t shown = 0;
			for (const auto& [zone, churn] : g_zone_churn)
			{
				if (!churn.holding || shown >= 10)
					continue;
				++shown;
				std::string names;
				for (int c : churn.classes)
					names += (names.empty() ? "" : ", ") + g_classes[c].info.short_name;
				out << "  held: " << ObjectName(zone) << " (" << names << "; held " << churn.holds << " time(s); last at "
					<< static_cast<int>(churn.x) << " " << static_cast<int>(churn.y) << " " << static_cast<int>(churn.z) << ")\n";
			}

			// Zones still feeding the queue without being held: the ones to look at when removals stay high.
			std::vector<std::pair<uint64_t, const std::pair<ANPCZoneManager* const, ZoneChurn>*>> feeding;
			for (const auto& entry : g_zone_churn)
			{
				if (!entry.second.holding && entry.second.removed > 0)
					feeding.emplace_back(entry.second.removed, &entry);
			}
			std::sort(feeding.begin(), feeding.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			if (!feeding.empty())
				out << "  not held, most removed on arrival since load:\n";
			for (size_t i = 0; i < feeding.size() && i < 5; ++i)
			{
				const ZoneChurn& churn = feeding[i].second->second;
				std::string names;
				for (int c : churn.classes)
					names += (names.empty() ? "" : ", ") + g_classes[c].info.short_name;
				out << "  feeding: " << ObjectName(feeding[i].second->first) << " (" << churn.removed << " of " << churn.spawned
					<< " removed, " << (churn.spawned > 0 ? churn.removed * 100 / churn.spawned : 0) << "%; last " << kChurnWindow << ": "
					<< churn.window.Removed() << " removed; " << names << "; last at " << static_cast<int>(churn.x) << " "
					<< static_cast<int>(churn.y) << " " << static_cast<int>(churn.z) << ")\n";
			}
		}
		if (g_rules != nullptr && !g_rules->spawn_points.empty())
		{
			out << "Spawn points:\n";
			for (size_t i = 0; i < g_rules->spawn_points.size(); ++i)
			{
				const SpawnPointSet& set = g_rules->spawn_points[i];
				out << "  " << set.name << ": " << (i < g_spawn_states.size() ? g_spawn_states[i].count : 0) << " of target " << set.target
					<< " within " << static_cast<int>(set.area_radius / kFoundation) << " foundations at the last census";
				if (i < g_spawn_states.size())
				{
					const SpawnSetState& state = g_spawn_states[i];
					out << "; spawned " << state.spawned << ", failed " << state.failed << " since load";
					if (!state.last.empty())
						out << "; last: " << state.last;
					out << "\n    points:";
					for (size_t p = 0; p < set.points.size(); ++p)
						out << (p == 0 ? " " : ", ") << p + 1 << " " << state.point_ok[p] << " ok/" << state.point_failed[p] << " failed";
				}
				out << "\n";
			}
		}
		AppendFailingZones(out, 10);
		if (g_rules != nullptr && (g_rules->auto_disable.enabled || !g_rules->auto_disabled_zones.empty()))
			out << "Auto-disabled zones: " << g_rules->auto_disabled_zones.size() << " in " << AutoAreasFileName(g_rules->name) << " ("
				<< g_auto_zones_disabled << " switched off since load"
				<< (g_rules->auto_disable.enabled ? "; switching off at " + std::to_string(g_rules->auto_disable.min_failed_passes) +
					"+ failed passes, at most " + std::to_string(g_rules->auto_disable.max_zones) : std::string("; AutoDisableZones off, kept off anyway"))
				<< ")\n";
		if (g_rules != nullptr && (!g_rules->enable_zones.empty() || !g_rules->disable_zones.empty() || !g_rules->auto_disabled_zones.empty()))
		{
			size_t auto_shown = 0;
			for (const EnabledZone& entry : g_enable_zone_list)
				auto_shown += entry.is_auto ? 1 : 0;
			out << "EnableZones/DisableZones: " << g_enable_zone_list.size() - auto_shown << " of "
				<< g_rules->enable_zones.size() + g_rules->disable_zones.size() << " named zones found, plus " << auto_shown
				<< " auto-disabled; switched " << g_zones_switched_on << " time(s) since load\n";
			for (const EnabledZone& entry : g_enable_zone_list)
			{
				if (entry.is_auto)
					continue;
				out << "  " << entry.name << ": " << (ZoneField<bool>(entry.zone, "bEnabled") ? "enabled" : "DISABLED")
					<< " (kept " << (entry.on ? "on" : "off") << ")\n";
			}
			if (auto_shown > 0)
				out << "  (auto-disabled zones: " << kCmdList << " failing lists them)\n";
		}
		if (g_ocean_band.enabled)
		{
			out << "Genesis ocean band (" << (g_ocean_band.remove ? "removing" : "report only") << "; Z " << static_cast<int>(kBandBottomZ)
				<< " to " << static_cast<int>(kBandTopZ) << ", to " << static_cast<int>(kBandCoralTopZ) << " under the coral zone): "
				<< g_band_last << " in it at the last census, " << g_band_queued << " queued for removal since load\n";
			std::vector<std::pair<size_t, int>> rows;
			for (const auto& [c, n] : g_band_last_by_class)
				rows.emplace_back(n, c);
			std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			if (!rows.empty())
			{
				out << "  by class:";
				for (size_t i = 0; i < rows.size() && i < 8; ++i)
					out << (i == 0 ? " " : ", ") << g_classes[rows[i].second].info.short_name << " " << rows[i].first;
				out << "\n";
			}
			for (const BandSpot& spot : g_band_recent)
				out << "  at " << static_cast<int>(spot.x) << " " << static_cast<int>(spot.y) << " " << static_cast<int>(spot.z) << " ("
					<< g_classes[spot.class_index].info.short_name << ")\n";
		}
		out << "Summoned (appeared outside a zone spawn): " << g_summoned.size() << " tracked, " << g_summoned_seen
			<< " since load; zone spawn calls " << g_zone_spawn_calls
			<< (g_zone_hook_installed ? "" : " (hook not installed)")
			<< (g_settings.ignore_summoned ? "" : " (IgnoreSummoned off)") << "\n";
		{
			// Which classes the last census found marked summoned, largest first.
			std::vector<std::pair<int, size_t>> rows;
			for (size_t c = 0; c < g_last.summoned_by_class.size() && c < g_classes.size(); ++c)
			{
				if (g_last.summoned_by_class[c] > 0)
					rows.emplace_back(g_last.summoned_by_class[c], c);
			}
			std::sort(rows.rbegin(), rows.rend());
			if (!rows.empty())
			{
				out << "  summoned at the last census:";
				for (size_t i = 0; i < rows.size() && i < 8; ++i)
					out << (i == 0 ? " " : ", ") << rows[i].first << " " << g_classes[rows[i].second].info.short_name;
				out << (rows.size() > 8 ? ", ...\n" : "\n");
			}
		}

		// Ruled classes and groups show the live count: the last census, minus what it queued for removal,
		// plus spawns since. A census count over a limit would only show what is already on its way out.
		const bool live = g_counts_ready;
		auto count_now = [&](size_t c) { return live && c < g_class_counts.size() ? g_class_counts[c] : g_last.wild_by_class[c]; };
		AppendUnderpopulated(out);
		out << (live ? "Ruled classes (now, after queued removals):\n" : "Ruled classes (last census):\n");
		for (size_t c = 0; c < g_classes.size() && c < g_last.wild_by_class.size(); ++c)
		{
			const ClassRule& rule = g_classes[c].rule;
			if (rule.blocked && count_now(c) > 0)
				out << "  " << g_classes[c].info.short_name << ": " << count_now(c) << " [blocked]\n";
			else if (rule.limit != kNoLimit)
				out << "  " << g_classes[c].info.short_name << ": " << count_now(c) << " / " << rule.limit << "\n";
		}
		if (g_rules != nullptr)
		{
			for (size_t g = 0; g < g_rules->groups.size(); ++g)
			{
				int total = 0;
				for (size_t c = 0; c < g_classes.size() && c < g_last.wild_by_class.size(); ++c)
				{
					const auto& member_of = g_classes[c].rule.groups;
					if (std::find(member_of.begin(), member_of.end(), static_cast<int>(g)) != member_of.end())
						total += count_now(c);
				}
				out << "  group " << g_rules->groups[g].name << ": " << total << " / " << g_rules->groups[g].max;
				std::string members;
				for (size_t c = 0; c < g_classes.size() && c < g_last.wild_by_class.size(); ++c)
				{
					const auto& member_of = g_classes[c].rule.groups;
					if (std::find(member_of.begin(), member_of.end(), static_cast<int>(g)) != member_of.end())
						members += (members.empty() ? "" : ", ") + g_classes[c].info.short_name + " " + std::to_string(count_now(c));
				}
				out << " (" << members << ")\n";
			}
			for (size_t d = 0; d < g_rules->density.size(); ++d)
			{
				const DensityRule& rule = g_rules->density[d];
				out << "  density " << rule.name << ": max " << rule.max << " per " << static_cast<int>(rule.size / kFoundation)
					<< " foundations" << (rule.exclude.empty() ? "" : ", with exclusions") << "\n";
				if (d < g_last.hotspots.size() && !g_last.hotspots[d].empty())
				{
					out << "    fullest cubes last census (before thinning):\n";
					for (const DensityHotspot& spot : g_last.hotspots[d])
					{
						out << "      " << spot.count << " at " << static_cast<int>(spot.x) << " " << static_cast<int>(spot.y) << " "
							<< static_cast<int>(spot.z) << " (";
						for (size_t k = 0; k < spot.classes.size() && k < 4; ++k)
						{
							const int c = spot.classes[k].second;
							out << (k == 0 ? "" : ", ") << spot.classes[k].first << " "
								<< (c >= 0 && static_cast<size_t>(c) < g_classes.size() ? g_classes[c].info.short_name : std::string("?"));
						}
						out << (spot.classes.size() > 4 ? ", ...)" : ")") << "\n";
					}
				}
			}
			if (!g_rules->density.empty())
			{
				out << "  density skips: caves " << (g_rules->density_skip.caves ? "on" : "off") << "";
				for (const DensityArea& area : g_rules->density_skip.areas)
					out << ", " << (area.name.empty() ? std::string("area") : area.name) << " (" << static_cast<int>(area.radius / kFoundation)
						<< " foundations)";
				out << "\n  density removals planned by the last census: " << g_last.too_dense << "\n";
			}
			for (const BlockArea& area : g_rules->block_areas)
			{
				out << "  block area " << (area.name.empty() ? std::string("(unnamed)") : area.name) << ": "
					<< static_cast<int>(area.radius / kFoundation) << " foundations around " << static_cast<int>(area.x) << " "
					<< static_cast<int>(area.y);
				if (area.has_z)
					out << " " << static_cast<int>(area.z) << " (sphere)";
				else
					out << " (any height)";
				out << (area.is_auto ? " (auto)" : "") << "\n";
			}
			if (!g_rules->block_areas.empty())
			{
				out << "  block areas: " << g_block_area_queued << " queued since load, " << g_last.in_block_area
					<< " inside at the last census; zones stopped " << g_zones_stopped << " (" << g_stopped_zone_refusals
					<< " entries refused)\n";
				size_t auto_count = 0;
				for (const BlockArea& area : g_rules->block_areas)
					auto_count += area.is_auto ? 1 : 0;
				if (g_rules->auto_block.enabled || auto_count > 0)
					out << "  auto block areas: " << auto_count << " (" << g_auto_areas_added << " added since load"
						<< (g_rules->auto_block.enabled ? "; adding at " + std::to_string(g_rules->auto_block.min_removed) + "+ removed within " +
							std::to_string(static_cast<int>(kRepeatSpotReach / kFoundation)) + " foundations, up to " +
							std::to_string(g_rules->auto_block.max_radius_foundations) + " foundations wide, at most " +
							std::to_string(g_rules->auto_block.max_areas) : std::string("; AutoBlockRepeats off, kept from ") + AutoAreasFileName(g_rules->name))
						<< ")\n";
				for (const auto& [zone, stats] : g_zone_stats)
				{
					if (stats.stopped && !stats.by_mesh)
						out << "    stopped: " << ObjectName(zone) << " (" << stats.inside << " spawned into " << stats.area << "; last at "
							<< static_cast<int>(stats.x) << " " << static_cast<int>(stats.y) << " " << static_cast<int>(stats.z) << ")\n";
				}
			}
			if (g_rules->under_mesh.enabled)
			{
				out << "  under mesh (" << (g_rules->under_mesh.remove ? "removing: below on two censuses" :
					g_rules->under_mesh.remove_no_ground ? "report only; removing those with no ground below, on two censuses" : "report only")
					<< (g_rules->under_mesh.include_stasis ? ", stasis included" : ", awake only") << "): "
					<< g_mesh_checks << " tested, avg "
					<< (g_mesh_checks > 0 ? g_mesh_total_us / g_mesh_checks : 0.0) << " us, max " << g_mesh_max_us << " us, "
					<< g_mesh_suspects << " suspects since load";
				if (g_rules->under_mesh.ignore_foliage)
					out << ", " << g_mesh_foliage_clear << " foliage hits with ground below counted clear";
				out << ", " << g_mesh_in_exclusion_zone << " skipped in the map's exclusion zones";
				out << "; " << g_mesh_queue.size() << " waiting for this census";
				if (g_rules->under_mesh.remove || g_rules->under_mesh.remove_no_ground)
					out << "; " << g_mesh_removal_queued << " queued for removal since load, " << g_mesh_first_below.size()
						<< " found below once, waiting for a second census";
				out << "\n";
				if (MeshZoneStopping())
				{
					size_t tracked_zones = 0;
					for (const auto& [zone, stats] : g_zone_stats)
						tracked_zones += stats.under > 0 ? 1 : 0;
					out << "    zones stopped for spawning under the mesh: " << g_mesh_zones_stopped << " (stop after "
						<< kMeshZoneStopAfter << " removals with at most 1 clear per " << kMeshZoneClearRatio << "; " << tracked_zones
						<< " zones with removals since reload, " << g_creature_zone.size() << " creatures traced to their zone)\n";
					for (const auto& [zone, stats] : g_zone_stats)
					{
						if (stats.stopped && stats.by_mesh)
						{
							out << "      stopped: " << ObjectName(zone) << " (" << stats.under << " removed, " << stats.clear
								<< " clear; last at " << static_cast<int>(stats.x) << " " << static_cast<int>(stats.y) << " "
								<< static_cast<int>(stats.z) << ")\n";
						}
					}
				}
				if (!g_mesh_suspects_by_class.empty())
				{
					std::vector<std::pair<uint32_t, int>> by_class;
					for (const auto& [c, n] : g_mesh_suspects_by_class)
						by_class.emplace_back(n, c);
					std::sort(by_class.rbegin(), by_class.rend());
					out << "    suspects by class:";
					for (size_t i = 0; i < by_class.size() && i < 10; ++i)
					{
						const int c = by_class[i].second;
						out << (i == 0 ? " " : ", ") << by_class[i].first << " "
							<< (c >= 0 && static_cast<size_t>(c) < g_classes.size() ? g_classes[c].info.short_name : std::string("?"));
					}
					out << (by_class.size() > 10 ? ", ...\n" : "\n");
				}
				// Spots where removals keep happening: a spawn point inside the terrain. Each comes with a BlockAreas
				// line to paste, so the zone is stopped instead of feeding the queue.
				// Without Remove, the spots come from suspects instead: where they keep turning up.
				const bool from_removals = g_rules->under_mesh.remove;
				const std::deque<RemovalPoint>& source = from_removals ? g_mesh_removal_points : g_mesh_suspect_points;
				const std::vector<RemovalPoint> points(source.begin(), source.end());
				const std::vector<RepeatSpot> spots = FindRepeatSpots(points, kRepeatSpotReach, kRepeatSpotMinimum, g_rules->block_areas, 10);
				const char* found = from_removals ? " removed" : " suspects";
				if (!spots.empty())
				{
					out << "    repeat spots (" << kRepeatSpotMinimum << "+" << found << " within " << static_cast<int>(kRepeatSpotReach / kFoundation)
						<< " foundations, not yet in a block area); check each, then paste into BlockAreas:\n";
					for (size_t i = 0; i < spots.size(); ++i)
					{
						const RepeatSpot& spot = spots[i];
						std::string classes;
						for (size_t k = 0; k < spot.classes.size() && k < 3; ++k)
						{
							const int c = spot.classes[k].second;
							classes += (k == 0 ? "" : ", ") + std::to_string(spot.classes[k].first) + " " +
								(c >= 0 && static_cast<size_t>(c) < g_classes.size() ? g_classes[c].info.short_name : std::string("?"));
						}
						const std::string first_class = !spot.classes.empty() && spot.classes[0].second >= 0 &&
							static_cast<size_t>(spot.classes[0].second) < g_classes.size() ? g_classes[spot.classes[0].second].info.short_name : "spot";
						const std::string ground_text = RepeatSpotGround(spot);
						out << "      " << spot.count << found << " (" << classes << (ground_text.empty() ? "" : "; " + ground_text) << "):\n"
							<< "        { \"Name\": \"Repeat " << (i + 1) << " " << first_class << "\", \"Location\": [ "
							<< static_cast<int>(spot.x) << ", " << static_cast<int>(spot.y) << ", " << static_cast<int>(spot.z)
							<< " ], \"RadiusInFoundations\": " << spot.radius_foundations << " }\n";
					}
				}
				for (const MeshSuspect& suspect : g_mesh_recent)
				{
					const int c = suspect.class_index;
					out << "    " << (c >= 0 && static_cast<size_t>(c) < g_classes.size() ? g_classes[c].info.short_name : std::string("?"))
						<< " at " << static_cast<int>(suspect.x) << " " << static_cast<int>(suspect.y) << " " << static_cast<int>(suspect.z)
						<< " (" << (suspect.overlapping ? "overlapping" : "below") << (suspect.in_stasis ? ", in stasis" : "") << ", hit " << suspect.hit
						<< "; " << MeshHeights(suspect.hit_above, suspect.ground, suspect.ground_below) << ")\n";
				}
			}
			if (g_rules->overlap.enabled)
			{
				out << "  overlap: inside another creature when closer than " << g_rules->overlap.fraction
					<< " of their summed radii" << (g_rules->overlap.exclude.empty() ? "" : ", with exclusions")
					<< "; " << g_last.overlapping << " found by the last census\n";
				auto name = [](int c) { return c >= 0 && static_cast<size_t>(c) < g_classes.size() ? g_classes[c].info.short_name : std::string("?"); };
				for (const OverlapSample& sample : g_last.overlap_samples)
					out << "    " << name(sample.removed_class) << " inside " << name(sample.kept_class) << " at "
						<< static_cast<int>(sample.x) << " " << static_cast<int>(sample.y) << " " << static_cast<int>(sample.z) << "\n";
			}
		}
		for (size_t f = 0; f < g_settings.report_families.size() && f < g_last.family_wild.size(); ++f)
		{
			out << "  " << g_settings.report_families[f].label << ": " << g_last.family_wild[f] << " without a mission, "
				<< g_last.family_mission[f] << " mission-owned\n";
		}

		// The ten largest classes nothing caps the number of: candidates for a limit. A density or overlap rule
		// for every class doesn't cap a class, so it doesn't keep one off this list.
		std::vector<std::pair<int, size_t>> unruled;
		for (size_t c = 0; c < g_classes.size() && c < g_last.wild_by_class.size(); ++c)
		{
			const ClassRule& rule = g_classes[c].rule;
			if (rule.limit == kNoLimit && rule.groups.empty() && !rule.blocked && !rule.is_protected && g_last.wild_by_class[c] > 0)
				unruled.emplace_back(g_last.wild_by_class[c], c);
		}
		std::sort(unruled.begin(), unruled.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		if (!unruled.empty())
			out << "Largest without a limit:\n";
		for (size_t i = 0; i < unruled.size() && i < 10; ++i)
			out << "  " << g_classes[unruled[i].second].info.short_name << ": " << unruled[i].first << "\n";
		return out.str();
	}

	// Rules: what this server is actually running with, each map value marked as its own or from Default.
	// SpawnControl.ExportSpots: writes <Section>.spots.json and <Section>.spots.csv to the SharedConfig folder.
	std::string ExportSpotsText()
	{
		DropGoneZones();
		if (!g_settings_loaded || g_rules == nullptr)
			return "No map section is in use; nothing to export.\n";
		if (g_settings.auto_folder.empty())
			return "ExportSpots needs a SharedConfig folder to write the report in.\n";
		// Servers sharing Default would overwrite each other's report: name it after the map then.
		const std::string base = g_rules == &g_settings.default_rules ? g_map_name : g_rules->name;
		SpotReportInput input;
		input.map = g_map_name;
		input.section = g_rules->name;
		input.now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
		for (const ClassEntry& entry : g_classes)
		{
			input.class_names.push_back(entry.info.short_name);
			input.class_paths.push_back(entry.info.path);
		}
		input.block_areas = g_rules->block_areas;
		const std::vector<SpotEvent> events(g_spot_events.begin(), g_spot_events.end());
		const SpotReport report = BuildSpotReport(events, input, kRepeatSpotReach, kRepeatSpotMinimum);

		const std::filesystem::path folder = SpawnControl::detail::PathFromUtf8(g_settings.auto_folder);
		const std::filesystem::path json_path = folder / SpawnControl::detail::PathFromUtf8(SpotReportFileName(base, "json"));
		const std::filesystem::path csv_path = folder / SpawnControl::detail::PathFromUtf8(SpotReportFileName(base, "csv"));
		const auto write = [](const std::filesystem::path& path, const std::string& text) {
			auto temporary_path = path;
			temporary_path += ".tmp";
			{
				std::ofstream file(temporary_path, std::ios::binary | std::ios::trunc);
				file << text;
				file.close();
				if (!file)
					throw std::runtime_error("write failed for " + SpawnControl::detail::Utf8FromPath(temporary_path));
			}
			std::filesystem::rename(temporary_path, path);
		};
		try
		{
			write(json_path, report.json.dump(2) + "\n");
			write(csv_path, report.csv);
		}
		catch (const std::exception& error)
		{
			PluginLog()->error("ExportSpots: {}", error.what());
			return std::string("Could not write the spot report: ") + error.what() + "\n";
		}
		std::ostringstream out;
		out << "Spot report: " << report.spots << " spots (" << report.removals_in_spots << " of " << events.size()
			<< " under-mesh removals since load) and " << g_rules->block_areas.size() << " block areas, written to "
			<< SpawnControl::detail::Utf8FromPath(json_path) << " and " << SpotReportFileName(base, "csv") << "\n";
		if (events.size() >= kSpotEventsKept)
			out << "Only the newest " << kSpotEventsKept << " removals are kept.\n";
		PluginLog()->info("{}", out.str().substr(0, out.str().size() - 1));
		return out.str();
	}

	std::string RulesText()
	{
		std::ostringstream out;
		out << "SpawnControl rules: section " << (g_rules != nullptr ? g_rules->name : std::string("none")) << " for "
			<< g_section_source << "\n";
		out << "Read from: " << SourcesText() << "\n";
		out << "General: RemovalsPerTick " << g_settings.removals_per_tick << ", CensusIntervalSeconds " << g_settings.census_interval_seconds
			<< ", CensusActorsPerTick " << g_settings.census_actors_per_tick << ", NearPlayerDistance " << g_settings.near_player_distance
			<< ", LogRemovals " << (g_settings.log_removals ? "true" : "false") << ", RefuseFullEntries "
			<< (g_settings.refuse_full_entries ? "true" : "false") << ", IgnoreSummoned " << (g_settings.ignore_summoned ? "true" : "false") << ", ChurnRemoved "
			<< g_settings.churn_removed << " of " << kChurnWindow << "\n";
		if (g_ocean_band.enabled)
			out << kOceanBandKey << ": " << (g_ocean_band.remove ? "removing" : "report only") << " (ASA Genesis 1 ocean band)\n";
		out << "Protect.Buffs:";
		for (const std::string& buff : g_settings.protected_buffs)
			out << " " << buff;
		out << (g_settings.protected_buffs.empty() ? " (none)" : " (under-mesh checks still apply)") << "\n";
		if (g_rules == nullptr)
		{
			out << "No section for this map and no Default section, so nothing is ruled here\n";
			return out.str();
		}
		if (!g_settings.has_default)
			out << "No Default section; every value below is this section's own\n";
		for (const std::string& line : DescribeRules(*g_rules))
			out << "  " << line << "\n";
		if (!g_settings.warnings.empty())
			out << g_settings.warnings.size() << " config warning(s) at the last load; they are in the log\n";
		return out.str();
	}

	std::string ReloadCommandText()
	{
		DropGoneZones();
		std::string error;
		if (!ReloadSettings(error))
		{
			PluginLog()->error("Config reload failed: {}", error);
			return "SpawnControl reload failed, old settings kept: " + error;
		}
		std::string text = "SpawnControl reloaded: section " + (g_rules != nullptr ? g_rules->name : std::string("none")) +
			" for " + g_section_source;
		if (!g_settings.warnings.empty())
			text += "; " + std::to_string(g_settings.warnings.size()) + " warning(s) in the log";
		return text;
	}

	std::string CommandArgument(const FString* command)
	{
		if (command == nullptr)
			return {};
		std::istringstream words(command->ToString());
		std::string word;
		words >> word; // the command itself
		std::string rest;
		std::getline(words, rest);
		const size_t start = rest.find_first_not_of(' ');
		return start == std::string::npos ? std::string() : rest.substr(start);
	}

	void SendAdmin(AShooterPlayerController* player, const std::string& text, bool ok = true)
	{
		std::istringstream lines(text);
		std::string line;
		while (std::getline(lines, line))
		{
			const std::wstring wide = AsaApi::Tools::Utf8Decode(line);
			AsaApi::GetApiUtils().SendServerMessage(player, ok ? FColorList::Green : FColorList::Red, L"{}", wide.c_str());
		}
	}

	AShooterPlayerController* AdminFrom(APlayerController* controller)
	{
		auto* player = static_cast<AShooterPlayerController*>(controller);
		if (player == nullptr || !player->bIsAdmin()())
			return nullptr;
		return player;
	}

	// MeshHere: the game's under-mesh test on every creature near the admin, right now, whatever its state.
	std::string MeshHereText(const FVector& at, int radius_foundations)
	{
		UWorld* world = World();
		if (world == nullptr)
			return "No world.\n";
		const double radius = radius_foundations * kFoundation;
		struct Row
		{
			double distance = 0;
			bool under = false;
			std::string text;
		};
		size_t under_count = 0;
		std::vector<Row> rows;
		UClass* dino_class = APrimalDinoCharacter::GetPrivateStaticClass();
		auto& levels = world->LevelsField();
		for (int32 l = 0; l < levels.Num(); ++l)
		{
			ULevel* level = levels[l].Get();
			if (level == nullptr)
				continue;
			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			for (int a = 0; a < actors.Num(); ++a)
			{
				AActor* actor = actors[a];
				if (actor == nullptr || !actor->IsA(dino_class))
					continue;
				APrimalDinoCharacter* dino = static_cast<APrimalDinoCharacter*>(actor);
				FVector location = dino->GetLocation();
				const double distance = std::sqrt(DistanceSquared(location, at));
				if (distance > radius)
					continue;

			const bool excluded = UVictoryCore::IsBoundsInUndermeshExclusionZone(World(), &location, 200.0f);
				FVector hit_location(0, 0, 0);
				bool overlapping = false;
				UActorComponent* hit = nullptr;
				const bool under = UVictoryCore::IsUnderMesh(dino, &hit_location, &overlapping, &hit, false, 0.0f);
				const std::string hit_name = HitClassName(hit);
				double ground_below = 0;
				const GroundBelow ground = TraceGroundBelow(dino, location, ground_below);
				const std::string heights = under ?
					MeshHeights(static_cast<double>(hit_location.Z) - static_cast<double>(location.Z), ground, ground_below) :
					ground == GroundBelow::Found ? "ground " + FoundationsText(ground_below) + " fdn below" :
					"no ground within " + std::to_string(static_cast<int>(kGroundTraceReach / kFoundation)) + " fdn below";
				const Kind kind = Classify(dino);
				const char* kind_name = kind == Kind::Wild ? "wild" : kind == Kind::Mission ? "mission" : kind == Kind::Summoned ? "summoned" : "tamed/dead";
				const int class_index = ClassIndexFor(dino->ClassField());
				std::ostringstream line;
				line << g_classes[class_index].info.short_name << " " << static_cast<int>(distance / kFoundation) << " fdn, "
					<< static_cast<int>((static_cast<double>(location.Z) - static_cast<double>(at.Z)) / kFoundation) << " fdn up/down: "
					<< kind_name << (dino->bStasised()() ? ", in stasis" : ", awake") << " -> "
					<< (under ? (overlapping ? "UNDER (overlapping)" : "UNDER (below)") : "clear") << ", hit " << hit_name << "; " << heights
					<< (excluded ? " [map exclusion zone]" : "")
					<< (under && g_rules != nullptr && g_rules->under_mesh.ignore_foliage && IsFoliageHit(hit_name) &&
						ground == GroundBelow::Found ? " [foliage with ground below: counted clear]" : "")
					<< (g_mesh_reported.count(WeakKey(GetWeakReference(dino))) > 0 ? " [already reported]" : "");
				rows.push_back({ distance, under, line.str() });
				if (under)
					++under_count;
			}
		}
		// Under first, then nearest first, so a long list never hides a hit.
		std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.under != y.under ? x.under : x.distance < y.distance; });
		std::ostringstream out;
		out << "Under-mesh test on " << rows.size() << " creature(s) within " << radius_foundations << " foundations of "
			<< static_cast<int>(at.X) << " " << static_cast<int>(at.Y) << " " << static_cast<int>(at.Z) << ": "
			<< (rows.size() - under_count) << " clear, " << under_count << " under\n";
		for (size_t i = 0; i < rows.size() && i < 40; ++i)
			out << "  " << rows[i].text << "\n";
		if (rows.size() > 40)
			out << "  ... " << (rows.size() - 40) << " more\n";
		return out.str();
	}

	// Zones: the spawn zones around the admin and what each is doing, for zones that spawn too little.
	// Zone managers have no useful location of their own, so distance is to their spawn and zone volumes.
	template <typename T>
	T& ZoneField(ANPCZoneManager* zone, const char* name)
	{
		return *GetNativePointerField<T*>(zone, (std::string("ANPCZoneManager.") + name).c_str());
	}

	// Finds the zones EnableZones and DisableZones name (search, once the world exists) and keeps each in its
	// state: EnableZones on, DisableZones off (a name in both is kept off). Checked again after every census:
	// if something keeps switching a zone back, the log shows it each time.
	void EnableNamedZones(bool search)
	{
		if (search)
		{
			// Zones kept off until now: one that is no longer listed runs again.
			std::vector<std::string> was_off;
			for (const EnabledZone& entry : g_enable_zone_list)
			{
				if (!entry.on)
					was_off.push_back(entry.name);
			}
			g_enable_zone_list.clear();
			UWorld* world = World();
			if (g_rules == nullptr || world == nullptr)
				return;
			// An unreadable auto file is no reason to start its zones; they stay as they are.
			if (g_rules->auto_file_unreadable)
				was_off.clear();
			// Wanted state per name; DisableZones last so it wins over EnableZones.
			std::vector<std::pair<std::string, bool>> wanted;
			for (const std::string& name : g_rules->enable_zones)
				wanted.emplace_back(name, true);
			for (const std::string& name : g_rules->disable_zones)
			{
				bool replaced = false;
				for (auto& [existing, on] : wanted)
					if (EqualsNoCase(existing, name))
					{
						on = false;
						replaced = true;
					}
				if (!replaced)
					wanted.emplace_back(name, false);
			}
			const size_t first_auto = wanted.size();   // AutoDisableZones' own list, after the map file's
			for (const std::string& name : g_rules->auto_disabled_zones)
			{
				bool listed = false;
				for (const auto& [existing, on] : wanted)
					listed = listed || EqualsNoCase(existing, name);
				if (!listed)
					wanted.emplace_back(name, false);
			}
			if (wanted.empty() && was_off.empty())
				return;
			std::vector<bool> found(wanted.size(), false);
			g_zone_class_known.clear();
			size_t zones_seen = 0;
			auto& levels = world->LevelsField();
			for (int32 l = 0; l < levels.Num(); ++l)
			{
				ULevel* level = levels[l].Get();
				if (level == nullptr)
					continue;
				TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
				for (int a = 0; a < actors.Num(); ++a)
				{
					AActor* actor = actors[a];
					if (actor == nullptr || !IsZoneManager(actor, g_zone_class_known))
						continue;
					++zones_seen;
					ANPCZoneManager* zone = reinterpret_cast<ANPCZoneManager*>(actor);
					const std::string name = ObjectName(zone);
					bool listed = false;
					for (size_t i = 0; i < wanted.size(); ++i)
					{
						listed = listed || EqualsNoCase(name, wanted[i].first);
						if (!found[i] && EqualsNoCase(name, wanted[i].first))
						{
							TrackZone(zone);
							found[i] = true;
							g_enable_zone_list.push_back({ zone, name, wanted[i].second, i >= first_auto });
						}
					}
					if (!listed && !ZoneField<bool>(zone, "bEnabled") && std::find(was_off.begin(), was_off.end(), name) != was_off.end())
					{
						ZoneField<bool>(zone, "bEnabled") = true;
						PluginLog()->info("Zone {} is no longer on a DisableZones list; switched on", name);
					}
				}
			}
			std::vector<std::string> gone;   // auto-disabled zones no longer on the map (renamed by a game update)
			for (size_t i = 0; i < found.size(); ++i)
			{
				if (found[i])
					continue;
				if (i >= first_auto)
					gone.push_back(wanted[i].first);
				else
					PluginLog()->warn("{}: no spawn zone named {} on this map", wanted[i].second ? "EnableZones" : "DisableZones",
						wanted[i].first);
			}
			// Only with the map's zones in view: a search that saw none must not empty the list.
			if (!gone.empty() && zones_seen > 0 && g_rules != &g_settings.default_rules && !g_settings.auto_folder.empty())
			{
				// AutoDisableZones finds them again under their new names if they still fail.
				MapRules& rules = const_cast<MapRules&>(*g_rules);
				for (const std::string& name : gone)
				{
					PluginLog()->info("AutoDisableZones: {} is no longer on this map; dropped from {}", name, AutoAreasFileName(rules.name));
					rules.auto_disabled_zones.erase(std::remove_if(rules.auto_disabled_zones.begin(), rules.auto_disabled_zones.end(),
						[&](const std::string& listed) { return EqualsNoCase(listed, name); }), rules.auto_disabled_zones.end());
				}
				SaveAutoAreas();
			}
		}
		for (const EnabledZone& entry : g_enable_zone_list)
		{
			bool& enabled = ZoneField<bool>(entry.zone, "bEnabled");
			if (enabled == entry.on)
				continue;
			enabled = entry.on;
			if (entry.on)
				PluginLog()->info(g_zones_switched_on == 0 || search ? "EnableZones: switched on {} (it was disabled)"
					: "EnableZones: {} was disabled again; switched back on", entry.name);
			else if (entry.is_auto)
				PluginLog()->info(g_zones_switched_on == 0 || search ? "AutoDisableZones: kept off {} (in the auto list; it was enabled)"
					: "AutoDisableZones: {} was enabled again; switched back off", entry.name);
			else
				PluginLog()->info(g_zones_switched_on == 0 || search ? "DisableZones: switched off {} (it was enabled)"
					: "DisableZones: {} was enabled again; switched back off", entry.name);
			++g_zones_switched_on;
		}
	}

	// After each census: zones that keep failing on their own (ShouldAutoDisableZone) are switched off and
	// added to the DisableZones list of <Map>.auto.json, so they stay off after a restart.
	void RunAutoDisableZones()
	{
		if (g_rules == nullptr || !g_rules->auto_disable.enabled || !g_zone_hook_installed)
			return;
		const char* reason = nullptr;
		if (g_rules == &g_settings.default_rules)
			reason = "this map has no map file of its own to keep auto-disabled zones for";
		else if (g_settings.auto_folder.empty())
			reason = "it needs a SharedConfig folder to keep <Map>.auto.json in";
		if (reason != nullptr)
		{
			if (!g_auto_disable_warned)
				PluginLog()->warn("AutoDisableZones is on for {} but {}; nothing switched off", g_rules->name, reason);
			g_auto_disable_warned = true;
			return;
		}
		MapRules& rules = const_cast<MapRules&>(*g_rules); // g_rules points into g_settings, which is not const
		const auto listed = [&](const std::string& name) {
			for (const std::vector<std::string>* list : { &rules.enable_zones, &rules.disable_zones, &rules.auto_disabled_zones })
				for (const std::string& entry : *list)
					if (EqualsNoCase(entry, name))
						return true;
			return false;
		};
		bool added = false;
		for (const auto& [zone, calls] : g_zone_calls)
		{
			if (rules.auto_disabled_zones.size() >= static_cast<size_t>(rules.auto_disable.max_zones))
			{
				if (!g_auto_disable_warned)
					PluginLog()->warn("AutoDisableZones: {} already holds MaxZones ({}); no more zones switched off",
						AutoAreasFileName(rules.name), rules.auto_disable.max_zones);
				g_auto_disable_warned = true;
				break;
			}
			if (!ZoneField<bool>(zone, "bEnabled"))
				continue;
			const auto stats = g_zone_stats.find(zone);
			if (stats != g_zone_stats.end() && stats->second.stopped)
				continue;
			const int64_t failures = ZoneField<int>(zone, "NumSpawnFailures") - calls.base_failures;
			int64_t spawned = ZoneField<int>(zone, "NumNPCSpawned") - calls.base_spawned;
			const auto churn = g_zone_churn.find(zone);
			if (churn != g_zone_churn.end())
				spawned = (std::max)(spawned, static_cast<int64_t>(churn->second.spawned));
			const std::string name = ObjectName(zone);
			if (!ShouldAutoDisableZone(rules.auto_disable, name, failures, spawned, calls.base_failures, calls.base_spawned, calls.refused) ||
				listed(name))
				continue;
			std::string entries;
			TArray<FNPCSpawnEntry>& list = zone->NPCSpawnEntriesField();
			for (int e = 0; e < list.Num() && e < 3; ++e)
				entries += (e == 0 ? "\"" : ", \"") + EntryName(EntryAt(list, e)) + "\"";
			if (list.Num() > 3)
				entries += " +" + std::to_string(list.Num() - 3);
			ZoneField<bool>(zone, "bEnabled") = false;
			rules.auto_disabled_zones.push_back(name);
			g_enable_zone_list.push_back({ zone, name, false, true });
			++g_auto_zones_disabled;
			added = true;
			PluginLog()->info("AutoDisableZones: switched off {} ({} failed spawn passes since load, {} spawned; before load {} failed, {} spawned; spawns {}){}", name,
				failures, (std::max)(spawned, int64_t{ 0 }), calls.base_failures, calls.base_spawned, entries.empty() ? std::string("nothing") : entries,
				ZoneField<bool>(zone, "bOnlySpawnInWater") ? "; only in water" : "");
		}
		if (added)
			SaveAutoAreas();
	}

	// Spawns one creature of a set at one of its points, with the game's own wild spawn.
	void SpawnFromSet(UWorld* world, const SpawnPointSet& set, SpawnSetState& state)
	{
		state.last_spawn = Clock::now();
		state.spawned_once = true;
		std::uniform_real_distribution<double> roll(0.0, 1.0);
		const size_t c = PickWeighted(set.classes, roll(g_spawn_rng));
		const SpawnClass& spawn_class = set.classes[c];
		UClass* cls = state.loaded[c].Get();
		if (cls == nullptr && !state.load_failed[c])
		{
			cls = UVictoryCore::BPLoadClass(FString(spawn_class.blueprint.c_str()));
			if (cls != nullptr)
				state.loaded[c] = GetWeakReference(cls);
			else
			{
				state.load_failed[c] = true;
				PluginLog()->warn("SpawnPoints \"{}\": cannot load {} ({}); that class is skipped until the next reload", set.name, spawn_class.path,
					spawn_class.blueprint);
			}
		}
		if (cls == nullptr)
		{
			++state.failed;
			return;
		}
		const size_t p = std::uniform_int_distribution<size_t>(0, set.points.size() - 1)(g_spawn_rng);
		const SpawnPoint& point = set.points[p];
		const FVector location(point.x, point.y, point.z);
		const FRotator rotation(0, std::uniform_real_distribution<double>(0.0, 360.0)(g_spawn_rng), 0);
		const bool set_level = set.min_base_level > 0;
		const int base_level = set_level ? std::uniform_int_distribution<int>(set.min_base_level, set.max_base_level)(g_spawn_rng) : 0;
		APrimalDinoCharacter* dino = APrimalDinoCharacter::SpawnDino(world, TSubclassOf<APrimalDinoCharacter>(cls), location, rotation,
			1.0f, 0, false, set_level, base_level, false, 1.0f, 0, false, true, roll(g_spawn_rng) < 0.5);
		if (dino == nullptr)
		{
			++state.failed;
			++state.point_failed[p];
			PluginLog()->warn("SpawnPoints \"{}\": the game could not place {} at point {} ({:.0f} {:.0f} {:.0f})", set.name, spawn_class.short_name,
				p + 1, point.x, point.y, point.z);
			return;
		}
		++state.spawned;
		++state.point_ok[p];
		UPrimalCharacterStatusComponent* status = dino->GetCharacterStatusComponent();
		const int level = status != nullptr ? status->GetCharacterLevel() : 0;
		state.last = spawn_class.short_name + " level " + std::to_string(level) + " at point " + std::to_string(p + 1);
		PluginLog()->info("SpawnPoints \"{}\": spawned {} ({} of target {} in the area before it)", set.name, state.last, state.count, set.target);
	}

	// After each census: count each set's classes in its area (wild, summoned included: what SpawnControl
	// spawns counts as summoned) and spawn one more where it is short, no faster than its interval.
	void RunSpawnPoints()
	{
		if (g_rules == nullptr || g_rules->spawn_points.empty())
			return;
		UWorld* world = World();
		if (world == nullptr)
			return;
		const std::vector<SpawnPointSet>& sets = g_rules->spawn_points;
		if (g_spawn_states.size() != sets.size())
		{
			g_spawn_states.assign(sets.size(), SpawnSetState());
			for (size_t i = 0; i < sets.size(); ++i)
			{
				g_spawn_states[i].loaded.assign(sets[i].classes.size(), {});
				g_spawn_states[i].load_failed.assign(sets[i].classes.size(), false);
				g_spawn_states[i].point_ok.assign(sets[i].points.size(), 0);
				g_spawn_states[i].point_failed.assign(sets[i].points.size(), 0);
			}
		}
		std::vector<FVector> centres;
		for (const SpawnPointSet& set : sets)
		{
			FVector centre(0, 0, 0);
			for (const SpawnPoint& point : set.points)
				centre += FVector(point.x, point.y, point.z);
			centres.push_back(centre / static_cast<double>(set.points.size()));
		}
		std::vector<int> counts(sets.size(), 0);
		UClass* dino_class = APrimalDinoCharacter::GetPrivateStaticClass();
		auto& levels = world->LevelsField();
		for (int32 l = 0; l < levels.Num(); ++l)
		{
			ULevel* level = levels[l].Get();
			if (level == nullptr)
				continue;
			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			for (int a = 0; a < actors.Num(); ++a)
			{
				AActor* actor = actors[a];
				if (actor == nullptr || !actor->IsA(dino_class))
					continue;
				APrimalDinoCharacter* dino = static_cast<APrimalDinoCharacter*>(actor);
				const Kind kind = Classify(dino);
				if (kind == Kind::Other || kind == Kind::Mission)
					continue;
				const std::string& name = g_classes[ClassIndexFor(reinterpret_cast<UObject*>(dino)->ClassField())].info.short_name;
				const FVector location = dino->GetLocation();
				for (size_t i = 0; i < sets.size(); ++i)
				{
					const FVector offset = location - centres[i];
					if (offset.X * offset.X + offset.Y * offset.Y + offset.Z * offset.Z > sets[i].area_radius * sets[i].area_radius)
						continue;
					for (const SpawnClass& spawn_class : sets[i].classes)
					{
						if (EqualsNoCase(name, spawn_class.short_name))
						{
							++counts[i];
							break;
						}
					}
				}
			}
		}
		for (size_t i = 0; i < sets.size(); ++i)
		{
			SpawnSetState& state = g_spawn_states[i];
			state.count = counts[i];
			if (counts[i] >= sets[i].target)
				continue;
			// Spawns happen only right after a census, so an interval measured to the second would often miss the
			// census it was meant for and wait a whole census more: a quarter of it (at most 30 s) is allowed early.
			const int interval = sets[i].interval_seconds;
			const int slack = (std::min)(30, interval / 4);
			if (state.spawned_once &&
				std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - state.last_spawn).count() < interval - slack)
				continue;
			SpawnFromSet(world, sets[i], state);
		}
	}

	bool IsZoneManager(AActor* actor, std::unordered_map<UClass*, bool>& known)
	{
		UClass* cls = reinterpret_cast<UObject*>(actor)->ClassField();
		if (cls == nullptr)
			return false;
		const auto found = known.find(cls);
		if (found != known.end())
			return found->second;
		bool is_zone = false;
		int depth = 0;
		for (UStruct* current = cls; current != nullptr && depth < 32 && !is_zone; current = current->SuperStructField(), ++depth)
			is_zone = current->NameField().ToString().ToString() == "NPCZoneManager";
		known.emplace(cls, is_zone);
		return is_zone;
	}

	std::string ZonesHereText(const FVector& at, int radius_foundations, const std::string& filter)
	{
		DropGoneZones();
		UWorld* world = World();
		if (world == nullptr)
			return "No world.\n";
		const double radius = radius_foundations * kFoundation;
		const auto fdn = [](double units) { std::ostringstream o; o << std::fixed << std::setprecision(1) << units / kFoundation; return o.str(); };
		const auto on = [](bool value) { return value ? "on" : "off"; };
		const auto lower = [](std::string text) { for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); return text; };
		const std::string wanted = lower(filter);

		struct Box
		{
			FVector origin{}, extent{};
		};
		struct Row
		{
			ANPCZoneManager* zone = nullptr;
			double distance = 0;           // to its nearest spawn volume (zone volumes when it has none)
			std::vector<Box> spawn_boxes;
			FVector biggest{};
			int zone_volumes = 0;
			std::map<std::string, int> inside; // wild creatures inside its spawn volumes now, by class
			int inside_total = 0;
		};
		std::vector<Row> rows;
		std::unordered_map<UClass*, bool> known;
		size_t zones_seen = 0;
		const auto distance_to = [&](const Box& box) {
			const double dx = (std::max)(0.0, std::abs(at.X - box.origin.X) - box.extent.X);
			const double dy = (std::max)(0.0, std::abs(at.Y - box.origin.Y) - box.extent.Y);
			const double dz = (std::max)(0.0, std::abs(at.Z - box.origin.Z) - box.extent.Z);
			return std::sqrt(dx * dx + dy * dy + dz * dz);
		};
		const auto bounds_of = [](AActor* actor) {
			Box box;
			actor->GetActorBounds(false, &box.origin, &box.extent, false);
			return box;
		};

		auto& levels = world->LevelsField();
		for (int32 l = 0; l < levels.Num(); ++l)
		{
			ULevel* level = levels[l].Get();
			if (level == nullptr)
				continue;
			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			for (int a = 0; a < actors.Num(); ++a)
			{
				AActor* actor = actors[a];
				if (actor == nullptr || !IsZoneManager(actor, known))
					continue;
				++zones_seen;
				ANPCZoneManager* zone = reinterpret_cast<ANPCZoneManager*>(actor);
				if (!wanted.empty())
				{
					bool match = lower(ObjectName(zone)).find(wanted) != std::string::npos;
					TArray<FNPCSpawnEntry>& entries = zone->NPCSpawnEntriesField();
					for (int e = 0; e < entries.Num() && !match; ++e)
						match = lower(EntryName(EntryAt(entries, e))).find(wanted) != std::string::npos;
					if (!match)
						continue;
				}
				Row row;
				row.zone = zone;
				row.distance = (std::numeric_limits<double>::max)();
				auto& spawn_volumes = ZoneField<TArray<FLinkedZoneSpawnVolumeEntry>>(zone, "LinkedZoneSpawnVolumeEntries");
				for (int v = 0; v < spawn_volumes.Num() && v < 64; ++v)
				{
					AActor* volume = ZoneSpawnVolumeAt(spawn_volumes, v);
					if (volume == nullptr)
						continue;
					const Box box = bounds_of(volume);
					row.spawn_boxes.push_back(box);
					row.distance = (std::min)(row.distance, distance_to(box));
					if (box.extent.X * box.extent.Y * box.extent.Z > row.biggest.X * row.biggest.Y * row.biggest.Z / 8)
						row.biggest = FVector(box.extent.X * 2, box.extent.Y * 2, box.extent.Z * 2);
				}
				auto& zone_volumes = ZoneField<TArray<AActor*>>(zone, "LinkedZoneVolumes");
				for (int v = 0; v < zone_volumes.Num() && v < 64; ++v)
				{
					if (zone_volumes[v] == nullptr)
						continue;
					++row.zone_volumes;
					if (row.spawn_boxes.empty()) // zone volumes span whole oceans: only a fallback for distance
						row.distance = (std::min)(row.distance, distance_to(bounds_of(zone_volumes[v])));
				}
				if (row.distance <= radius)
					rows.push_back(std::move(row));
			}
		}
		std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.distance < b.distance; });
		constexpr size_t kShown = 12;
		if (rows.size() > kShown)
			rows.resize(kShown);

		// What is actually inside each shown zone's spawn volumes now.
		UClass* dino_class = APrimalDinoCharacter::GetPrivateStaticClass();
		for (int32 l = 0; l < levels.Num() && !rows.empty(); ++l)
		{
			ULevel* level = levels[l].Get();
			if (level == nullptr)
				continue;
			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			for (int a = 0; a < actors.Num(); ++a)
			{
				AActor* actor = actors[a];
				if (actor == nullptr || !actor->IsA(dino_class))
					continue;
				APrimalDinoCharacter* dino = static_cast<APrimalDinoCharacter*>(actor);
				const Kind kind = Classify(dino);
				if (kind == Kind::Other || kind == Kind::Mission)
					continue;
				const FVector p = dino->GetLocation();
				for (Row& row : rows)
				{
					for (const Box& box : row.spawn_boxes)
					{
						if (std::abs(p.X - box.origin.X) <= box.extent.X && std::abs(p.Y - box.origin.Y) <= box.extent.Y &&
							std::abs(p.Z - box.origin.Z) <= box.extent.Z)
						{
							++row.inside[g_classes[ClassIndexFor(static_cast<UClass*>(reinterpret_cast<UObject*>(dino)->ClassField()))].info.short_name];
							++row.inside_total;
							break;
						}
					}
				}
			}
		}

		std::ostringstream text;
		text << "Spawn zones with spawn volumes within " << radius_foundations << " foundations of " << static_cast<int>(at.X) << " "
			<< static_cast<int>(at.Y) << " " << static_cast<int>(at.Z) << (wanted.empty() ? std::string() : " matching \"" + filter + "\"") << ": "
			<< rows.size() << " shown of " << zones_seen << " zones on the map\n";
		for (const Row& row : rows)
		{
			ANPCZoneManager* zone = row.zone;
			text << ObjectName(zone) << " (" << fdn(row.distance) << " fdn away" << (ZoneField<bool>(zone, "bEnabled") ? "" : "; DISABLED")
				<< (ZoneField<bool>(zone, "bIsCaveManager") ? "; cave manager" : "") << (ZoneField<bool>(zone, "bUsesManualSpawning") ? "; manual spawning" : "")
				<< ")\n";
			text << "    target " << ZoneField<int>(zone, "UseDesiredNumberOfNPC") << " (MinDesired " << ZoneField<int>(zone, "MinDesiredNumberOfNPC")
				<< ", Max " << ZoneField<int>(zone, "MaxNumberOfNPC") << ", multiplier " << ZoneField<float>(zone, "DesiredNumberOfNPCMultiplier")
				<< "); game counters: spawned " << ZoneField<int>(zone, "NumNPCSpawned") << ", spawn failures " << ZoneField<int>(zone, "NumSpawnFailures")
				<< (ZoneField<bool>(zone, "bPrintedFailureToSpawnMessage") ? " (game logged a failure to spawn)" : "") << "\n";
			text << "    inside its spawn volumes now: " << row.inside_total << " wild";
			int listed = 0;
			std::vector<std::pair<int, std::string>> by_count;
			for (const auto& [name, count] : row.inside)
				by_count.emplace_back(count, name);
			std::sort(by_count.rbegin(), by_count.rend());
			for (const auto& [count, name] : by_count)
			{
				if (listed++ == 6)
				{
					text << ", ...";
					break;
				}
				text << (listed == 1 ? " (" : ", ") << count << " " << name;
			}
			text << (listed > 0 ? ")" : "") << "\n";
			const auto calls = g_zone_calls.find(zone);
			const auto churn = g_zone_churn.find(zone);
			const auto stats = g_zone_stats.find(zone);
			text << "    SpawnControl: " << (calls != g_zone_calls.end() ? calls->second.calls : 0) << " spawn passes since load ("
				<< (calls != g_zone_calls.end() ? calls->second.returned_true : 0) << " returned true), "
				<< (churn != g_zone_churn.end() ? churn->second.spawned : 0) << " creatures arrived ("
				<< (churn != g_zone_churn.end() ? churn->second.removed : 0) << " removed for limits)"
				<< (churn != g_zone_churn.end() && churn->second.holding ? "; HELD for churn" : "")
				<< (stats != g_zone_stats.end() && stats->second.stopped ? std::string("; STOPPED (") + (stats->second.by_mesh ? "under the mesh" : stats->second.area) + ")" : "")
				<< "\n";
			text << "    spawn volumes " << row.spawn_boxes.size();
			if (!row.spawn_boxes.empty())
				text << " (largest " << fdn(row.biggest.X) << " x " << fdn(row.biggest.Y) << " x " << fdn(row.biggest.Z) << " fdn)";
			text << ", zone volumes " << row.zone_volumes << ", spawn point overrides " << ZoneField<TArray<AActor*>>(zone, "SpawnPointOverrides").Num() << "\n";
			text << "    placement: " << ZoneField<int>(zone, "MaxNumberSpawnZoneRandomPointChecks") << " random point checks; extent test "
				<< on(ZoneField<bool>(zone, "bAllowExtentTest")) << ", overlap check " << on(ZoneField<bool>(zone, "bUseSpawnOverlapCheck"))
				<< ", blocking check " << on(ZoneField<bool>(zone, "bUseSpawnBlockingCheck")) << ", pawn blocking " << on(ZoneField<bool>(zone, "bUseSpawnPawnBlockingCheck"))
				<< ", trace for points " << on(ZoneField<bool>(zone, "bTraceForSpawnPoints"))
				<< (ZoneField<bool>(zone, "bNeverSpawnInWater") ? ", never in water" : "") << (ZoneField<bool>(zone, "bOnlySpawnInWater") ? ", only in water" : "")
				<< "; min distance from players " << fdn(ZoneField<float>(zone, "TheMinimumPlayerDistanceFromSpawnPoint")) << " fdn, structures "
				<< fdn(ZoneField<float>(zone, "TheMinimumStructureDistanceFromSpawnPoint")) << " fdn, tames "
				<< fdn(ZoneField<float>(zone, "TheMinimumTamedDinoDistanceFromSpawnPoint")) << " fdn\n";
			TArray<FNPCSpawnEntry>& entries = zone->NPCSpawnEntriesField();
			text << "    entries " << entries.Num() << ":";
			for (int e = 0; e < entries.Num() && e < 12; ++e)
				text << (e == 0 ? " " : "; ") << "\"" << EntryName(EntryAt(entries, e)) << "\" w" << EntryWeight(EntryAt(entries, e));
			text << (entries.Num() > 12 ? "; ..." : "") << "\n";
		}
		return text.str();
	}

	void ConsoleZones(APlayerController* controller, FString* command, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			// [fdn] [text]: a radius alone is capped at 300 foundations; with a text filter the whole map is
			// searched unless a radius is given (rows are capped at 12 either way).
			int radius = 30;
			bool radius_given = false;
			std::string filter;
			std::istringstream words(CommandArgument(command));
			std::string word;
			while (words >> word)
			{
				const bool is_decimal = !word.empty() &&
					std::all_of(word.begin(), word.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
				if (is_decimal && word.size() <= 6)
				{
					radius = (std::max)(1, std::stoi(word));
					radius_given = true;
				}
				else
					filter = word;
			}
			constexpr int kWholeMap = 100000; // foundations: wider than any map
			if (filter.empty())
				radius = (std::min)(radius, 300);
			else if (!radius_given)
				radius = kWholeMap;
			else
				radius = (std::min)(radius, kWholeMap);
			const std::string text = ZonesHereText(AsaApi::IApiUtils::GetPosition(admin), radius, filter);
			PluginLog()->info("Zones:\n{}", text);
			SendAdmin(admin, text);
		}
	}

	void ConsoleMeshHere(APlayerController* controller, FString* command, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const int radius_foundations = SpawnControl::detail::MeshHereRadius(CommandArgument(command));
			const std::string text = MeshHereText(AsaApi::IApiUtils::GetPosition(admin), radius_foundations);
			PluginLog()->info("MeshHere:\n{}", text);
			SendAdmin(admin, text);
		}
	}

	void ConsoleReload(APlayerController* controller, FString*, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const std::string text = ReloadCommandText();
			SendAdmin(admin, text, text.find("failed") == std::string::npos);
		}
	}

	void ConsoleList(APlayerController* controller, FString* command, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const std::string text = ListText(CommandArgument(command));
			PluginLog()->info("List:\n{}", text);
			SendAdmin(admin, text);
		}
	}

	void RconReply(RCONClientConnection* connection, RCONPacket* packet, const std::string& text)
	{
		FString reply(text);
		connection->SendMessageW(packet->Id, 0, &reply);
	}

	void RconReload(RCONClientConnection* connection, RCONPacket* packet, UWorld*)
	{
		RconReply(connection, packet, ReloadCommandText());
	}

	void RconList(RCONClientConnection* connection, RCONPacket* packet, UWorld*)
	{
		RconReply(connection, packet, ListText(CommandArgument(&packet->Body)));
	}

	void ConsoleRules(APlayerController* controller, FString*, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const std::string text = RulesText();
			PluginLog()->info("Rules:\n{}", text);
			SendAdmin(admin, text);
		}
	}

	void ConsoleExportSpots(APlayerController* controller, FString*, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const std::string text = ExportSpotsText();
			SendAdmin(admin, text, text.find("Could not") == std::string::npos);
		}
	}

	void RconExportSpots(RCONClientConnection* connection, RCONPacket* packet, UWorld*)
	{
		RconReply(connection, packet, ExportSpotsText());
	}

	void RconRules(RCONClientConnection* connection, RCONPacket* packet, UWorld*)
	{
		const std::string text = RulesText();
		PluginLog()->info("Rules:\n{}", text);
		RconReply(connection, packet, text);
	}
	// Everything registered with the API (PluginGuards.h). Plugin_Unload destroys it, which removes the
	// commands and the timer first, then the hooks. The g_*_hook_installed flags mirror the hook guards.
	struct Registrations
	{
		std::vector<PluginGuards::HookGuard> hooks;
		std::vector<PluginGuards::Registration> commands; // console + RCON commands and the timer
	};
	std::unique_ptr<Registrations> g_registrations;

	// Installs a hook the plugin can run without: returns an empty guard if SetHook fails.
	template <class Detour, class Original>
	PluginGuards::HookGuard TryHook(const char* name, Detour detour, Original** original)
	{
		try
		{
			return PluginGuards::HookGuard(name, detour, original);
		}
		catch (const std::exception&)
		{
			return {};
		}
	}
} // namespace

// Called by AsaApi when the plugin is loaded.
extern "C" __declspec(dllexport) void Plugin_Init()
{
	if (g_game_thread.load())
		return;
	Log::Get().Init(PROJECT_NAME);
	for (const char* name : { "FField.ClassPrivate", "FFieldClass.Name",
	     "FObjectPropertyBase.PropertyClass", "FArrayProperty.Inner" })
		GetAddress(static_cast<const void*>(nullptr), name);
	GetAddress(std::string("TPersistentObjectPtr<FSoftObjectPath>.Get()"));

	std::string error;
	if (!ReloadSettings(error))
	{
		PluginLog()->error("Config not loaded: {}", error);
		PluginLog()->error("Nothing is limited until config.json is fixed and {} is run", kCmdReload);
	}

	g_registrations = std::make_unique<Registrations>();
	auto& hooks = g_registrations->hooks;
	hooks.push_back(TryHook(kHookEntry, &Hook_ANPCZoneManager_IsValidNPCEntry, &ANPCZoneManager_IsValidNPCEntry_original));
	g_entry_hook_installed = hooks.back().Installed();
	if (!g_entry_hook_installed)
		PluginLog()->error("Could not hook {}; zones will keep spawning full classes for the queue to remove", kHookEntry);

	hooks.push_back(TryHook(kHookBeginPlay, &Hook_APrimalDinoCharacter_BeginPlay, &APrimalDinoCharacter_BeginPlay_original));
	g_hook_installed = hooks.back().Installed();
	if (!g_hook_installed)
		PluginLog()->error("Could not hook {}; only the census will enforce limits", kHookBeginPlay);

	hooks.push_back(TryHook(kHookZoneSpawn, &Hook_ANPCZoneManager_SpawnNPCs, &ANPCZoneManager_SpawnNPCs_original));
	g_zone_hook_installed = hooks.back().Installed();
	if (!g_zone_hook_installed)
		PluginLog()->error("Could not hook {}; summoned creatures cannot be told apart and are limited like the rest",
			kHookZoneSpawn);

	auto& commands = g_registrations->commands;
	commands.push_back(PluginGuards::ConsoleCommand(kCmdReload, &ConsoleReload));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdList, &ConsoleList));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdMeshHere, &ConsoleMeshHere));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdZones, &ConsoleZones));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdRules, &ConsoleRules));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdExportSpots, &ConsoleExportSpots));
	commands.push_back(PluginGuards::RconCommand(kCmdReload, &RconReload));
	commands.push_back(PluginGuards::RconCommand(kCmdList, &RconList));
	commands.push_back(PluginGuards::RconCommand(kCmdRules, &RconRules));
	commands.push_back(PluginGuards::RconCommand(kCmdExportSpots, &RconExportSpots));
	commands.push_back(PluginGuards::TimerCallback(kTimerId, &SafeTimer));
	commands.push_back(PluginGuards::TickCallback(kTimerId, [](float) { SafeFrame(); }));
	g_game_thread.store(GetCurrentThreadId());
}

// Called by AsaApi when the plugin is unloaded.
extern "C" __declspec(dllexport) void Plugin_Unload()
{
	if (!g_game_thread.exchange(0))
		return;
	g_registrations.reset(); // removes the callbacks and commands, then disables the hooks that installed
	g_planner.Cancel();      // waits for a census plan still being made
	g_entry_hook_installed = false;
	g_hook_installed = false;
	g_zone_hook_installed = false;
	FinishAutoAreaSaves();
}

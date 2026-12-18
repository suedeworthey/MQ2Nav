//
// PluginSettings.h
//

#pragma once

#include <glm/vec3.hpp>
#include <string>

namespace nav {

struct SettingsData
{
	// auto break navigation if keyboard input is received
	bool autobreak = false;

	// auto pause navigation if keyboard input is received
	bool autopause = false;

	// auto reload navmesh if file changes
	bool autoreload = true;

	// render targeted door objects
	bool render_doortarget = true;

	// show the MQ2Nav Tools debug ui
	bool show_ui = true;

	// show the current navigation path
	bool show_nav_path = true;

	// attempt to get unstuck
	bool attempt_unstuck = false;

	// use floor height for spawn z axis
	bool use_spawn_floor_height = true;

	// use custom extents in findNearestPoly
	bool use_find_polygon_extents = false;
	glm::vec3 find_polygon_extents{ 2, 4, 2 };

	// render pathing 3d debugging
	bool debug_render_pathing = false;

	// mapline settings
	bool map_line_enabled = true;
	uint32_t map_line_color = 0xff00ff00;
	int map_line_layer = 3;

	// nav path settings
	bool poll_navigation_path = true;

	// open doors while navigation
	bool open_doors = true;

	// ignore scripted doors
	bool ignore_scripted_doors = true;

	//------------------------------------------------------------------------
	// ledge drops (one-way "Drop" / "Drop (levitate)" links placed in the mesh)

	// use drop links at all
	bool use_drop_links = true;

	// highest fall (navmesh units) taken without levitation on "Drop" links
	float max_safe_drop_height = 20.f;

	// only take any drop link while levitating
	bool drop_links_require_levitate = false;

	//------------------------------------------------------------------------
	// hazards (spawn avoidance)

	// apply hazard rules to path calculations (per-command opt-out: noavoid)
	bool hazards_enabled = true;

	// radii used when a rule doesn't specify them
	float hazard_default_hard = 15.f;
	float hazard_default_soft = 25.f;

	// radius=rampage resolves to melee range between you and the spawn plus this margin
	float hazard_rampage_margin = 5.f;

	// seek rules: radius when not given, and how long you may be outside before nav moves you back
	float hazard_seek_default_radius = 10.f;
	int hazard_seek_grace_ms = 500;

	// anchor bonus: escape spots within an anchor (e.g. an emergency heal target's range) win over others
	float hazard_anchor_weight = 1000.f;

	// return points (return=): autonomy picks a safe spot within this distance of the point
	float hazard_return_radius = 10.f;

	// path cost multipliers (all >= 1). soft: graded penalty inside the soft ring.
	// boundary: polygons that touch a hard radius. inside: the hazard you're standing in while leaving it.
	float hazard_soft_cost_mult = 6.f;
	float hazard_boundary_cost_mult = 3.f;
	float hazard_inside_cost_mult = 20.f;

	// vertical half-extent: polygons/paths further than this above or below a hazard are not affected
	float hazard_height_extent = 15.f;

	// update intervals (ms): positions of tracked hazards, and full spawn rescans for new matches
	int hazard_refresh_ms = 200;
	int hazard_rescan_ms = 1000;

	// hysteresis: rebuild the hazard snapshot (and repath) only when a hazard moved/turned more than this
	float hazard_move_epsilon = 1.0f;
	float hazard_heading_epsilon_deg = 5.f;

	// how many times to reroute when the straightened path still cuts through a hard radius
	int hazard_postcheck_iterations = 4;

	// visuals
	bool hazard_show_overlay = true;
	// width in feet of the shaded band drawn inside each ring (0: thin lines only)
	float hazard_overlay_thickness = 1.5f;
	bool hazard_show_map = true;
	int hazard_map_layer = 3;

	//------------------------------------------------------------------------
	// hazard autonomy (/nav hazard on): getting out of hazards without a command

	// random reaction time before moving, like a player noticing the hazard: bunched around a third of the
	// way from min to max, with a few slow ones (see HazardMover::ReactionDelayMs)
	int hazard_reaction_min_ms = 250;
	int hazard_reaction_max_ms = 1000;

	// don't start another autonomous move sooner than this after the last one (a hard breach overrides)
	int hazard_retarget_min_ms = 1500;

	// also move when only inside the soft radius (preferred standoff)
	bool hazard_evade_soft = false;
	// an escape to the nearest safe spot stops where it is once the hazard it's fleeing despawns (or its rule
	// is turned off) and you're in no other hazard; off: walk on to the spot. return= moves always finish.
	bool hazard_escape_stop_on_despawn = true;

	// triggers: also react to lines spoken by players (says, tells, emotes). Off: anyone could fire them.
	bool hazard_trigger_from_players = false;

	// candidate escape points sampled around the hazard, and how they're scored:
	// path length, minus a bonus for distance from other hazards, plus a random term (varies the spot)
	int hazard_candidate_count = 12;
	float hazard_candidate_random_weight = 0.15f;
	float hazard_other_hazard_weight = 0.5f;

	// give up on an autonomous move that hasn't arrived after this long (rooted, stuck)
	int hazard_move_timeout_ms = 15000;

	// don't fight the player: after /nav stop of an autonomous move, or manual movement, wait this long
	int hazard_stop_suppress_ms = 3000;
	int hazard_manual_input_suppress_ms = 2000;

	// while moving out of a hazard, pause other things that steer the character, and resume them after.
	// Extra commands are ';'-separated. {class} is replaced by your class code (war, enc, ...).
	bool hazard_pause_macro = true;               // /mqpause on|off (only if a macro is running)
	bool hazard_pause_cwtn = true;                // CWTN class plugin (only if MQ2<class> is loaded)
	// what to do with it (HazardCWTNAction): kCwtnActionPause, or switch it to this mode (0 = manual,
	// 3 = vorpal) and back to the mode it was in afterwards
	int hazard_cwtn_action = -1;
	std::string hazard_cwtn_pause_command = "/{class} pause on";
	std::string hazard_cwtn_resume_command = "/{class} pause off";
	std::string hazard_cwtn_mode_command = "/{class} mode {mode}";
	// the CWTN plugin is put back once no hazard move is running or about to start, and you've been out of
	// hazards for this long (so a string of moves doesn't toggle it back and forth)
	int hazard_cwtn_restore_ms = 1000;
	std::string hazard_move_start_commands = "/squelch /stick off;/squelch /moveto off;/squelch /afollow off";
	std::string hazard_move_end_commands;
};
SettingsData& GetSettings();

// Load settings from the .ini file
void LoadSettings(bool showMessage = false);

// Save settings to the .ini file
void SaveSettings(bool showMessage = false);

// Parse a command to change settings
bool ParseIniCommand(const char* command);

// Read a setting string into the buffer
bool ReadIniSetting(const char* keyName, char* pBuffer, size_t length);

// HazardCWTNAction: pause the CWTN class plugin, or switch it to a mode (CWTN numbers: 0 manual, 3 vorpal)
constexpr int kCwtnActionPause = -1;
constexpr int kCwtnModeManual = 0;
constexpr int kCwtnModeVorpal = 3;
constexpr int kCwtnModeMax = 20;
// "pause", "manual", "vorpal" or a mode number
bool ParseCwtnAction(std::string_view text, int& action);
std::string CwtnActionToString(int action);

} // namespace nav

// Co-op multiplayer: client side.
//
// The client never simulates.  It keeps a scratch world with the host's mods,
// mirrors whatever the host streams to it and sends every game action to the
// host instead of executing it.

#include "activity_actor_definitions.h"
#include "animation.h"
#include "armor_layers.h"
#include "avatar.h"
#include "avatar_action.h"
#include "bionics.h"
#include "calendar.h"
#include "cata_utility.h"
#include "character.h"
#include "character_martial_arts.h"
#include "construction.h"
#include "crafting_gui.h"
#include "debug.h"
#include "dialogue_win.h"
#include "filesystem.h"
#include "game.h"
#include "game_constants.h"
#include "game_inventory.h"
#include "gun_mode.h"
#include "iexamine.h"
#include "input.h"
#include "item.h"
#include "item_handling_util.h"
#include "itype.h"
#include "math/line.h"
#include "magic/magic.h"
#include "map/field_type.h"
#include "map/map.h"
#include "map/mapbuffer.h"
#include "map/mapdata.h"
#include "map/submap.h"
#include "messages.h"
#include "game/mission.h"
#include "mod_manager.h"
#include "monster.h"
#include "mp_common.h"
#include "mp_net.h"
#include "mp_session.h"
#include "mtype.h"
#include "mutation_ui.h"
#include "npc.h"
#include "npctrade.h"
#include "options.h"
#include "output.h"
#include "overmap/omdata.h"
#include "overmap/overmap_ui.h"
#include "overmap/overmapbuffer.h"
#include "utils/path_info.h"
#include "pickup.h"
#include "pickup_token.h"
#include "player_activity.h"
#include "popup.h"
#include "ranged.h"
#include "recipe.h"
#include "sounds.h"
#include "utils/string_formatter.h"
#include "string_input_popup.h"
#include "utils/string_utils.h"
#include "trade_win.h"
#include "translations.h"
#include "trap.h"
#include "ui.h"
#include "ui_manager.h"
#include "uistate.h"
#include "vehicle/veh_interact.h"
#include "vehicle/vehicle.h"
#include "vehicle/vpart_position.h"
#include "weather/weather.h"
#include "world.h"
#include "worldfactory.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>

// Private parts of `game` the client needs (see mp_host.cpp for the host's).
struct mp_client_game_access {
    static void add_active_npc(game& g, const shared_ptr_fast<npc>& np) {
        g.active_npc.push_back(np);
        np->get_mapbuffer().add_active_npc(np);
    }
    static void set_seed(game& g, unsigned int s) { g.seed = s; }
    static void vertical_shift(game& g, int z_before, int z_after) {
        g.vertical_shift(z_before, z_after);
    }
    static void reset_light_level(game& g) { g.reset_light_level(); }
    static bool handle_action(game& g) { return g.handle_action(); }
    static bool start_game(game& g) { return g.start_game(); }
};

auto parse_custom_wait_duration(const std::string& value) -> std::optional<time_duration>;

namespace cata_mp::client {

namespace {

const std::string& scratch_world_name = client_world_name;
constexpr int connect_timeout_ms = 6000;
constexpr int handshake_timeout_ms = 15000;

struct welcome_info {
    std::string world;
    std::string host;
    unsigned int seed = 0;
    std::vector<std::string> mods;
    std::map<std::string, std::string> options;
    std::vector<std::string> players;
};

/// One step of a walk to a clicked spot, where it starts and where it goes.
struct auto_step {
    tripoint_abs_ms from;
    tripoint_abs_ms to;
};

struct state_t {
    std::string address;
    uint16_t port = default_port;
    std::string password;
    std::string my_name;
    std::string host_name;
    // Whose turn it is, and everybody in the session (the host first).
    std::string acting;
    std::vector<std::string> players;
    bool in_game = false;
    bool my_turn = false;
    bool awaiting_ack = false;
    bool waiting = false;
    int seq = 0;
    int64_t turn_wait_started = 0;
    bool got_state = false;
    bool leaving = false;
    bool reconnecting = false;
    std::string end_reason;
    std::map<std::string, shared_ptr_fast<monster>> monsters;
    std::set<int> npc_ids;
    int host_id = 0;
    // The character is busy with a long action on the host.
    bool busy = false;
    // The host's journal (shared missions), by mission uid.
    std::vector<int> missions_active;
    std::vector<int> missions_completed;
    std::vector<int> missions_failed;
    int mission_current = -1;
    // The step of a walk to a clicked spot the host is taking for us.
    std::optional<auto_step> walking;
    bool has_remote_veh = false;
};

state_t S;
// Submaps this client had to stub out because it did not have them yet.
// Stubs are created by map loading worker threads, so guard the list.
std::mutex placeholders_mutex;
std::vector<tripoint_abs_sm> placeholders;

// ---- low level helpers ------------------------------------------------------

bool scratch_world_exists() { return world_generator->has_world(scratch_world_name); }

bool parse_address(const std::string& text, std::string& host, uint16_t& port) {
    std::string t = trim(text);
    if (t.empty()) { return false; }
    port = default_port;
    // [ipv6]:port is not supported; host:port or plain host.
    const size_t colon = t.rfind(':');
    if (colon != std::string::npos && t.find(':') == colon) {
        const int p = std::atoi(t.substr(colon + 1).c_str());
        if (p <= 0 || p >= 65536) { return false; }
        port = static_cast<uint16_t>(p);
        t = t.substr(0, colon);
    }
    host = t;
    return !host.empty();
}

// Waits (pumping the UI) for one of the given message types.  Returns the raw
// message, or nullopt on timeout/close; `err` explains why.
std::optional<std::string> wait_for_message(
    const std::vector<std::string>& types, int timeout_ms, const std::string& status,
    std::string& err) {
    static_popup notice;
    notice.on_top(true);
    const int64_t deadline = net::now_ms() + timeout_ms;
    while (net::now_ms() < deadline) {
        notice.message("%s", status);
        ui_manager::redraw();
        refresh_display();
        inp_mngr.pump_events();
        net::event ev;
        while (net::poll(ev)) {
            if (ev.k == net::event::kind::closed) {
                err = ev.data;
                return std::nullopt;
            }
            if (ev.k != net::event::kind::line) { continue; }
            message m(ev.data);
            if (!m.valid()) { continue; }
            if (m.type() == "error" || m.type() == "bye") {
                JsonObject jo = m.object();
                err = jo.get_string("msg", _("The host refused the connection."));
                return std::nullopt;
            }
            if (std::find(types.begin(), types.end(), m.type()) != types.end()) { return ev.data; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    err = _("The host did not answer in time.");
    return std::nullopt;
}

bool connect_and_probe(welcome_info& info, std::string& err) {
    {
        static_popup notice;
        notice.message(_("Connecting to %s:%d…"), S.address, S.port);
        ui_manager::redraw();
        refresh_display();
        if (!net::client_connect(S.address, S.port, connect_timeout_ms, err)) { return false; }
    }
    net::client_send(
        "{\"t\":\"probe\",\"ver\":" + json_quote(protocol_version_string())
        + ",\"pw\":" + json_quote(S.password) + "}");
    const std::optional<std::string> reply = wait_for_message(
        {"welcome"}, handshake_timeout_ms,
        string_format(_("Connected to %s:%d, waiting for the host…"), S.address, S.port), err);
    if (!reply) {
        net::client_disconnect();
        return false;
    }
    message m(*reply);
    JsonObject jo = m.object();
    info.world = jo.get_string("world", "");
    info.host = jo.get_string("host", "");
    info.seed = static_cast<unsigned int>(
        std::strtoul(jo.get_string("seed", "0").c_str(), nullptr, 10));
    jo.read("mods", info.mods);
    jo.read("players", info.players);
    if (jo.has_object("options")) {
        for (const JsonMember member : jo.get_object("options")) {
            info.options[member.name()] = member.get_string();
        }
    }
    return true;
}

bool prepare_scratch_world(const welcome_info& info) {
    std::vector<mod_id> mods;
    std::string missing;
    for (const std::string& m : info.mods) {
        const mod_id id(m);
        if (!id.is_valid()) {
            missing += "\n  " + m;
            continue;
        }
        mods.push_back(id);
    }
    if (!missing.empty()) {
        popup(_("The host plays with mods you don't have:%s\n\nInstall the same mods to join."),
              missing);
        return false;
    }
    if (scratch_world_exists()) { world_generator->delete_world(scratch_world_name, true); }
    WORLDINFO* world =
        world_generator->make_new_world_named(scratch_world_name, mods, [&info](WORLDINFO& w) {
            for (const auto& [name, value] : info.options) {
                const auto it = w.WORLD_OPTIONS.find(name);
                if (it != w.WORLD_OPTIONS.end()) { it->second.setValue(value); }
            }
        });
    if (world == nullptr) {
        popup(_("Could not create the co-op client world."));
        return false;
    }
    world_generator->set_active_world(world);
    try {
        g->setup();
    } catch (const std::exception& e) {
        popup(_("Could not load the game data for the host's mods:\n%s"), e.what());
        return false;
    }
    return true;
}

void abort_join(const std::string& why) {
    net::client_disconnect();
    net::clear_events();
    set_role(role::none);
    get_avatar() = avatar();
    world_generator->set_active_world(nullptr);
    if (scratch_world_exists()) { world_generator->delete_world(scratch_world_name, true); }
    if (!why.empty()) { popup("%s", why); }
    log("join aborted: " + why);
}

void remember_address() {
    session_settings& s = settings();
    const std::string full =
        S.port == default_port ? S.address : string_format("%s:%d", S.address, S.port);
    s.last_address = full;
    auto& recent = s.recent_addresses;
    recent.erase(std::remove(recent.begin(), recent.end(), full), recent.end());
    recent.insert(recent.begin(), full);
    if (recent.size() > 8) { recent.resize(8); }
    save_settings();
}

// ---- applying host state ----------------------------------------------------

// Tilesets pick a monster's sprite variant from a per-monster seed, which is
// the monster's address.  Ours differ from the host's, so draw our copies with
// the host's address (the key the host sends them under) to look the same.
std::unordered_map<const monster*, uintptr_t> monster_seeds;

void rebuild_monster_seeds() {
    monster_seeds.clear();
    for (const auto& [key, mon] : S.monsters) {
        if (mon) {
            monster_seeds[mon.get()] = static_cast<uintptr_t>(
                std::strtoull(key.c_str(), nullptr, 10));
        }
    }
}

// Takes one of our monster copies off the map.  The game may already have
// dropped it on its own (e.g. when the map scrolled while riding a vehicle),
// so only remove what it still tracks.
void remove_monster_copy(const monster& mon) {
    for (const monster& tracked : g->all_monsters()) {
        if (&tracked == &mon) {
            g->remove_zombie(mon);
            return;
        }
    }
}

void remove_all_monsters() {
    for (auto& [key, mon] : S.monsters) {
        if (mon) { remove_monster_copy(*mon); }
    }
    S.monsters.clear();
    g->clear_zombies();
    rebuild_monster_seeds();
}

void remove_npc(int id) {
    const character_id cid(id);
    for (npc& guy : g->all_npcs()) {
        if (guy.getID() == cid) {
            g->erase_npc(cid);
            break;
        }
    }
    S.npc_ids.erase(id);
}

void remove_all_npcs() {
    std::vector<character_id> ids;
    for (npc& guy : g->all_npcs()) { ids.push_back(guy.getID()); }
    for (const character_id& id : ids) { g->erase_npc(id); }
    S.npc_ids.clear();
}

void apply_submaps(JsonIn& jsin) { get_map().mp_apply_submaps(jsin); }

// Keeps the local map centered on our character, as the rest of the game
// expects.  A long jump (joining, or being pulled along by the host) reloads
// the map in one go instead of scrolling it submap by submap.
void recenter_map() {
    avatar& u = get_avatar();
    map& here = get_map();
    const tripoint_abs_sm want =
        reality_bubble_origin_from_player(u.abs_pos(), g_reality_bubble_size);
    const point_rel_sm delta = want.xy() - here.get_abs_sub();
    if (delta == point_rel_sm::zero()) { return; }
    if (std::abs(delta.x()) > 2 || std::abs(delta.y()) > 2) {
        // A long jump (e.g. pulled along to the host) reloads the whole map,
        // which drops creatures our copies still refer to.  Take them off
        // first and have the host send everything again.
        remove_all_monsters();
        remove_all_npcs();
        g->load_map(want.xy());
        net::client_send("{\"t\":\"resync\"}");
    } else {
        g->update_map(u);
    }
}

void apply_state(message& m) {
    JsonObject jo = m.object();
    avatar& u = get_avatar();
    map& here = get_map();
    const int old_z = u.abs_pos().z();

    if (jo.has_string("acting")) {
        const std::string acting = jo.get_string("acting");
        if (acting != S.acting) {
            // The wait for the next player starts now.
            S.acting = acting;
            S.turn_wait_started = net::now_ms();
        }
    }
    if (jo.has_array("players")) { jo.read("players", S.players); }
    if (jo.has_int("turn")) {
        const time_point turn = time_point::from_turn(jo.get_int("turn"));
        // Sound markers last a turn, as the player's do.
        if (turn != calendar::turn) { sounds::reset_markers(); }
        if (turn != calendar::turn) { calendar::turn = turn; }
    }
    if (jo.has_bool("busy")) { S.busy = jo.get_bool("busy"); }
    // Weather is the host's, not rolled locally.
    if (jo.has_array("weather")) {
        JsonArray w = jo.get_array("weather");
        weather_manager& wm = get_weather();
        const weather_type_id id(w.get_string(0));
        if (id.is_valid()) { wm.weather_id = id; }
        wm.temperature = units::from_millidegree_celsius(w.get_int(1));
        wm.windspeed = units::from_kmh(w.get_int(2));
        wm.winddirection = w.get_int(3);
        // Keep the local weather generator from overriding it.
        wm.nextweather = calendar::turn + 1_days;
    }

    // Our own character first: the local map is always centered on it.
    // Where we walk to after a click on the map is ours, not the host's: keep
    // it (in absolute coordinates, the map may move) over reloading our copy.
    std::vector<tripoint_abs_ms> walk_route;
    if (jo.has_member("you")) {
        for (const tripoint_bub_ms& step : u.get_auto_move_route()) {
            walk_route.push_back(bub_to_abs(step));
        }
        try {
            u.mp_mirror_load(*jo.get_raw("you"));
            u.controlling_vehicle = jo.get_bool("driving", false);
        } catch (const std::exception& e) { log(std::string("mirror failed: ") + e.what()); }
        here.invalidate_visibility_caches();
    }
    // Missions are shared: the host's journal shows up in ours.  Reloading
    // our character empties it, so it is applied again then.
    if (jo.has_object("missions")) {
        try {
            JsonObject mj = jo.get_object("missions");
            mj.allow_omitted_members();
            mission::clear_all();
            mission::unserialize_all(*mj.get_raw("world"));
            mj.read("active", S.missions_active);
            mj.read("completed", S.missions_completed);
            mj.read("failed", S.missions_failed);
            S.mission_current = mj.get_int("current", -1);
        } catch (const std::exception& e) { log(std::string("missions failed: ") + e.what()); }
    }
    if (jo.has_object("missions") || jo.has_member("you")) {
        u.mp_mirror_missions(
            S.missions_active, S.missions_completed, S.missions_failed, S.mission_current);
    }
    recenter_map();
    if (!walk_route.empty() && !u.has_destination()) {
        std::vector<tripoint_bub_ms> route;
        for (const tripoint_abs_ms& step : walk_route) { route.push_back(abs_to_bub(step)); }
        u.set_destination(route);
    }
    const int new_z = u.abs_pos().z();
    if (new_z != old_z) { mp_client_game_access::vertical_shift(*g, old_z, new_z); }

    if (jo.has_member("sm")) {
        try {
            apply_submaps(*jo.get_raw("sm"));
        } catch (const std::exception& e) { log(std::string("submap apply failed: ") + e.what()); }
    }

    // ---- remote-controlled vehicle / drone (after submaps are loaded)
    if (jo.has_array("remote_veh")) {
        JsonArray rv = jo.get_array("remote_veh");
        const tripoint_bub_ms rbub =
            abs_to_bub(tripoint_abs_ms(rv.get_int(0), rv.get_int(1), rv.get_int(2)));
        vehicle* rveh = here.inbounds(rbub) ? veh_pointer_or_null(here.veh_at(rbub)) : nullptr;
        g->setremoteveh(rveh);
        if (rveh != nullptr) {
            u.view_offset = rbub - u.bub_pos();
            S.has_remote_veh = true;
        } else if (S.has_remote_veh) {
            u.view_offset = tripoint_rel_ms::zero();
            S.has_remote_veh = false;
        }
    } else if (jo.has_member("remote_veh") && S.has_remote_veh) {
        g->setremoteveh(nullptr);
        u.view_offset = tripoint_rel_ms::zero();
        S.has_remote_veh = false;
    }

    if (jo.has_array("omt")) {
        overmapbuffer& omb = get_overmapbuffer(u.get_dimension());
        for (JsonArray e : jo.get_array("omt")) {
            const tripoint_abs_omt p(e.get_int(0), e.get_int(1), e.get_int(2));
            const oter_str_id id(e.get_string(3));
            if (id.is_valid()) { omb.ter_set(p, id.id()); }
        }
    }

    // ---- vehicles' fuel use, for the "time until empty" displays
    if (jo.has_array("fuel")) {
        std::set<vehicle*> reset;
        for (JsonArray e : jo.get_array("fuel")) {
            const tripoint_bub_ms pos = abs_to_bub(
                tripoint_abs_ms(e.get_int(0), e.get_int(1), e.get_int(2)));
            if (!here.inbounds(pos)) { continue; }
            const optional_vpart_position vp = here.veh_at(pos);
            if (!vp) { continue; }
            vehicle& veh = vp->vehicle();
            if (reset.insert(&veh).second) { veh.fuel_used_last_turn.clear(); }
            veh.fuel_used_last_turn[itype_id(e.get_string(3))] = static_cast<float>(e.get_float(4));
        }
    }

    // ---- sounds our character heard
    if (jo.has_array("smark")) {
        for (JsonArray e : jo.get_array("smark")) {
            const tripoint_bub_ms p = abs_to_bub(
                tripoint_abs_ms(e.get_int(0), e.get_int(1), e.get_int(2)));
            if (here.inbounds(p)) { sounds::add_marker(p); }
        }
    }

    // ---- monsters
    // Updated monsters arrive as new copies.  An aim spanning turns tracks
    // its target through last_target, so it moves on to the new copy of the
    // same monster (a killed one is gone: the target is lost, as in single
    // player).
    std::string aimed_key;
    if (const shared_ptr_fast<Creature> aimed = u.last_target.lock()) {
        for (const auto& [key, mon] : S.monsters) {
            if (mon.get() == aimed.get()) {
                aimed_key = key;
                break;
            }
        }
    }
    if (jo.has_bool("mon_reset") && jo.get_bool("mon_reset")) { remove_all_monsters(); }
    if (jo.has_array("mon_del")) {
        std::vector<std::string> dels;
        jo.read("mon_del", dels);
        for (const std::string& key : dels) {
            const auto it = S.monsters.find(key);
            if (it != S.monsters.end()) {
                if (it->second) { remove_monster_copy(*it->second); }
                S.monsters.erase(it);
            }
        }
    }
    if (jo.has_array("mon_keys") && jo.has_member("mon")) {
        std::vector<std::string> keys;
        jo.read("mon_keys", keys);
        std::vector<std::pair<std::string, shared_ptr_fast<monster>>> incoming;
        JsonIn& ji = *jo.get_raw("mon");
        ji.start_array();
        while (!ji.end_array()) {
            shared_ptr_fast<monster> mon = make_shared_fast<monster>();
            mon->deserialize(ji);
            if (incoming.size() < keys.size()) {
                incoming.emplace_back(keys[incoming.size()], mon);
            }
        }
        // Take every updated monster off the map before placing any of them:
        // within one update monsters swap places or follow each other, and
        // placing them one by one would land some on a not yet moved one.
        for (const auto& [key, mon] : incoming) {
            const auto old = S.monsters.find(key);
            if (old != S.monsters.end()) {
                if (old->second) { remove_monster_copy(*old->second); }
                S.monsters.erase(old);
            }
        }
        for (const auto& [key, mon] : incoming) {
            const tripoint_bub_ms pos = abs_to_bub(mon->abs_pos());
            if (!here.inbounds(pos)) { continue; }
            // The host is the authority on who stands where: whatever still
            // occupies the tile here is stale.
            if (monster* const stale = g->critter_at<monster>(pos, true)) {
                for (auto it = S.monsters.begin(); it != S.monsters.end(); ++it) {
                    if (it->second.get() == stale) {
                        S.monsters.erase(it);
                        break;
                    }
                }
                remove_monster_copy(*stale);
            }
            if (g->place_critter_around(mon, pos, 0, true) != nullptr) { S.monsters[key] = mon; }
        }
    }
    if (!aimed_key.empty()) {
        const auto aimed = S.monsters.find(aimed_key);
        if (aimed != S.monsters.end() && aimed->second) {
            u.last_target = aimed->second;
        } else {
            u.last_target.reset();
        }
    }
    rebuild_monster_seeds();

    if (u.has_effect(efftype_id("riding"))) {
        if (!u.mounted_creature) {
            if (monster* const mon = g->critter_at<monster>(u.bub_pos())) {
                u.mounted_creature = g->shared_from(*mon);
                mon->mounted_player = &u;
            }
        }
    } else if (u.mounted_creature) {
        u.mounted_creature->mounted_player = nullptr;
        u.mounted_creature = nullptr;
    }

    // ---- other characters
    if (jo.has_int("host_id")) { S.host_id = jo.get_int("host_id"); }
    if (jo.has_bool("npc_reset") && jo.get_bool("npc_reset")) { remove_all_npcs(); }
    if (jo.has_array("npc_del")) {
        std::vector<int> dels;
        jo.read("npc_del", dels);
        for (const int id : dels) { remove_npc(id); }
    }
    if (jo.has_array("npc_keys") && jo.has_member("npc")) {
        std::vector<int> keys;
        jo.read("npc_keys", keys);
        // Take the old copies away before reading the new ones: two live
        // characters with the same id confuse the game's references (and
        // two that traded places would land on each other).
        for (const int key : keys) { remove_npc(key); }
        std::vector<std::pair<int, shared_ptr_fast<npc>>> incoming;
        JsonIn& ji = *jo.get_raw("npc");
        ji.start_array();
        while (!ji.end_array()) {
            shared_ptr_fast<npc> guy = make_shared_fast<npc>();
            guy->deserialize(ji);
            if (incoming.size() < keys.size()) {
                incoming.emplace_back(keys[incoming.size()], guy);
            }
        }
        for (const auto& [key, guy] : incoming) {
            guy->setID(character_id(key), true);
            guy->set_dimension(u.get_dimension());
            if (key == S.host_id) { guy->set_attitude(NPCATT_FOLLOW); }
            const tripoint_bub_ms pos = abs_to_bub(guy->abs_pos());
            if (!here.inbounds(pos)) { continue; }
            if (const npc* stale = g->critter_at<npc>(pos, true)) {
                remove_npc(stale->getID().get_value());
            }
            mp_client_game_access::add_active_npc(*g, guy);
            S.npc_ids.insert(key);
        }
    }

    // ---- messages
    if (jo.has_array("msg")) {
        for (JsonArray e : jo.get_array("msg")) {
            const int type = e.get_int(0);
            const std::string text = e.get_string(1);
            add_msg(game_message_params(static_cast<game_message_type>(type)), text);
        }
    }

    // The client has no turn loop, which is what normally rebuilds the light
    // and vision caches.
    mp_client_game_access::reset_light_level(*g);
    here.invalidate_visibility_caches();
    here.build_map_cache(u.abs_pos().z());
    // Items of our character or on the map may have been replaced.
    u.invalidate_crafting_inventory();
    // The compass and safe mode are updated in the player's turn, which the
    // client does not run.
    g->mon_info_update();
    S.got_state = true;
    g->invalidate_main_ui_adaptor();
}

// ---- sending actions --------------------------------------------------------

void send_action(const std::string& name, const std::string& extra = std::string()) {
    ++S.seq;
    send(string_format("{\"t\":\"act\",\"seq\":%d,\"a\":%s%s}", S.seq, json_quote(name), extra));
    S.my_turn = false;
    S.awaiting_ack = true;
}

std::string pos_fields(const tripoint_bub_ms& p) {
    const tripoint_abs_ms abs = bub_to_abs(p);
    return string_format(",\"x\":%d,\"y\":%d,\"z\":%d", abs.x(), abs.y(), abs.z());
}

std::string item_fields(item* it) {
    avatar& u = get_avatar();
    return string_format(
        ",\"idx\":%d,\"type\":%s,\"ord\":%d,\"name\":%s", item_index_of(u, it),
        json_quote(it->typeId().str()), item_type_ordinal(u, it), json_quote(item_match_name(*it)));
}

// Like the single player's wait menu.  `until` is "weather" or "stamina"
// for waits that end on a condition the host checks.
bool choose_wait_duration(int& turns, std::string& until) {
    avatar& u = get_avatar();
    until.clear();
    std::map<int, time_duration> durations;
    uilist menu;
    const auto add = [&](int ret, int key, const std::string& caption, const time_duration& d) {
        const std::string dur = to_string(d);
        menu.addentry(
            ret, true, key, caption.empty() ? dur : string_format("%s (%s)", caption, dur));
        durations.emplace(ret, d);
    };
    if (u.get_stamina() < u.get_stamina_max()) {
        menu.addentry(12, true, 'w', _("Wait until you catch your breath"));
    }
    add(1, '1', "", 5_minutes);
    add(2, '2', "", 30_minutes);
    add(3, '3', "", 1_hours);
    add(4, '4', "", 2_hours);
    add(5, '5', "", 3_hours);
    add(6, '6', "", 6_hours);
    menu.addentry(13, true, 'c', _("Custom input"));
    const bool has_watch = u.has_watch();
    if (u.abs_pos().z() >= 0 || has_watch) {
        const time_point last_midnight = calendar::turn - time_past_midnight(calendar::turn);
        const auto before = [](const time_point& p) {
            return (p > calendar::turn ? p : p + 1_days) - calendar::turn;
        };
        add(7, 'd', _("Wait till daylight"), before(daylight_time(calendar::turn)));
        add(8, 'n', _("Wait till noon"), before(last_midnight + 12_hours));
        add(9, 'k', _("Wait till night"), before(night_time(calendar::turn)));
        add(10, 'm', _("Wait till midnight"), before(last_midnight));
        menu.addentry(11, true, 'W', _("Wait till weather changes"));
    }
    menu.text =
        has_watch ? string_format(_("It's %s now. "), to_string_time_of_day(calendar::turn)) : "";
    menu.text += _("Wait for how long?  (Press the pause key again to stop waiting early.)");
    menu.query();
    // Waits for a condition still end after a day at most.
    if (menu.ret == 11 || menu.ret == 12) {
        until = menu.ret == 11 ? "weather" : "stamina";
        turns = to_turns<int>(1_days);
        return true;
    }
    if (menu.ret == 13) {
        const std::string input =
            string_input_popup()
                .title(_("How long?  (e.g. 10s, 15m, 1h)"))
                .identifier("wait_duration")
                .query_string();
        if (input.empty()) { return false; }
        const std::optional<time_duration> parsed = parse_custom_wait_duration(input);
        if (!parsed || *parsed <= 0_turns) {
            add_msg(m_bad, _("Invalid duration. Use s, m, h, or d suffixes."));
            return false;
        }
        turns = to_turns<int>(*parsed);
        return true;
    }
    const auto it = durations.find(menu.ret);
    if (it == durations.end()) { return false; }
    turns = std::max(1, to_turns<int>(it->second));
    return true;
}

// Opens the pickup menu for a tile and returns the chosen items in the
// host's [[index, count, type, ordinal], ...] form ("" if nothing chosen).
// Filled by client_capture_pickup() while choose_pickup runs the pickup UI.
bool capturing_pickup = false;
std::optional<std::vector<pickup::pick_drop_selection>> pickup_capture;

std::string choose_pickup(const tripoint_bub_ms& pos) {
    avatar& u = get_avatar();
    map& here = get_map();
    if (here.i_at(pos).empty()) {
        add_msg(m_info, _("There is nothing to pick up there."));
        return std::string();
    }
    // The usual side panel of single player; when it is done, the game
    // would start picking up, which hands the choice to us instead.
    pickup_capture.reset();
    capturing_pickup = true;
    pickup::pick_up(pos, 0);
    capturing_pickup = false;
    if (!pickup_capture || pickup_capture->empty()) {
        pickup_capture.reset();
        return std::string();
    }
    const std::vector<pickup::pick_drop_selection> picked = std::move(*pickup_capture);
    pickup_capture.reset();
    (void)u;
    std::vector<item*> ground;
    for (item* it : here.i_at(pos)) { ground.push_back(it); }
    // A vehicle's cargo space there is offered too.
    std::vector<item*> cargo;
    if (const optional_vpart_position vp = here.veh_at(pos)) {
        const int part = vp->vehicle().part_with_feature(vp->part_index(), "CARGO", false);
        if (part >= 0) {
            for (item* it : vp->vehicle().get_items(part)) { cargo.push_back(it); }
        }
    }
    std::string list;
    for (const pickup::pick_drop_selection& sel : picked) {
        const item* target = sel.target.get();
        bool in_cargo = false;
        auto found = std::find(ground.begin(), ground.end(), target);
        std::vector<item*>* pile = &ground;
        if (found == ground.end()) {
            found = std::find(cargo.begin(), cargo.end(), target);
            if (found == cargo.end()) { continue; }
            in_cargo = true;
            pile = &cargo;
        }
        const int index = static_cast<int>(found - pile->begin());
        const int ordinal = static_cast<
            int>(std::count_if(pile->begin(), found, [target](const item* g) {
            return g->typeId() == target->typeId();
        }));
        list += list.empty() ? "" : ",";
        list += string_format(
            "[%d,%d,%s,%d%s]", index, sel.quantity.value_or(0), json_quote(target->typeId().str()),
            ordinal, in_cargo ? ",1" : "");
    }
    if (list.empty()) { add_msg(m_info, _("Those items can't be picked up in co-op yet.")); }
    return list;
}

void request_pickup(const tripoint_bub_ms& pos) {
    const std::string list = choose_pickup(pos);
    if (!list.empty()) { send_action("pickup", pos_fields(pos) + ",\"items\":[" + list + "]"); }
}

void request_drop(const std::optional<tripoint_bub_ms>& where = std::nullopt) {
    avatar& u = get_avatar();
    const drop_locations locs = game_menus::inv::multidrop(u);
    if (locs.empty()) { return; }
    std::string list;
    for (const drop_location& loc : locs) {
        item* it = loc.loc.get();
        if (it == nullptr) { continue; }
        list += list.empty() ? "" : ",";
        list += string_format(
            "[%d,%d,%s,%d,%s]", item_index_of(u, it), loc.count, json_quote(it->typeId().str()),
            item_type_ordinal(u, it), json_quote(item_match_name(*it)));
    }
    if (!list.empty()) {
        send_action("drop",
                    (where ? pos_fields(*where) : std::string()) + ",\"items\":[" + list + "]");
    }
}

// The recipe is picked from what our copy of the character can make; the
// host checks it again and does the crafting.
void request_craft(const bool is_long, const bool again) {
    avatar& u = get_avatar();
    static recipe_id last_recipe;
    static int last_batch = 1;
    recipe_id id = last_recipe;
    int batch = last_batch;
    if (!again || last_recipe.is_empty()) {
        const recipe* picked = select_crafting_recipe(batch, u);
        if (picked == nullptr) { return; }
        id = picked->ident();
        last_recipe = id;
        last_batch = batch;
    }
    send_action(
        "craft",
        string_format(",\"recipe\":%s,\"batch\":%d,\"long\":%s", json_quote(id.str()),
                      std::max(1, batch), is_long ? "true" : "false"));
}

// An aim in progress across turns, and how steady it already is.
std::unique_ptr<aim_activity_actor> pending_aim;
double pending_recoil = MAX_RECOIL;

// Aiming and firing the wielded gun.  The usual targeting UI runs here on
// our copy of the character, with time to spare so a whole aim fits in one
// go; the host then fires with the aim we reached and takes the time spent.
void request_fire() {
    avatar& u = get_avatar();
    // Unarmed at a vehicle turret: aim it here, the host fires it.
    if (!u.is_armed()) {
        if (const optional_vpart_position vp = get_map().veh_at(u.bub_pos())) {
            turret_data turret = vp->vehicle().turret_query(u.abs_pos());
            if (turret) {
                const target_handler::trajectory traj =
                    target_handler::mode_turret_manual(u, turret);
                if (!traj.empty()) { send_action("turret_fire", pos_fields(traj.back())); }
                return;
            }
        }
    }
    // A reach weapon (spear, whip...) attacks at a distance instead.
    if (u.is_armed()
        && !(u.primary_weapon().is_gun() && !u.primary_weapon().gun_current_mode().melee())
        && u.primary_weapon().reach_range(u) > 1) {
        const target_handler::trajectory traj = target_handler::mode_reach(u, u.primary_weapon());
        if (!traj.empty()) { send_action("reach", pos_fields(traj.back())); }
        return;
    }
    if (!u.is_armed() || !u.primary_weapon().is_gun()) {
        add_msg(m_info, _("You are not wielding a gun."));
        return;
    }
    if (u.primary_weapon().is_gunmod()) {
        add_msg(m_info, _("The %s must be attached to a gun, it can not be fired separately."),
                u.primary_weapon().tname());
        return;
    }
    // The checks the single-player path runs before opening the targeting UI.
    // Without them the UI blocks firing with a generic 'out of ammo' status
    // and the real reason (e.g. a mounted gun needs bracing) stays hidden.
    if (!avatar_action::can_fire_weapon(u, get_map(), u.primary_weapon())) { return; }
    // Aiming takes the character's turns, like in single player: we give the
    // targeting UI enough move budget (matching the host's 1000 move clamp)
    // so any aim level fits in one go without artificial turn delays. The host
    // then fires with the aim reached and deducts the moves spent.
    constexpr int turn_moves = 1000;
    if (!pending_aim) {
        pending_aim = aim_activity_actor::use_wielded();
    } else {
        u.recoil = pending_recoil;
    }
    aim_activity_actor& aim = *pending_aim;
    u.set_moves(turn_moves);
    const target_handler::trajectory trajectory = target_handler::mode_fire(u, aim);
    const int spent = turn_moves - std::max(0, u.get_moves());
    if (aim.aborted) {
        pending_aim.reset();
        if (aim.reload_requested) { send_action("reload"); }
        return;
    }
    if (trajectory.empty()) {
        // Out of moves while aiming: keep the aim and go on next turn.
        pending_recoil = u.recoil;
        send_action("aim", string_format(",\"recoil\":%.3f", u.recoil));
        return;
    }
    pending_aim.reset();
    const tripoint_bub_ms target = trajectory.back();
    if (target == u.bub_pos()) { return; }
    send_action(
        "fire",
        pos_fields(target)
            + string_format(",\"recoil\":%.3f,\"aim_moves\":%d,\"mode\":%s", u.recoil, spent,
                            json_quote(u.primary_weapon().gun_get_mode_id().str())));
}

// Addresses an item lying next to us for the host: tile, index in its pile
// and which one of its type it is.  nullopt if it is not within reach.
std::optional<std::string> ground_item_fields(const item* it) {
    if (it == nullptr) { return std::nullopt; }
    const item* top = it;
    while (top->parent_item() != nullptr) { top = top->parent_item(); }
    avatar& u = get_avatar();
    map& here = get_map();
    for (const tripoint_bub_ms& p : here.points_in_radius(u.bub_pos(), 1)) {
        std::vector<item*> ground;
        for (item* g : here.i_at(p)) { ground.push_back(g); }
        auto found = std::find(ground.begin(), ground.end(), top);
        if (found == ground.end()) {
            if (const optional_vpart_position vp = here.veh_at(p)) {
                const int part = vp->vehicle().part_with_feature(vp->part_index(), "CARGO", false);
                if (part >= 0) {
                    ground.clear();
                    for (item* c : vp->vehicle().get_items(part)) { ground.push_back(c); }
                    found = std::find(ground.begin(), ground.end(), top);
                }
            }
        }
        if (found == ground.end()) { continue; }
        const int ordinal = static_cast<
            int>(std::count_if(ground.begin(), found, [top](const item* g) {
            return g->typeId() == top->typeId();
        }));
        return pos_fields(p)
             + string_format(
                   ",\"gidx\":%d,\"type\":%s,\"ord\":%d", static_cast<int>(found - ground.begin()),
                   json_quote(top->typeId().str()), ordinal);
    }
    return std::nullopt;
}

// Fields addressing an item for the host, carried or next to us.
std::optional<std::string> any_item_fields(item* it) {
    if (item_index_of(get_avatar(), it) >= 0) { return item_fields(it); }
    return ground_item_fields(it);
}

// Throwing: pick the item and aim with the usual targeting UI here; the host
// throws it.  The target goes as tx/ty/tz (x/y/z address the item).
void request_throw() {
    avatar& u = get_avatar();
    item* it =
        game_menus::inv::titled_menu(u, _("Throw item"), _("You don't have any items to throw."));
    if (it == nullptr) { return; }
    if (item_index_of(u, it) < 0) {
        add_msg(m_info, _("You don't have that item."));
        return;
    }
    const int range = u.throw_range(*it);
    if (range == 0) {
        add_msg(m_info, _("That is too heavy to throw."));
        return;
    }
    const target_handler::trajectory traj = target_handler::mode_throw(u, *it, false);
    if (traj.empty()) { return; }
    const tripoint_abs_ms abs = bub_to_abs(traj.back());
    send_action(
        "throw",
        item_fields(it)
            + string_format(",\"tx\":%d,\"ty\":%d,\"tz\":%d", abs.x(), abs.y(), abs.z()));
}

// The wield menu also offers items lying next to the character.
void request_ground_wield(const item* it) {
    avatar& u = get_avatar();
    map& here = get_map();
    for (const tripoint_bub_ms& p : here.points_in_radius(u.bub_pos(), 1)) {
        std::vector<item*> ground;
        for (item* g : here.i_at(p)) { ground.push_back(g); }
        const auto found = std::find(ground.begin(), ground.end(), it);
        if (found == ground.end()) { continue; }
        const int ordinal = static_cast<
            int>(std::count_if(ground.begin(), found, [it](const item* g) {
            return g->typeId() == it->typeId();
        }));
        send_action(
            "wield",
            pos_fields(p)
                + string_format(
                    ",\"gidx\":%d,\"type\":%s,\"ord\":%d", static_cast<int>(found - ground.begin()),
                    json_quote(it->typeId().str()), ordinal));
        return;
    }
    add_msg(m_info, _("You can't reach that."));
}

void request_item_action(const std::string& name, item* it) {
    if (it == nullptr) { return; }
    const std::optional<std::string> where = any_item_fields(it);
    if (!where) {
        add_msg(m_info, _("You can't reach that."));
        return;
    }
    send_action(name, *where);
}

void request_use(item* it);

// Inventory: look at an item and pick what to do with it.  The host does it.
void view_inventory() {
    avatar& u = get_avatar();
    item* it = game_menus::inv::titled_menu(u, _("Inventory"));
    if (it == nullptr) { return; }
    enum {
        act_info,
        act_wield,
        act_wear,
        act_takeoff,
        act_eat,
        act_drop,
        act_use,
        act_read,
        act_disassemble
    };
    uilist menu;
    menu.text = it->display_name();
    menu.addentry(act_info, true, 'i', _("Examine"));
    menu.addentry(act_wield, !u.is_worn(*it), 'w', u.is_wielding(*it) ? _("Put away") : _("Wield"));
    if (u.is_worn(*it)) {
        menu.addentry(act_takeoff, true, 'T', _("Take off"));
    } else if (it->is_armor()) {
        menu.addentry(act_wear, true, 'W', _("Wear"));
    }
    if (it->is_comestible()) { menu.addentry(act_eat, true, 'E', _("Eat / drink / use")); }
    if (it->type->has_use()) { menu.addentry(act_use, true, 'a', _("Use")); }
    if (it->is_book()) { menu.addentry(act_read, true, 'R', _("Read")); }
    menu.addentry(act_disassemble, true, 'D', _("Disassemble"));
    menu.addentry(act_drop, true, 'd', _("Drop"));
    menu.query();
    if (menu.ret == act_info) {
        popup("%s\n\n%s", it->display_name(), it->info_string());
        return;
    }
    if (menu.ret < 0) { return; }
    if (!S.my_turn || S.awaiting_ack) {
        // The waiting notice at the top already says whose turn it is.
        return;
    }
    switch (menu.ret) {
        case act_wield:
            if (u.is_wielding(*it)) {
                send_action("unwield");
            } else {
                request_item_action("wield", it);
            }
            break;
        case act_wear:
            request_item_action("wear", it);
            break;
        case act_takeoff:
            request_item_action("takeoff", it);
            break;
        case act_eat:
            request_item_action("eat", it);
            break;
        case act_use:
            request_use(it);
            break;
        case act_read:
            send_action("read", item_fields(it));
            break;
        case act_disassemble:
            send_action("disassemble", item_fields(it));
            break;
        case act_drop:
            send_action(
                "drop",
                string_format(
                    ",\"items\":[[%d,0,%s,%d,%s]]", item_index_of(u, it),
                    json_quote(it->typeId().str()), item_type_ordinal(u, it),
                    json_quote(item_match_name(*it))));
            break;
        default:
            break;
    }
}

// "Use" (a): pick the item, and the use method when it has several (like
// avatar::invoke_item does); the host performs it.
void request_use(item* it) {
    avatar& u = get_avatar();
    if (it == nullptr) {
        it = game_menus::inv::use(u);
        if (it == nullptr) { return; }
    }
    const std::optional<std::string> where = any_item_fields(it);
    if (!where) {
        add_msg(m_info, _("You can't reach that."));
        return;
    }
    std::string method;
    const auto& methods = it->type->use_methods;
    if (it->type->has_use() && methods.size() > 1) {
        uilist umenu;
        umenu.text = string_format(_("What to do with your %s?"), it->tname());
        umenu.hilight_disabled = true;
        for (const auto& e : methods) {
            const auto res = e.second.can_call(u, *it, false, u.bub_pos());
            umenu.addentry_desc(
                MENU_AUTOASSIGN, res.success(), MENU_AUTOASSIGN, e.second.get_name(), res.str());
        }
        umenu.query();
        if (umenu.ret < 0 || umenu.ret >= static_cast<int>(methods.size())) { return; }
        method = std::next(methods.begin(), umenu.ret)->first;
    }
    send_action("use", *where + ",\"method\":" + json_quote(method));
}

// Unload ('U'): containers, holsters and bandoliers, like the single-player
// picker.  Liquids are poured at the spot the player picks here; the host
// moves the remaining contents to the character.
void request_unload() {
    avatar& u = get_avatar();
    item* it = g->inv_map_splice(
        [](const item& candidate) {
            return (candidate.is_container() || candidate.is_bandolier()
                    || candidate.type->can_use("holster"))
                   && !candidate.is_container_empty();
        },
        _("Unload item"), 1, _("You have nothing to unload."));
    if (it == nullptr) {
        add_msg(_("Never mind."));
        return;
    }
    const std::optional<std::string> where = client::any_item_fields(it);
    if (!where) {
        add_msg(m_info, _("You can't reach that."));
        return;
    }
    std::string extra = *where;
    if (it->has_item_with([](const item& contained) { return contained.made_of(LIQUID); })) {
        const std::optional<tripoint_bub_ms> dest =
            choose_adjacent(string_format(_("Pour %s where?"), it->tname()));
        if (!dest) {
            add_msg(_("Never mind."));
            return;
        }
        extra += pos_fields(*dest);
    }
    client::send_action("unload", extra);
}

// Butcher (B): corpses on our tile; the host runs the butchering activity,
// which checks tools, light and so on itself.
void request_butcher() {
    avatar& u = get_avatar();
    map& here = get_map();
    std::vector<item*> ground;
    std::vector<int> corpses;
    for (item* it : here.i_at(u.bub_pos())) {
        if (it->is_corpse()) { corpses.push_back(static_cast<int>(ground.size())); }
        ground.push_back(it);
    }
    if (corpses.empty()) {
        add_msg(m_info, _("There are no corpses here to butcher."));
        return;
    }
    std::vector<int> chosen;
    if (corpses.size() == 1) {
        chosen = corpses;
    } else {
        uilist cmenu;
        cmenu.text = _("Butcher what?");
        for (size_t i = 0; i < corpses.size(); ++i) {
            cmenu.addentry(
                static_cast<int>(i), true, MENU_AUTOASSIGN, ground[corpses[i]]->display_name());
        }
        cmenu.addentry(static_cast<int>(corpses.size()), true, 'a', _("All corpses"));
        cmenu.query();
        if (cmenu.ret < 0) { return; }
        if (cmenu.ret == static_cast<int>(corpses.size())) {
            chosen = corpses;
        } else {
            chosen.push_back(corpses[cmenu.ret]);
        }
    }
    const std::vector<std::pair<std::string, std::string>> kinds = {
        {"ACT_BUTCHER", _("Quick butchery")},
        {"ACT_BUTCHER_FULL", _("Full butchery")},
        {"ACT_FIELD_DRESS", _("Field dress corpse")},
        {"ACT_SKIN", _("Skin corpse")},
        {"ACT_BLEED", _("Bleed corpse")},
        {"ACT_QUARTER", _("Quarter corpse")},
        {"ACT_DISMEMBER", _("Dismember corpse")},
        {"ACT_DISSECT", _("Dissect corpse")},
    };
    uilist kmenu;
    kmenu.text = _("Choose type of butchery:");
    for (size_t i = 0; i < kinds.size(); ++i) {
        kmenu.addentry(static_cast<int>(i), true, MENU_AUTOASSIGN, kinds[i].second);
    }
    kmenu.query();
    if (kmenu.ret < 0 || kmenu.ret >= static_cast<int>(kinds.size())) { return; }
    std::string list;
    for (const int idx : chosen) {
        const item* c = ground[idx];
        const int ordinal = static_cast<
            int>(std::count_if(ground.begin(), ground.begin() + idx, [c](const item* g) {
            return g->typeId() == c->typeId();
        }));
        list += list.empty() ? "" : ",";
        list += string_format("[%d,0,%s,%d]", idx, json_quote(c->typeId().str()), ordinal);
    }
    send_action("butcher",
                ",\"kind\":" + json_quote(kinds[kmenu.ret].first) + ",\"items\":[" + list + "]");
}

// Tab: the host attacks the most dangerous hostile in reach, or waits a turn.
void request_autoattack() { send_action("autoattack"); }

// The style the character has picked; nothing else tells it.
std::string selected_style(const Character& who) {
    const std::string json = write_json([&who](JsonOut& jsout) {
        who.martial_arts_data->serialize(jsout);
    });
    std::istringstream is(json);
    JsonIn jsin(is);
    JsonObject jo = jsin.get_object();
    jo.allow_omitted_members();
    return jo.get_string("style_selected", "");
}

// Casting (C): the spell, and its target when it needs one, are picked here
// on our copy of the character; the host checks and casts.
void request_cast(const bool last) {
    avatar& u = get_avatar();
    spell* sp = nullptr;
    if (last) {
        const std::optional<spell_id> id = u.magic->last_cast_spell();
        if (!id || !u.magic->knows_spell(*id)) {
            add_msg(m_info, _("You haven't cast any spells yet."));
            return;
        }
        sp = &u.magic->get_spell(*id);
    } else {
        if (!u.magic->knows_spell()) {
            add_msg(m_info, _("You don't know any spells to cast."));
            return;
        }
        const int index = u.magic->select_spell(u);
        const std::vector<spell*> spells = u.magic->get_spells();
        if (index < 0 || index >= static_cast<int>(spells.size())) { return; }
        sp = spells[index];
    }
    std::string extra =
        ",\"id\":" + json_quote(sp->id().str())
        + string_format(",\"ignore\":%s", u.magic->casting_ignore ? "true" : "false");
    if (sp->range() > 0 && !sp->is_valid_target(target_none) && !sp->has_flag(RANDOM_TARGET)) {
        const target_handler::trajectory trajectory =
            target_handler::mode_spell(u, *sp, false, false);
        if (trajectory.empty()) { return; }
        extra += pos_fields(trajectory.back());
    }
    send_action("cast", extra);
}

// Bionics (p): turning one on or off.  The game's own screen would toggle
// them on our copy; the host does it instead.
void request_bionic() {
    avatar& u = get_avatar();
    bionic_collection& bios = *u.my_bionics;
    uilist menu;
    menu.text = string_format(
        _("Activate which bionic?  Bionic power: %d / %d kJ"),
        units::to_kilojoule(u.get_power_level()), units::to_kilojoule(u.get_max_power_level()));
    menu.desc_enabled = true;
    std::vector<int> indices;
    for (int i = 0; i < static_cast<int>(bios.size()); ++i) {
        const bionic& bio = bios[i];
        if (!bio.info().activated) { continue; }
        const std::string label = string_format(
            "%s (%s)", bio.info().name.translated(), bio.powered ? _("on") : _("off"));
        menu.addentry_desc(
            static_cast<int>(indices.size()), true, bio.invlet, label,
            bio.info().description.translated());
        indices.push_back(i);
    }
    if (indices.empty()) {
        add_msg(m_info, _("You don't have any bionics you could activate."));
        return;
    }
    menu.query();
    if (menu.ret < 0 || menu.ret >= static_cast<int>(indices.size())) { return; }
    bionic& bio = bios[indices[menu.ret]];
    std::string extra =
        string_format(",\"idx\":%d,\"id\":%s", indices[menu.ret], json_quote(bio.id.str()));
    if (bio.id == bionic_id("bio_cqb") && !bio.powered) {
        // Turning it on asks for one of its styles at once.
        bio.powered = true;
        const bool picked = u.martial_arts_data->pick_style(u);
        bio.powered = false;
        if (!picked) { return; }
        extra += ",\"style\":" + json_quote(selected_style(u));
    }
    send_action("bionic", extra);
}

// Mutations (+): the game's own screen picks one, the host (de)activates it.
void request_mutation() {
    avatar& u = get_avatar();
    const detail::mutations_ui_result res = detail::show_mutations_ui_internal(u);
    if (res.cmd == detail::mutations_ui_cmd::exit) { return; }
    send_action(
        "mutation",
        ",\"id\":" + json_quote(res.mut.str())
            + string_format(
                ",\"on\":%s", res.cmd == detail::mutations_ui_cmd::activate ? "true" : "false"));
}

// Martial arts style (_): the game's own menu on our copy; what it picked
// goes to the host.
void request_style() {
    avatar& u = get_avatar();
    character_martial_arts& ma = *u.martial_arts_data;
    const std::string before = selected_style(u);
    const bool hands_free_before = ma.keep_hands_free;
    if (!ma.pick_style(u)) { return; }
    std::string extra = string_format(",\"hands_free\":%s", ma.keep_hands_free ? "true" : "false");
    const std::string after = selected_style(u);
    if (after != before) {
        extra += ",\"style\":" + json_quote(after);
    } else if (ma.keep_hands_free == hands_free_before) {
        return;
    }
    send_action("style", extra);
}

// Armor layers: the game's own screen on our copy of the character; the new
// order (with sides and hidden clothes) goes to the host.
void request_armor_layers() {
    avatar& u = get_avatar();
    std::vector<const item*> before;
    for (const item* it : u.worn) { before.push_back(it); }
    show_armor_layers_ui(u);
    // Sides and hidden clothes count too, so the order is sent as it is.
    std::string order;
    int position = 0;
    for (const item* it : u.worn) {
        const auto found = std::ranges::find(before, it);
        if (found == before.end()) {
            // Our copy changed under us; better send nothing.
            return;
        }
        const int index = static_cast<int>(found - before.begin());
        order += order.empty() ? "" : ",";
        order += string_format(
            "[%d,%s,%d,%s]", index, json_quote(it->typeId().str()),
            static_cast<int>(it->get_side()), it->has_flag(flag_id("HIDDEN")) ? "true" : "false");
        ++position;
    }
    if (before.size() != static_cast<size_t>(position)) { return; }
    send_action("armor_layers", ",\"order\":[" + order + "]");
}

bool try_reconnect() {
    for (int attempt = 1; attempt <= 3; ++attempt) {
        welcome_info info;
        std::string err;
        log(string_format("reconnect attempt %d", attempt));
        if (connect_and_probe(info, err)) {
            net::client_send(
                "{\"t\":\"join\",\"name\":" + json_quote(S.my_name)
                + ",\"ver\":" + json_quote(protocol_version_string())
                + ",\"pw\":" + json_quote(S.password) + ",\"char\":null}");
            if (wait_for_message(
                    {"joined"}, handshake_timeout_ms, _("Rejoining the session…"), err)) {
                S.my_turn = false;
                S.awaiting_ack = false;
                S.waiting = false;
                return true;
            }
        }
        log("reconnect failed: " + err);
        static_popup notice;
        notice.message(_("Connection lost.  Retrying in a moment… (%d/3)"), attempt);
        ui_manager::redraw();
        refresh_display();
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    }
    return false;
}

} // namespace

auto is_local_ui_action(action_id act) -> bool {
    switch (act) {
        case ACTION_LOOK:
        case ACTION_PEEK:
        case ACTION_LIST_ITEMS:
        case ACTION_MAP:
        case ACTION_SKY:
        case ACTION_MISSIONS:
        case ACTION_SCORES:
        case ACTION_DIARY:
        case ACTION_FACTIONS:
        case ACTION_MORALE:
        case ACTION_MESSAGES:
        case ACTION_OPEN_WIKI:
        case ACTION_OPEN_HHG:
        case ACTION_HELP:
        case ACTION_OPTIONS:
        case ACTION_AUTOPICKUP:
        case ACTION_AUTONOTES:
        case ACTION_SAFEMODE:
        case ACTION_TOGGLE_SAFEMODE:
        case ACTION_TOGGLE_AUTOSAFE:
        case ACTION_IGNORE_ENEMY:
        case ACTION_WHITELIST_ENEMY:
        case ACTION_TOGGLE_AUTO_TRAVEL_MODE:
        case ACTION_TOGGLE_AUTO_PICKUP:
        case ACTION_TOGGLE_AUTO_FEATURES:
        case ACTION_TOGGLE_AUTO_PULP_BUTCHER:
        case ACTION_TOGGLE_AUTO_MINING:
        case ACTION_TOGGLE_THIEF_MODE:
        case ACTION_TOGGLE_AUTO_FORAGING:
        case ACTION_DISTRACTION_MANAGER:
        case ACTION_COLOR:
        case ACTION_WORLD_MODS:
        case ACTION_PL_INFO:
        case ACTION_KEYBINDINGS:
        case ACTION_TOGGLE_FULLSCREEN:
        case ACTION_TOGGLE_PIXEL_MINIMAP:
        case ACTION_TOGGLE_PANEL_ADM:
        case ACTION_PANEL_MGMT:
        case ACTION_RELOAD_TILESET:
        case ACTION_ZOOM_IN:
        case ACTION_ZOOM_OUT:
        case ACTION_CENTER:
        case ACTION_SHIFT_N:
        case ACTION_SHIFT_NE:
        case ACTION_SHIFT_E:
        case ACTION_SHIFT_SE:
        case ACTION_SHIFT_S:
        case ACTION_SHIFT_SW:
        case ACTION_SHIFT_W:
        case ACTION_SHIFT_NW:
        case ACTION_TOGGLE_MAP_MEMORY:
        case ACTION_TOGGLE_HOUR_TIMER:
        case ACTION_TOGGLE_ZONE_OVERLAY:
        case ACTION_DISPLAY_SUBMAP_GRID:
        case ACTION_TIMEOUT:
        case ACTION_NULL:
        case ACTION_COOP_CHAT:
        case ACTION_COOP_MENU:
        case ACTION_COOP_PLAYERS:
            return true;
        default:
            return false;
    }
}

// ============================================================================
// Network message handling
// ============================================================================

void send(const std::string& msg) { net::client_send(msg); }

void send_chat(const std::string& text) {
    send("{\"t\":\"chat\",\"text\":" + json_quote(text) + "}");
}

// A question raised by our own action while the host runs it; the host
// waits for the answer.  Kinds: a menu choice, a direction, a map tile, text.
// The conversation the host runs for our character, in a window like the
// player's.  The window (and what was said) is kept for the questions of one
// conversation.
int talk_conversation = -1;
std::unique_ptr<dialogue_window> talk_window;

std::string answer_talk(const JsonObject& jo) {
    const int conversation = jo.get_int("conv", 0);
    if (!talk_window || conversation != talk_conversation) {
        talk_window = std::make_unique<dialogue_window>();
        talk_conversation = conversation;
    }
    dialogue_window& d_win = *talk_window;
    const std::string npc_name = jo.get_string("name", "");
    if (!jo.get_bool("repeat", false)) { d_win.add_to_history(jo.get_string("text", "")); }
    std::vector<talk_data> responses;
    for (JsonArray r : jo.get_array("resp")) {
        responses.push_back(talk_data{
            .letter = static_cast<char>(r.get_int(0)),
            .col = color_from_string(r.get_string(1)),
            .text = r.get_string(2),
        });
    }
    if (responses.empty()) { return ",\"i\":-1"; }

    size_t selected = 0;
    ui_adaptor ui;
    ui.on_screen_resize([&](ui_adaptor& ui) { d_win.resize_dialogue(ui); });
    ui.mark_resize();
    ui.on_redraw([&](const ui_adaptor&) {
        d_win.print_header(npc_name);
        d_win.display_responses(responses, selected);
    });
    const size_t count = responses.size();
    d_win.refresh_response_display();
    while (true) {
        ui_manager::redraw();
        const int ch = inp_mngr.get_input_event().get_first_input();
        if (ch == KEY_UP) {
            selected = selected > 0 ? selected - 1 : count - 1;
            continue;
        }
        if (ch == KEY_DOWN) {
            selected = selected + 1 < count ? selected + 1 : 0;
            continue;
        }
        if (ch == KEY_PPAGE || ch == KEY_NPAGE) {
            if (const std::optional<size_t> entry = d_win.handle_scrolling(ch)) {
                selected = *entry;
            }
            continue;
        }
        // Look at, size up, opinion, yell: the host knows what they show.
        if (ch == 'L' || ch == 'S' || ch == 'O' || ch == 'Y') {
            return ",\"sp\":" + json_quote(std::string(1, static_cast<char>(ch)));
        }
        const int pick =
            ch == KEY_ENTER || ch == '\n' || ch == '\r' ? static_cast<int>(selected) : ch - 'a';
        if (pick >= 0 && pick < static_cast<int>(count)) {
            d_win.add_to_history(string_format(
                pgettext("you say something", "%s: %s"), colorize(_("You"), c_green),
                responses[pick].text));
            return string_format(",\"i\":%d", pick);
        }
    }
}

// The deal for one side of a trade: [index, type, name, amount] of what was
// picked.
std::string trade_picks(const std::vector<item_pricing>& list, const bool theirs) {
    std::string out;
    for (size_t i = 0; i < list.size(); ++i) {
        const item_pricing& ip = list[i];
        if (!ip.selected) { continue; }
        const int amount =
            ip.charges > 0
                ? (theirs ? ip.u_charges : ip.npc_charges)
                : (theirs ? ip.u_has : ip.npc_has);
        const item& it = *ip.locs.front();
        out += out.empty() ? "" : ",";
        out += string_format(
            "[%d,%s,%s,%d]", static_cast<int>(i), json_quote(it.typeId().str()),
            json_quote(it.display_name()), amount);
    }
    return "[" + out + "]";
}

// Trading (also a mission's reward): the trade window on our copies of both
// characters; the host checks and makes the deal.
std::string answer_trade(const JsonObject& jo) {
    npc* np = g->find_npc(character_id(jo.get_int("npc", -1)));
    if (np == nullptr) { return ",\"ok\":false"; }
    npc_trading::trade_state state;
    npc_trading::setup_trade_state(state, jo.get_int("cost", 0), *np);
    if (!trading_window(state).perform_trade(*np, jo.get_string("deal", ""))) {
        return ",\"ok\":false";
    }
    return ",\"ok\":true,\"theirs\":" + trade_picks(state.theirs, true)
         + ",\"yours\":" + trade_picks(state.yours, false);
}

// An animation the host drew (an explosion, a spell's area), shown here too.
void play_animation(message& m) {
    if (!S.in_game || !S.got_state) { return; }
    JsonObject jo = m.object();
    const std::string kind = jo.get_string("k", "");
    const std::string name = jo.get_string("n", "explosion");
    map& here = get_map();
    if (kind == "exp") {
        const tripoint_bub_ms p = abs_to_bub(
            tripoint_abs_ms(jo.get_int("x", 0), jo.get_int("y", 0), jo.get_int("z", 0)));
        if (here.inbounds(p)) {
            explosion_handler::draw_explosion(
                p, jo.get_int("r", 0),
                color_from_string(jo.get_string("c", ""), report_color_error::no), name);
        }
    } else if (kind == "cexp") {
        std::map<tripoint_bub_ms, nc_color> area;
        for (JsonArray e : jo.get_array("pts")) {
            const tripoint_bub_ms p = abs_to_bub(
                tripoint_abs_ms(e.get_int(0), e.get_int(1), e.get_int(2)));
            if (here.inbounds(p)) {
                area[p] = color_from_string(e.get_string(3), report_color_error::no);
            }
        }
        if (!area.empty()) {
            explosion_handler::draw_custom_explosion(get_avatar().bub_pos(), area, name);
        }
    } else if (kind == "bullet_traj") {
        char bullet = '*';
        const std::string b_str = jo.get_string("b", "*");
        if (!b_str.empty()) { bullet = b_str[0]; }
        const std::string custom_sprite = jo.get_string("s", "");
        const bool draw_as_line = jo.get_bool("l", false);
        std::vector<std::vector<tripoint_bub_ms>> trajectories;
        for (JsonArray traj_arr : jo.get_array("trajs")) {
            std::vector<tripoint_bub_ms> traj;
            for (JsonArray pt_arr : traj_arr) {
                const tripoint_abs_ms ap(pt_arr.get_int(0), pt_arr.get_int(1), pt_arr.get_int(2));
                const tripoint_bub_ms bp = abs_to_bub(ap);
                traj.push_back(bp);
            }
            if (!traj.empty()) {
                trajectories.push_back(std::move(traj));
            }
        }
        if (!trajectories.empty()) {
            draw_bullet_trajectories({
                .trajectories = trajectories,
                .bullet = bullet,
                .draw_as_line = draw_as_line,
                .custom_sprite = custom_sprite,
            });
        }
    }
}

void answer_question(message& m) {
    JsonObject jo = m.object();
    const int id = jo.get_int("id", 0);
    const std::string kind = jo.get_string("kind", "choice");
    std::string reply;
    if (kind == "omap") {
        // An item that reveals the map, used by our character: the overmap
        // around the spot it shows, as the host knows it.
        overmapbuffer& omb = get_overmapbuffer(get_avatar().get_dimension());
        for (JsonArray e : jo.get_array("tiles")) {
            const tripoint_abs_omt op(e.get_int(0), e.get_int(1), e.get_int(2));
            const oter_str_id id(e.get_string(3));
            if (id.is_valid()) {
                omb.ter_set(op, id.id());
                omb.set_seen(op, true);
            }
        }
        uistate.overmap_highlighted_omts.clear();
        for (JsonArray e : jo.get_array("marks")) {
            uistate.overmap_highlighted_omts.emplace(e.get_int(0), e.get_int(1), e.get_int(2));
        }
        ui::omap::choose_point(tripoint_abs_omt(jo.get_int("x"), jo.get_int("y"), jo.get_int("z")));
        uistate.overmap_highlighted_omts.clear();
        reply = ",\"ok\":true";
    } else if (kind == "talk") {
        reply = answer_talk(jo);
    } else if (kind == "trade") {
        reply = answer_trade(jo);
    } else if (kind == "dir") {
        const std::optional<tripoint_rel_ms> dir =
            choose_direction(jo.get_string("text", ""), jo.get_bool("vertical", false));
        reply =
            dir ? string_format(
                      ",\"ok\":true,\"dx\":%d,\"dy\":%d,\"dz\":%d", dir->x(), dir->y(), dir->z())
                : ",\"ok\":false";
    } else if (kind == "vehexam") {
        // The install/repair screen on our copy of the vehicle; the host
        // starts the job we pick.
        const tripoint_bub_ms pos = abs_to_bub(
            tripoint_abs_ms(jo.get_int("x", 0), jo.get_int("y", 0), jo.get_int("z", 0)));
        reply = ",\"ok\":false";
        if (const optional_vpart_position vp = get_map().veh_at(pos)) {
            std::unique_ptr<player_activity> act = veh_interact::run(vp->vehicle(), vp->mount());
            if (act && *act) {
                std::string values;
                for (const int v : act->values) {
                    values += values.empty() ? "" : ",";
                    values += std::to_string(v);
                }
                reply = string_format(
                    ",\"ok\":true,\"cmd\":%d,\"moves\":%d,\"values\":[%s],\"part\":%s", act->index,
                    act->moves_total, values,
                    json_quote(act->str_values.empty() ? std::string() : act->str_values[0]));
                if (!act->targets.empty() && act->targets[0]) {
                    if (const std::optional<std::string> where = any_item_fields(
                            &*act->targets[0])) {
                        reply += ",\"item\":{" + where->substr(1) + "}";
                    }
                }
            }
        }
    } else if (kind == "peek") {
        g->peek(tripoint_rel_ms(jo.get_int("dx", 0), jo.get_int("dy", 0), jo.get_int("dz", 0)));
    } else if (kind == "multi") {
        // Several items: tick them (with an amount when there are several),
        // then confirm.
        std::vector<std::string> opts;
        std::vector<int> maxes;
        jo.read("opts", opts);
        jo.read("max", maxes);
        std::vector<int> chosen(opts.size(), 0);
        bool confirmed = false;
        int cursor = 0;
        while (true) {
            uilist menu;
            menu.text = jo.get_string("text", "") + "\n" + _("Select items, then choose \"Done\".");
            for (size_t i = 0; i < opts.size(); ++i) {
                const int max = i < maxes.size() ? maxes[i] : 1;
                const std::string mark =
                    chosen[i] == 0 ? "[ ] "
                    : max > 1      ? string_format("[%d] ", chosen[i])
                                   : "[x] ";
                menu.addentry(static_cast<int>(i), true, MENU_AUTOASSIGN, mark + opts[i]);
            }
            const int done = static_cast<int>(opts.size());
            menu.addentry(done, true, 'D', _("Done"));
            menu.selected = cursor;
            menu.query();
            if (menu.ret == done) {
                confirmed = true;
                break;
            }
            if (menu.ret < 0 || menu.ret >= done) { break; }
            cursor = menu.ret;
            const int max = menu.ret < static_cast<int>(maxes.size()) ? maxes[menu.ret] : 1;
            if (chosen[menu.ret] > 0) {
                chosen[menu.ret] = 0;
            } else if (max > 1) {
                string_input_popup amount;
                amount.title(string_format(_("How many (max %d)?"), max))
                    .text(std::to_string(max))
                    .only_digits(true);
                const int n = amount.query_int();
                if (!amount.canceled()) { chosen[menu.ret] = std::clamp(n, 0, max); }
            } else {
                chosen[menu.ret] = 1;
            }
        }
        std::string picks;
        if (confirmed) {
            for (size_t i = 0; i < chosen.size(); ++i) {
                if (chosen[i] > 0) {
                    picks += picks.empty() ? "" : ",";
                    picks += string_format("[%d,%d]", static_cast<int>(i), chosen[i]);
                }
            }
        }
        reply = ",\"picks\":[" + picks + "]";
    } else if (kind == "target") {
        // Targeting inside our action (an item, a turret...): a creature in
        // range, or any spot.
        avatar& u = get_avatar();
        const int range = std::max(1, jo.get_int("range", 60));
        std::vector<Creature*> targets = g->get_creatures_if([&](const Creature& c) {
            return &c != &u && u.sees(c) && rl_dist(u.bub_pos(), c.bub_pos()) <= range
                && c.attitude_to(u) == Attitude::A_HOSTILE;
        });
        std::sort(targets.begin(), targets.end(), [&u](const Creature* a, const Creature* b) {
            return rl_dist(u.bub_pos(), a->bub_pos()) < rl_dist(u.bub_pos(), b->bub_pos());
        });
        uilist menu;
        menu.text = jo.get_string("text", "");
        for (size_t i = 0; i < targets.size(); ++i) {
            menu.addentry(
                static_cast<int>(i), true, MENU_AUTOASSIGN,
                string_format(_("%1$s (%2$d)"), targets[i]->disp_name(),
                              rl_dist(u.bub_pos(), targets[i]->bub_pos())));
        }
        const int pick_spot = static_cast<int>(targets.size());
        menu.addentry(pick_spot, true, 's', _("Choose a spot…"));
        menu.query();
        std::optional<tripoint_bub_ms> pos;
        if (menu.ret >= 0 && menu.ret < pick_spot) {
            pos = targets[menu.ret]->bub_pos();
        } else if (menu.ret == pick_spot) {
            pos = g->look_around();
        }
        reply = pos ? ",\"ok\":true" + pos_fields(*pos) : ",\"ok\":false";
    } else if (kind == "tile") {
        add_msg(m_info, "%s", jo.get_string("text", ""));
        const std::optional<tripoint_bub_ms> pos = g->look_around();
        reply = pos ? ",\"ok\":true" + pos_fields(*pos) : ",\"ok\":false";
    } else if (kind == "pickup") {
        // The host's examine of a container etc. wants us to pick items there.
        const tripoint_bub_ms pos = abs_to_bub(
            tripoint_abs_ms(jo.get_int("x", 0), jo.get_int("y", 0), jo.get_int("z", 0)));
        reply = ",\"items\":[" + choose_pickup(pos) + "]";
    } else if (kind == "text") {
        string_input_popup popup;
        popup.title(jo.get_string("title", ""))
            .description(jo.get_string("desc", ""))
            .text(jo.get_string("init", ""))
            .only_digits(jo.get_bool("digits", false));
        const int max_length = jo.get_int("max", -1);
        if (max_length > 0) { popup.max_length(max_length); }
        popup.query();
        reply =
            popup.canceled() ? ",\"ok\":false" : ",\"ok\":true,\"s\":" + json_quote(popup.text());
    } else if (kind == "vending") {
        struct vend_entry {
            std::string name;
            int price = 0;
            bool enabled = true;
            nc_color color = c_white;
            std::string info;
        };
        std::vector<vend_entry> items;
        const int money = jo.get_int("money", 0);
        for (JsonObject e : jo.get_array("items")) {
            vend_entry itm;
            itm.name = e.get_string("name", "");
            itm.price = e.get_int("price", 0);
            itm.enabled = e.get_bool("en", true);
            itm.color = color_from_string(e.get_string("col", "white"), report_color_error::no);
            itm.info = e.get_string("info", "");
            items.push_back(std::move(itm));
        }
        int pick = -1;
        if (!items.empty()) {
            int w_items_w = 0;
            int w_info_w = 0;
            int list_lines = 0;
            int lines_above = 0;
            int lines_below = 0;
            constexpr int first_item_offset = 3;

            catacurses::window w;
            catacurses::window w_item_info;

            ui_adaptor ui;
            ui.on_screen_resize([&](ui_adaptor& ui_ad) {
                const point padding(
                    std::max(0, TERMX - FULL_SCREEN_WIDTH) / 4,
                    std::max(0, TERMY - FULL_SCREEN_HEIGHT) / 6);
                const int window_h = FULL_SCREEN_HEIGHT + std::max(0, TERMY - FULL_SCREEN_HEIGHT) * 2 / 3;
                const int window_w = FULL_SCREEN_WIDTH + std::max(0, TERMX - FULL_SCREEN_WIDTH) / 2;
                w_items_w = window_w / 2;
                w_info_w = window_w - w_items_w;
                list_lines = window_h - 4;

                lines_above = list_lines / 2;
                lines_below = list_lines / 2 + list_lines % 2;

                w = catacurses::newwin(window_h, w_items_w, padding);
                w_item_info = catacurses::newwin(window_h, w_info_w, padding + point(w_items_w, 0));

                ui_ad.position(padding, point(window_w, window_h));
            });
            ui.mark_resize();

            input_context ctxt("VENDING_MACHINE");
            ctxt.register_updown();
            ctxt.register_action("CONFIRM");
            ctxt.register_action("QUIT");
            ctxt.register_action("HELP_KEYBINDINGS");

            int cur_pos = 0;
            const int num_items = static_cast<int>(items.size());

            ui.on_redraw([&](const ui_adaptor&) {
                const int page_size = std::min(num_items, list_lines);

                werase(w);
                wborder(w, LINE_XOXO, LINE_XOXO, LINE_OXOX, LINE_OXOX,
                        LINE_OXXO, LINE_OOXX, LINE_XXOO, LINE_XOOX);
                mvwhline(w, point(1, first_item_offset - 1), LINE_OXOX, w_items_w - 2);
                mvwaddch(w, point(0, first_item_offset - 1), LINE_XXXO);
                mvwaddch(w, point(w_items_w - 1, first_item_offset - 1), LINE_XOXX);

                trim_and_print(w, point(2, 1), w_items_w - 3, c_light_gray,
                               _("Money left: %s"), format_money(money));

                int page_beg = 0;
                if (cur_pos < num_items - cur_pos) {
                    page_beg = std::max(0, cur_pos - lines_above);
                } else {
                    const int page_end = std::min(num_items, cur_pos + lines_below);
                    page_beg = std::max(0, page_end - list_lines);
                }

                for (int line = 0; line < page_size; ++line) {
                    const int i = page_beg + line;
                    const auto& elem = items[i];
                    const nc_color item_color = elem.enabled ? elem.color : c_dark_gray;
                    const nc_color line_color = i == cur_pos ? hilite(item_color) : item_color;
                    trim_and_print(w, point(1, first_item_offset + line), w_items_w - 3, line_color,
                                   "  %s", elem.name.c_str());
                }

                draw_scrollbar(w, cur_pos, list_lines, num_items, point(0, first_item_offset));
                wnoutrefresh(w);

                // Item description panel
                const auto& cur_item = items[cur_pos];
                werase(w_item_info);
                const int info_width = std::max(0, w_info_w - 3);
                if (info_width > 0 && !cur_item.info.empty()) {
                    const auto info_lines = foldstring(cur_item.info, info_width);
                    for (size_t info_line = 0; info_line < info_lines.size(); ++info_line) {
                        const point line_pos(2, 1 + static_cast<int>(info_line));
                        const auto& line_text = info_lines[info_line];
                        if (line_text == "--") {
                            mvwhline(w_item_info, line_pos, LINE_OXOX, info_width);
                        } else if (!line_text.empty()) {
                            trim_and_print(w_item_info, line_pos, info_width, c_light_gray, line_text);
                        }
                    }
                }
                wborder(w_item_info, LINE_XOXO, LINE_XOXO, LINE_OXOX, LINE_OXOX,
                        LINE_OXXO, LINE_OOXX, LINE_XXOO, LINE_XOOX);

                const nc_color name_color = cur_item.enabled ? cur_item.color : c_dark_gray;
                const std::string cost = format_money(cur_item.price);
                const std::string header_text = string_format("<%s> %s",
                                                colorize(cur_item.name, name_color), cost);
                trim_and_print(w_item_info, point_east, std::max(0, w_info_w - 3), c_light_gray, header_text);
                wnoutrefresh(w_item_info);
            });

            for (;;) {
                ui_manager::redraw();
                const std::string& action = ctxt.handle_input();
                if (action == "DOWN") {
                    cur_pos = (cur_pos + 1) % num_items;
                } else if (action == "UP") {
                    cur_pos = (cur_pos + num_items - 1) % num_items;
                } else if (action == "CONFIRM") {
                    pick = cur_pos;
                    break;
                } else if (action == "QUIT") {
                    pick = -1;
                    break;
                }
            }
        }
        reply = string_format(",\"i\":%d", pick);
    } else {
        std::vector<std::string> opts;
        std::vector<bool> en;
        jo.read("opts", opts);
        jo.read("en", en);
        uilist menu;
        menu.text = jo.get_string("text", "");
        menu.allow_cancel = jo.get_bool("cancel", false);
        for (size_t i = 0; i < opts.size(); ++i) {
            menu.addentry(static_cast<int>(i), i >= en.size() || en[i], MENU_AUTOASSIGN, opts[i]);
        }
        const bool any_enabled =
            std::any_of(menu.entries.begin(), menu.entries.end(), [](const uilist_entry& e) {
                return e.enabled;
            });
        int pick = -1;
        if (any_enabled) {
            do {
                menu.query();
                pick = menu.ret;
            } while (!menu.allow_cancel && (pick < 0 || pick >= static_cast<int>(opts.size())));
        }
        reply = string_format(",\"i\":%d", pick);
    }
    send(string_format("{\"t\":\"answer\",\"id\":%d%s}", id, reply));
    g->invalidate_main_ui_adaptor();
}

// After the host took a step of our walk to a clicked spot (our copy of the
// character is up to date by then), go on the way the player's walk does.
void finish_walking_step(const bool ok) {
    if (!S.walking) { return; }
    const auto step = *S.walking;
    S.walking.reset();
    avatar& u = get_avatar();
    if (!ok) {
        // The step failed (the host said why): the walk ends.
        u.clear_destination();
        return;
    }
    if (u.abs_pos() == step.to) { return; }
    if (u.abs_pos() == step.from) {
        // A door opened in the way: step through it next.
        auto route = u.get_auto_move_route();
        route.insert(route.begin(), abs_to_bub(step.to));
        u.set_destination(route);
        return;
    }
    // We're off course, possibly stumbling or stuck.
    add_msg(m_info, _("Auto-move canceled"));
    u.clear_destination();
}

void handle_line(const std::string& line) {
    message m(line);
    if (!m.valid()) { return; }
    const std::string& t = m.type();
    if (t == "state") {
        apply_state(m);
    } else if (t == "turn") {
        S.my_turn = true;
        S.awaiting_ack = false;
        if (S.waiting) { S.waiting = false; }
        S.turn_wait_started = 0;
    } else if (t == "ack") {
        S.awaiting_ack = false;
        get_avatar().movecounter = m.object().get_int("spent", 0);
        finish_walking_step(m.object().get_bool("ok", true));
        S.turn_wait_started = net::now_ms();
    } else if (t == "chat") {
        JsonObject jo = m.object();
        add_msg(m_info, "<color_light_cyan>%s</color>", jo.get_string("text", ""));
    } else if (t == "ask") {
        answer_question(m);
    } else if (t == "anim") {
        play_animation(m);
    } else if (t == "reveal") {
        // A spell or the like taught our character the map around them.
        JsonObject jo = m.object();
        overmapbuffer& omb = get_overmapbuffer(get_avatar().get_dimension());
        for (JsonArray e : jo.get_array("tiles")) {
            const tripoint_abs_omt op(e.get_int(0), e.get_int(1), e.get_int(2));
            const oter_str_id id(e.get_string(3));
            if (id.is_valid()) {
                omb.ter_set(op, id.id());
                omb.set_seen(op, true);
            }
        }
    } else if (t == "bye") {
        JsonObject jo = m.object();
        S.end_reason = jo.get_string("msg", _("The host ended the session."));
        S.leaving = true;
    } else if (t == "died") {
        S.end_reason = _("Your character has died.");
        S.leaving = true;
    } else if (t == "error") {
        JsonObject jo = m.object();
        add_msg(m_bad, _("Co-op: %s"), jo.get_string("msg", ""));
    }
}

// While the host acts, a notice at the top of the screen (like the host's
// own "Waiting for…") instead of lines in the message log.  Refreshed on every
// network pump so it goes away as soon as it is our turn.
std::unique_ptr<static_popup> waiting_notice;

void update_waiting_notice() {
    const bool host_acting =
        S.in_game && (!S.my_turn || S.awaiting_ack) && !S.waiting && !S.leaving;
    if (!host_acting) {
        if (waiting_notice) {
            waiting_notice.reset();
            g->invalidate_main_ui_adaptor();
        }
        return;
    }
    if (!waiting_notice) {
        waiting_notice = std::make_unique<static_popup>();
        waiting_notice->on_top(true);
    }
    // Waiting without having acted yet (just joined): count from now.
    if (S.turn_wait_started <= 0) { S.turn_wait_started = net::now_ms(); }
    const int secs =
        S.turn_wait_started > 0 ? static_cast<int>((net::now_ms() - S.turn_wait_started) / 1000) : 0;
    // With more players it may be another remote player's turn.
    const std::string& acting = S.acting.empty() || S.acting == S.my_name ? S.host_name : S.acting;
    waiting_notice->message(_("Waiting for %s to act… (%d s)"), acting, secs);
}

void flush_placeholders() {
    std::vector<tripoint_abs_sm> pending;
    {
        std::lock_guard<std::mutex> lk(placeholders_mutex);
        pending.swap(placeholders);
    }
    if (pending.empty() || !S.in_game) { return; }
    std::string list;
    mapbuffer& mb = get_map().get_mapbuffer();
    for (const tripoint_abs_sm& p : pending) {
        // Skip stubs that real data from the host has already replaced.
        const submap* sm = mb.lookup_submap_in_memory(p);
        const ter_id stub = p.z() > 0 ? t_open_air : t_null;
        if (sm == nullptr || !sm->is_uniform || sm->get_ter(point_sm_ms(0, 0)) != stub) {
            continue;
        }
        list += list.empty() ? "" : ",";
        list += string_format("[%d,%d,%d]", p.x(), p.y(), p.z());
    }
    if (!list.empty()) { send("{\"t\":\"need\",\"sm\":[" + list + "]}"); }
}

void handle_closed(const std::string& reason) {
    if (S.leaving) { return; }
    log("connection closed: " + reason);
    S.reconnecting = true;
    S.end_reason = string_format(_("Lost connection to the host (%s)."), reason);
}

std::string status_line() {
    if (!S.in_game) { return std::string(); }
    const int rtt = net::client_rtt_ms();
    std::string turn;
    if (S.waiting) {
        turn = colorize(_("WAITING"), c_light_blue);
    } else if (S.my_turn && !S.awaiting_ack) {
        turn = colorize(_("YOUR TURN"), c_light_green);
    } else if (S.awaiting_ack) {
        turn = colorize(_("ACTING…"), c_yellow);
    } else {
        const std::string& acting =
            S.acting.empty() || S.acting == S.my_name ? S.host_name : S.acting;
        turn = colorize(string_format(_("%s'S TURN"), acting), c_light_red);
    }
    std::string players;
    for (const std::string& name : S.players) {
        players += players.empty() ? "" : ", ";
        players += name;
    }
    return string_format(
        _("%s  Co-op: connected to %s (%s:%d), ping %s.  Players (%d): %s"), turn, S.host_name,
        S.address, S.port, rtt >= 0 ? string_format("%d ms", rtt) : std::string("?"),
        static_cast<int>(S.players.size()), players);
}

void leave_session(bool ask) {
    if (ask) {
        if (!query_yn(_(
                "Leave the co-op session?  The host keeps your character and brings it back when you join again."))) {
            return;
        }
        send("{\"t\":\"quit\"}");
        S.end_reason.clear();
        S.leaving = true;
        return;
    }
    // Teardown after the game loop ended.
    net::client_disconnect();
    net::clear_events();
    waiting_notice.reset();
    pending_aim.reset();
    if (S.has_remote_veh) {
        g->setremoteveh(nullptr);
        get_avatar().view_offset = tripoint_rel_ms::zero();
    }
    S = state_t();
    world_generator->set_active_world(nullptr);
    if (scratch_world_exists()) { world_generator->delete_world(scratch_world_name, true); }
}

} // namespace cata_mp::client

// ============================================================================
// Game hooks (namespace cata_mp)
// ============================================================================

namespace cata_mp {

using client::S;

bool join_game() {
    session_settings& s = settings();
    log_reset();
    client::S = client::state_t();

    // ---- address
    std::string text;
    {
        uilist menu;
        menu.title = _("Join a co-op game");
        menu.text = _(
            "Enter the host's address as IP or IP:port (default port 8080).\n"
            "Same network: the host's local IPv4 address (ipconfig).  Over the internet: "
            "the host's public address with port forwarding, or a Radmin VPN / Tailscale / "
            "ZeroTier address.");
        menu.addentry(0, true, 'n', _("Enter an address…"));
        for (size_t i = 0; i < s.recent_addresses.size(); ++i) {
            menu.addentry(static_cast<int>(i + 1), true, MENU_AUTOASSIGN, s.recent_addresses[i]);
        }
        menu.query();
        if (menu.ret < 0) { return false; }
        if (menu.ret == 0) {
            string_input_popup addr_popup;
            addr_popup.title(_("Host address (IP or IP:port):")).width(40).text(s.last_address);
            addr_popup.query();
            if (addr_popup.canceled()) { return false; }
            text = addr_popup.text();
        } else {
            text = s.recent_addresses[menu.ret - 1];
        }
    }
    if (!client::parse_address(text, S.address, S.port)) {
        popup(_("\"%s\" is not a valid address."), text);
        return false;
    }

    // ---- handshake (with a password retry)
    client::welcome_info info;
    std::string err;
    set_role(role::client);
    bool ok = client::connect_and_probe(info, err);
    if (!ok && err == _("Wrong password.")) {
        string_input_popup pw_popup;
        pw_popup.title(_("This session needs a password:")).width(30);
        pw_popup.query();
        if (pw_popup.canceled()) {
            client::abort_join(std::string());
            return false;
        }
        S.password = pw_popup.text();
        ok = client::connect_and_probe(info, err);
    }
    if (!ok) {
        client::abort_join(string_format(_("Could not join %s:%d.\n\n%s"), S.address, S.port, err));
        return false;
    }
    S.host_name = info.host;
    client::remember_address();
    log(string_format("probe ok: world '%s', host '%s', %d mods", info.world, info.host,
                      static_cast<int>(info.mods.size())));

    // ---- character choice
    bool new_character = true;
    bool random_character = false;
    // A character template saved earlier (character creation's "save template").
    std::string template_name;
    std::vector<std::string> templates;
    for (std::string path :
         get_files_from_path(".template", PATH_INFO::templatedir(), false, true)) {
        path.erase(path.find(".template"), std::string::npos);
        path.erase(0, path.find_last_of("\\/") + 1);
        templates.push_back(path);
    }
    std::sort(templates.begin(), templates.end(), localized_compare);
    {
        uilist menu;
        menu.title = string_format(_("Joining %s's world \"%s\""), info.host, info.world);
        menu.addentry(0, true, 'n', _("Create a new character"));
        menu.addentry(1000, true, 'r', _("Create a random character"));
        menu.addentry(
            2000, !templates.empty(), 't',
            templates.empty()
                ? _("Load from a template (no templates saved)")
                : _("Load from a template"));
        for (size_t i = 0; i < info.players.size(); ++i) {
            menu.addentry(static_cast<int>(i + 1), true, MENU_AUTOASSIGN,
                          string_format(_("Continue as %s"), info.players[i]));
        }
        menu.query();
        if (menu.ret == 2000) {
            uilist tmenu;
            tmenu.text = _("Which template?");
            for (size_t i = 0; i < templates.size(); ++i) {
                tmenu.addentry(static_cast<int>(i), true, MENU_AUTOASSIGN, templates[i]);
            }
            tmenu.query();
            if (tmenu.ret < 0 || tmenu.ret >= static_cast<int>(templates.size())) {
                client::abort_join(std::string());
                return false;
            }
            template_name = templates[tmenu.ret];
        } else if (menu.ret == 1000) {
            random_character = true;
        } else if (menu.ret < 0) {
            client::abort_join(std::string());
            return false;
        }
        if (menu.ret > 0 && menu.ret != 1000 && menu.ret != 2000) {
            new_character = false;
            S.my_name = info.players[menu.ret - 1];
        }
    }

    // ---- local scratch world with the host's mods
    if (!client::prepare_scratch_world(info)) {
        client::abort_join(std::string());
        return false;
    }
    avatar& pc = get_avatar();
    pc = avatar();
    if (new_character) {
        const character_type kind =
            !template_name.empty() ? character_type::TEMPLATE
            : random_character
                ? character_type::FULL_RANDOM
                : character_type::CUSTOM;
        if (!pc.create(kind, template_name)) {
            client::abort_join(std::string());
            return false;
        }
        S.my_name = pc.get_name();
    } else {
        if (!pc.create(character_type::NOW)) {
            client::abort_join(std::string());
            return false;
        }
    }

    // ---- join
    std::string join =
        "{\"t\":\"join\",\"name\":" + json_quote(S.my_name)
        + ",\"ver\":" + json_quote(protocol_version_string()) + ",\"pw\":" + json_quote(S.password);
    if (new_character) {
        join += ",\"char\":" + write_json([&pc](JsonOut& jsout) { pc.serialize(jsout); });
    } else {
        join += ",\"char\":null";
    }
    join += "}";
    net::client_send(join);
    if (!client::wait_for_message(
            {"joined"}, client::handshake_timeout_ms, _("Joining the game…"), err)) {
        client::abort_join(string_format(_("The host did not accept you:\n\n%s"), err));
        return false;
    }

    // ---- start a local game shell; the host's state replaces its contents.
    // Nothing of the local start matters, so make it one that always succeeds
    // on blank placeholder terrain.
    pc.starting_vehicle = vproto_id::NULL_ID();
    pc.random_start_location = false;
    pc.start_location = start_location_id("sloc_shelter");
    if (!mp_client_game_access::start_game(*g)) {
        client::abort_join(_("Could not start the client game."));
        return false;
    }
    mp_client_game_access::set_seed(*g, info.seed);
    client::remove_all_npcs();
    client::remove_all_monsters();
    S.in_game = true;
    add_msg(m_good, _("Co-op: joined %s's game as %s."), S.host_name, S.my_name);
    add_msg(
        m_info,
        _("Co-op: %s opens the co-op menu, %s chats.  Your actions are performed in turn with the host."),
        press_x(ACTION_COOP_MENU), press_x(ACTION_COOP_CHAT));
    log("joined as " + S.my_name);
    client_sync_safemode(g->safe_mode != SAFE_MODE_OFF);
    return true;
}

bool client_do_turn() {
    // The game caches what a character can craft with (nearby items and
    // temporary tool items) for the current turn.  A client goes round this
    // loop many times per turn of the host, freeing temporary items and
    // replacing map items in between, so the cache must not outlive a pass.
    get_avatar().invalidate_crafting_inventory();
    if (S.reconnecting && !S.leaving) {
        S.reconnecting = false;
        if (!client::try_reconnect()) { S.leaving = true; }
    }
    if (S.leaving) {
        if (!S.end_reason.empty()) { popup("%s", S.end_reason); }
        // Let go of our references to the host's creatures before the game
        // tears the world down (it removes the creatures itself; doing it here
        // would destroy them too early).
        S.monsters.clear();
        client::rebuild_monster_seeds();
        S.npc_ids.clear();
        // An aim spanning turns holds a reference to our weapon: drop it
        // before the game checks that no references are left.
        client::pending_aim.reset();
        g->uquit = QUIT_NOSAVED;
        return true;
    }
    pump();
    if (S.leaving || S.reconnecting) { return false; }
    if (!S.got_state) {
        static_popup notice;
        notice.message("%s", _("Receiving the world from the host…"));
        ui_manager::redraw();
        refresh_display();
        inp_mngr.pump_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        return false;
    }
    avatar& u = get_avatar();
    client::update_waiting_notice();
    // An aim spanning several turns continues as soon as it is our turn.
    if (client::pending_aim && S.my_turn && !S.awaiting_ack && !S.busy) {
        if (u.is_armed() && u.primary_weapon().is_gun()) {
            client::request_fire();
        } else {
            client::pending_aim.reset();
        }
        return false;
    }
    // handle_action() expects a character that can act; the host owns the
    // real move budget.  Activities run on the host only: drop any a local
    // menu left behind.
    u.moves = 100;
    if (u.activity && *u.activity) { u.activity = std::make_unique<player_activity>(); }
    mp_client_game_access::handle_action(*g);
    return false;
}

bool client_intercept_action(action_id act, const std::optional<tripoint_bub_ms>& mouse_target) {
    if (!is_client()) { return false; }
    if (act == ACTION_PEEK) {
        // The view is ours, but a peek takes time as on the host: it is
        // charged there as an action.
        avatar& peeker = get_avatar();
        const int before = peeker.moves;
        g->peek();
        if (peeker.moves < before) { client::send_action("peek"); }
        peeker.moves = before;
        return true;
    }
    if (client::is_local_ui_action(act)) { return false; }
    avatar& u = get_avatar();
    switch (act) {
        case ACTION_SAVE:
            client::leave_session(true);
            return true;
        case ACTION_QUICKSAVE:
            add_msg(m_info, _("Only the host can save the co-op world."));
            return true;
        case ACTION_QUICKLOAD:
        case ACTION_SUICIDE:
        case ACTION_DEBUG:
        case ACTION_LUA_CONSOLE:
        case ACTION_LUA_RELOAD:
        case ACTION_TOGGLE_DEBUG_MODE:
            add_msg(m_info, _("That is not available to a co-op client."));
            return true;
        case ACTION_INVENTORY:
        case ACTION_COMPARE:
            client::view_inventory();
            return true;
        default:
            break;
    }

    // Our character's long action (pulping, crafting...) runs on the host and
    // shows up here through the mirrored state.
    // Only the host knows; menus opened here may leave a local activity.
    const bool busy = S.busy;
    if (S.waiting || busy) {
        if (act == ACTION_PAUSE || act == ACTION_WAIT) {
            client::send("{\"t\":\"stop_wait\"}");
            add_msg(
                m_info,
                S.waiting ? _("You decide to stop waiting.") : _("You stop what you are doing."));
            // Don't wait for the host to confirm: it may be busy itself.
            S.waiting = false;
        } else {
            add_msg(m_info, S.waiting ? _("You are waiting.  Press the pause key to stop.")
                                      : _("You are busy.  Press the pause key to stop."));
        }
        return true;
    }
    if (!S.my_turn || S.awaiting_ack) {
        // The waiting notice at the top already says whose turn it is.
        return true;
    }

    switch (act) {
        case ACTION_MOVE_FORTH:
        case ACTION_MOVE_FORTH_RIGHT:
        case ACTION_MOVE_RIGHT:
        case ACTION_MOVE_BACK_RIGHT:
        case ACTION_MOVE_BACK:
        case ACTION_MOVE_BACK_LEFT:
        case ACTION_MOVE_LEFT:
        case ACTION_MOVE_FORTH_LEFT: {
            if (!g->check_safe_mode_allowed()) {
                u.clear_destination();
                return true;
            }
            if (u.controlling_vehicle || g->remoteveh() != nullptr) {
                // At the wheel the keys steer (x) and accelerate/brake (y).
                const point_rel_ms d = get_delta_from_movement_action(act, iso_rotate::no);
                client::send_action("drive", string_format(",\"dx\":%d,\"dy\":%d", d.x(), d.y()));
                return true;
            }
            const point_rel_ms d = get_delta_from_movement_action(act, iso_rotate::yes);
            // A step of a walk to a clicked spot: the host stops it where the
            // player's would stop.
            const bool walking = u.is_auto_moving();
            client::S.walking =
                walking
                    ? std::optional<client::auto_step>(client::auto_step{
                          .from = u.abs_pos(), .to = u.abs_pos() + tripoint_rel_ms(d.x(), d.y(), 0)})
                    : std::nullopt;
            client::send_action(
                "move",
                string_format(
                    ",\"dx\":%d,\"dy\":%d%s", d.x(), d.y(), walking ? ",\"auto\":true" : ""));
            return true;
        }
        case ACTION_CONTROL_VEHICLE:
            client::send_action("control_vehicle");
            return true;
        case ACTION_MOVE_DOWN:
            if (!g->check_safe_mode_allowed()) { return true; }
            client::send_action("vmove", ",\"dz\":-1");
            return true;
        case ACTION_MOVE_UP:
            if (!g->check_safe_mode_allowed()) { return true; }
            client::send_action("vmove", ",\"dz\":1");
            return true;
        case ACTION_PAUSE:
            if (!g->check_safe_mode_allowed()) { return true; }
            if (u.controlling_vehicle || g->remoteveh() != nullptr) {
                // At the wheel, waiting means keeping the vehicle going.
                client::send_action("drive", ",\"dx\":0,\"dy\":0");
                return true;
            }
            client::send_action("pause");
            return true;
        case ACTION_WAIT: {
            if (!g->check_safe_mode_allowed()) { return true; }
            int turns = 0;
            std::string until;
            if (client::choose_wait_duration(turns, until)) {
                S.waiting = true;
                client::send_action(
                    "wait", string_format(",\"turns\":%d,\"until\":%s", turns, json_quote(until)));
            }
            return true;
        }
        case ACTION_OPEN: {
            const std::optional<tripoint_bub_ms> p =
                mouse_target
                    ? mouse_target
                    : choose_adjacent_highlight(
                          _("Open where?"),
                          pgettext("no door, gate, curtain, etc.",
                                   "There is nothing that can be opened nearby."),
                          ACTION_OPEN, false);
            if (p) { client::send_action("open", client::pos_fields(*p)); }
            return true;
        }
        case ACTION_CLOSE: {
            const std::optional<tripoint_bub_ms> p =
                mouse_target
                    ? mouse_target
                    : choose_adjacent_highlight(
                          _("Close where?"),
                          pgettext("no door, gate, etc.",
                                   "There is nothing that can be closed nearby."),
                          ACTION_CLOSE, false);
            if (p) { client::send_action("close", client::pos_fields(*p)); }
            return true;
        }
        case ACTION_GRAB: {
            // Letting go needs no direction; the host knows what we hold.
            if (u.get_grab_type() != OBJECT_NONE) {
                client::send_action("grab", ",\"release\":true");
                return true;
            }
            const std::optional<tripoint_bub_ms> p = choose_adjacent(_("Grab where?"));
            if (!p) {
                add_msg(_("Never mind."));
                return true;
            }
            client::send_action("grab", client::pos_fields(*p));
            return true;
        }
        case ACTION_HAUL:
            client::send_action("haul");
            return true;
        case ACTION_SMASH: {
            const std::optional<tripoint_bub_ms> p = choose_adjacent_highlight(
                _("Smash where?"), _("There is nothing to smash nearby."), ACTION_SMASH, true);
            if (p) {
                bool acid = false;
                for (const item* it : get_map().i_at(*p)) {
                    if (it->is_corpse() && it->damage() < it->max_damage()
                        && (it->get_mtype()->has_flag(MF_REVIVES) || it->get_mtype()->zombify_into)
                        && it->get_mtype()->bloodType()->has_acid) {
                        acid = query_yn(_("Are you sure you want to pulp an acid filled corpse?"));
                        break;
                    }
                }
                client::
                    send_action("smash", client::pos_fields(*p) + (acid ? ",\"acid\":true" : ""));
            }
            return true;
        }
        case ACTION_EXAMINE: {
            std::optional<tripoint_bub_ms> p = mouse_target;
            if (!p) {
                p = choose_adjacent_highlight(
                    _("Examine where?"), _("There is nothing that can be examined nearby."),
                    ACTION_EXAMINE, true);
            }
            if (!p) { return true; }
            map& here = get_map();
            // A monster: the host shows its menu (pets, mechs, robots).
            if (g->critter_at<monster>(*p) != nullptr) {
                client::send_action("examine", client::pos_fields(*p));
                return true;
            }
            // Another character there: the host or an NPC.  Same options
            // as the host has for us: swap, examine wounds, attack.
            if (const npc* who = g->critter_at<npc>(*p)) {
                const bool adjacent = rl_dist(u.bub_pos(), *p) == 1;
                uilist menu;
                menu.text = string_format(_("What to do with %s?"), who->get_name());
                menu.addentry(0, adjacent && !who->is_enemy(), 's', _("Swap positions"));
                menu.addentry(2, true, 'w', _("Examine wounds"));
                menu.addentry(3, adjacent, 'a', _("Attack"));
                menu.query();
                const tripoint_rel_ms d = *p - u.bub_pos();
                if (menu.ret == 0) {
                    client::
                        send_action("move", string_format(",\"dx\":%d,\"dy\":%d", d.x(), d.y()));
                } else if (menu.ret == 2) {
                    const bool precise =
                        u.get_skill_level(skill_id("firstaid")) * 4 + u.per_cur >= 20;
                    who->body_window(_("Limbs of: ") + who->disp_name(), true, precise, 0, 0, 0,
                                     0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                } else if (menu.ret == 3 && query_yn(_("Really attack %s?"), who->get_name())) {
                    client::send_action("attack", client::pos_fields(*p));
                }
                return true;
            }
            const bool special =
                here.has_flag("CONSOLE", *p) || here.veh_at(*p) || !here.tr_at(*p).is_null()
                || (here.has_furn(*p)
                        ? here.furn(*p).obj().examine != &iexamine::none
                        : here.ter(*p).obj().examine != &iexamine::none);
            if (special) {
                client::send_action("examine", client::pos_fields(*p));
            } else if (!here.i_at(*p).empty()) {
                client::request_pickup(*p);
            } else if (here.has_flag("CONTAINER", *p)) {
                add_msg(_("It is empty."));
            } else {
                add_msg(_("There is nothing special about the %s."), here.name(*p));
            }
            return true;
        }
        case ACTION_PICKUP:
        case ACTION_PICKUP_ALL: {
            std::optional<tripoint_bub_ms> p = mouse_target;
            if (!p) {
                p = choose_adjacent_highlight(
                    _("Pick up items where?"), _("There is nothing to pick up nearby."),
                    ACTION_PICKUP, false);
            }
            if (p) { client::request_pickup(*p); }
            return true;
        }
        case ACTION_PICKUP_FEET:
            client::request_pickup(u.bub_pos());
            return true;
        case ACTION_DROP:
            client::request_drop();
            return true;
        case ACTION_DIR_DROP: {
            const std::optional<tripoint_bub_ms> p = choose_adjacent(_("Drop where?"));
            if (p) { client::request_drop(p); }
            return true;
        }
        case ACTION_WIELD: {
            item* it = game_menus::inv::wield(u);
            if (it != nullptr) {
                if (it->is_null()) {
                    client::send_action("unwield");
                } else if (item_index_of(u, it) < 0) {
                    client::request_ground_wield(it);
                } else {
                    client::request_item_action("wield", it);
                }
            }
            return true;
        }
        case ACTION_WEAR:
            client::request_item_action("wear", game_menus::inv::wear(u));
            return true;
        case ACTION_FIRE:
            client::request_fire();
            return true;
        case ACTION_THROW:
            client::request_throw();
            return true;
        case ACTION_AUTOATTACK:
            client::request_autoattack();
            return true;
        case ACTION_CHAT: {
            // NPCs we could talk to, as the game picks them for the player.
            std::vector<npc*> available = g->get_npcs_if([&](const npc& guy) {
                return guy.getID().get_value() != S.host_id && !is_proxy(guy) && !guy.is_dead()
                    && u.bub_pos().z() == guy.bub_pos().z() && u.sees(guy.bub_pos())
                    && rl_dist(u.bub_pos(), guy.bub_pos()) <= SEEX * 2;
            });
            uilist menu;
            menu.text = _("What do you want to do?");
            menu.addentry(0, true, 'a', _("Yell"));
            menu.addentry(1, true, 'b', _("Yell a sentence"));
            menu.addentry(
                2, !available.empty(), 't',
                available.size() == 1
                    ? string_format(_("Talk to %s"), available.front()->get_name())
                    : _("Talk to…"));
            menu.query();
            if (menu.ret == 2) {
                npc* who = available.front();
                if (available.size() > 1) {
                    uilist pick;
                    pick.text = _("Talk to whom?");
                    for (size_t i = 0; i < available.size(); ++i) {
                        pick.addentry(
                            static_cast<int>(i), true, MENU_AUTOASSIGN, available[i]->get_name());
                    }
                    pick.query();
                    if (pick.ret < 0 || pick.ret >= static_cast<int>(available.size())) {
                        return true;
                    }
                    who = available[pick.ret];
                }
                client::send_action("talk", string_format(",\"id\":%d", who->getID().get_value()));
            } else if (menu.ret == 0) {
                client::send_action("shout");
            } else if (menu.ret == 1) {
                string_input_popup popup;
                popup.title(_("Yell a sentence"))
                    .width(64)
                    .max_length(128)
                    .description(_("Enter a sentence to yell"))
                    .query();
                if (!popup.canceled() && !popup.text().empty()) {
                    client::send_action("shout", ",\"text\":" + json_quote(popup.text()));
                }
            }
            return true;
        }
        case ACTION_USE:
            client::request_use(nullptr);
            return true;
        case ACTION_BUTCHER:
            client::request_butcher();
            return true;
        case ACTION_READ: {
            item* book = game_menus::inv::read(u);
            if (book == nullptr) { return true; }
            const std::optional<std::string> where = client::any_item_fields(book);
            if (!where) {
                add_msg(m_info, _("You can't reach that."));
                return true;
            }
            client::send_action("read", *where);
            return true;
        }
        case ACTION_USE_WIELDED:
            if (u.is_armed()) {
                client::request_use(&u.primary_weapon());
            } else {
                add_msg(m_info, _("You are not wielding anything you could use."));
            }
            return true;
        case ACTION_CONSTRUCT:
            // The usual menu; picking a spot sends the request to the host.
            construction_menu(false);
            return true;
        case ACTION_CRAFT:
        case ACTION_LONGCRAFT:
        case ACTION_RECRAFT:
            client::request_craft(act == ACTION_LONGCRAFT, act == ACTION_RECRAFT);
            return true;
        case ACTION_RELOAD_WEAPON:
        case ACTION_RELOAD_WIELDED:
        case ACTION_RELOAD_ITEM:
            client::send_action("reload");
            return true;
        case ACTION_SELECT_FIRE_MODE:
            client::send_action("fire_mode");
            return true;
        case ACTION_UNLOAD:
            client::request_unload();
            return true;
        case ACTION_TAKE_OFF:
            client::request_item_action("takeoff", game_menus::inv::take_off(u));
            return true;
        case ACTION_EAT:
        case ACTION_OPEN_CONSUME:
            client::request_item_action("eat", game_menus::inv::consume(u));
            return true;
        case ACTION_TOGGLE_RUN:
            client::send_action(
                "move_mode",
                string_format(
                    ",\"mode\":%d", u.get_movement_mode() == CMM_RUN ? CMM_WALK : CMM_RUN));
            return true;
        case ACTION_TOGGLE_CROUCH:
            client::send_action(
                "move_mode",
                string_format(
                    ",\"mode\":%d", u.get_movement_mode() == CMM_CROUCH ? CMM_WALK : CMM_CROUCH));
            return true;
        case ACTION_TOGGLE_PRONE:
            client::send_action(
                "move_mode",
                string_format(
                    ",\"mode\":%d", u.get_movement_mode() == CMM_PRONE ? CMM_WALK : CMM_PRONE));
            return true;
        case ACTION_CYCLE_MOVE:
            client::send_action("move_mode", ",\"cycle\":true");
            return true;
        case ACTION_OPEN_MOVEMENT: {
            uilist as_m;
            as_m.text = _("Change to which movement mode?");
            as_m.entries.emplace_back(CMM_RUN, true, 'r', _("Run"));
            as_m.entries.emplace_back(CMM_WALK, true, 'w', _("Walk"));
            as_m.entries.emplace_back(CMM_CROUCH, true, 'c', _("Crouch"));
            as_m.entries.emplace_back(CMM_PRONE, true, 'p', _("Prone"));
            as_m.entries.emplace_back(CMM_COUNT, true, '"', _("Cycle move mode"));
            as_m.selected = 1;
            as_m.query();
            if (as_m.ret == CMM_COUNT) {
                client::send_action("move_mode", ",\"cycle\":true");
            } else if (as_m.ret >= 0 && as_m.ret < CMM_COUNT) {
                client::send_action("move_mode", string_format(",\"mode\":%d", as_m.ret));
            }
            return true;
        }
        case ACTION_JUMP: {
            if (!iexamine::can_start_jump_over_tile(u)) { return true; }
            const auto allowed = [&u](const tripoint_bub_ms& pos) {
                return iexamine::can_jump_over_tile(u, pos);
            };
            const std::optional<tripoint_bub_ms> target = choose_adjacent_highlight(
                _("Jump across where?"), _("There is no adjacent tile you can jump across."),
                allowed);
            if (target) { client::send_action("jump", client::pos_fields(*target)); }
            return true;
        }
        case ACTION_DISASSEMBLE: {
            item* target = game_menus::inv::disassemble(u);
            if (target == nullptr) { return true; }
            const std::optional<std::string> where = client::any_item_fields(target);
            if (!where) {
                add_msg(m_info, _("You can't reach that."));
                return true;
            }
            client::send_action("disassemble", *where);
            return true;
        }
        case ACTION_RESET_MOVE:
            client::send_action("move_mode", string_format(",\"mode\":%d", CMM_WALK));
            return true;
        case ACTION_CAST_SPELL:
        case ACTION_CAST_LAST_SPELL:
            client::request_cast(act == ACTION_CAST_LAST_SPELL);
            return true;
        case ACTION_BIONICS:
            client::request_bionic();
            return true;
        case ACTION_MUTATIONS:
            client::request_mutation();
            return true;
        case ACTION_PICK_STYLE:
            client::request_style();
            return true;
        case ACTION_SORT_ARMOR:
            client::request_armor_layers();
            return true;
        default:
            add_msg(m_info, _("That action is not available in co-op yet."));
            return true;
    }
}

} // namespace cata_mp

namespace cata_mp {
bool can_auto_move() {
    return !is_client()
        || (client::S.my_turn && !client::S.awaiting_ack && !client::S.waiting && !client::S.busy);
}

auto client_sync_safemode(bool on) -> void {
    if (!is_client()) { return; }
    client::send(string_format("{\"t\":\"safemode\",\"on\":%s}", on ? "true" : "false"));
}

bool input_should_return() {
    if (!is_client()) { return false; }
    // A walk to a clicked spot goes on by itself once it is our turn again.
    return client::S.leaving || client::S.reconnecting
        || (get_avatar().has_destination() && can_auto_move());
}
} // namespace cata_mp

namespace cata_mp {
bool client_capture_pickup(std::vector<pickup::pick_drop_selection>& targets) {
    if (!is_client() || !client::capturing_pickup) { return false; }
    client::pickup_capture = std::move(targets);
    return true;
}

bool client_request_construct(const std::string& id, const tripoint_bub_ms& pnt) {
    if (!is_client()) { return false; }
    client::send_action("construct", client::pos_fields(pnt) + ",\"id\":" + json_quote(id));
    return true;
}

uintptr_t monster_sprite_seed(const monster& mon) {
    if (is_client()) {
        const auto it = client::monster_seeds.find(&mon);
        if (it != client::monster_seeds.end()) { return it->second; }
    }
    return reinterpret_cast<uintptr_t>(&mon);
}

void client_placeholder_created(const tripoint_abs_sm& base) {
    if (!is_client()) { return; }
    std::lock_guard<std::mutex> lk(client::placeholders_mutex);
    for (const point_rel_sm& d :
         {point_rel_sm(0, 0), point_rel_sm(1, 0), point_rel_sm(0, 1), point_rel_sm(1, 1)}) {
        client::placeholders.push_back(base + d);
    }
}
} // namespace cata_mp

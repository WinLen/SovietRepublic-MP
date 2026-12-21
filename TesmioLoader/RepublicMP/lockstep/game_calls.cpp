// SPDX-License-Identifier: GPL-3.0-only
// See game_calls.h. The sites and their argument kinds follow SoylentGreed's
// game-call commands (RepublicLAN, read against the disassembly of 1.1.1.9).
#include "game_calls.h"
#include "commands.h"
#include "purchase.h"
#include "world_refs.h"
#include "line_accept.h"
#include "junction_accept.h"
#include "rename.h"
#include "building_switches.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../game/session_patches.h"
#include "../session/two_states.h"
#include "../session/save_sync.h"
#include "../ui/native_menu.h"
#include "../ui/lang.h"
#include <array>
#include <limits.h>
#include <math.h>
#include <string.h>
#include <utility>
#include "../determinism/determinism.h"
#include <intrin.h>
#pragma intrinsic(_AddressOfReturnAddress)

#define SEND_TO_DEPOT 0x41F0F0
#define LINES_OFFSET 0x128B8
#define DELETE_CLEANUP 0x4BC740
#define DRAG_RVA 0x9E0BA8        // the depot window's dragged vehicle (interface state)
#define MAX_ARGS 7

// Argument kinds: x ignored (0), W the world, M the pointer world+worldPointer
// holds, V a vehicle, B a building, L a line, O a vehicle, building or line,
// o the same or null, b a byte, I a 32-bit integer, F a float (the fourth
// argument only: it travels in xmm3).
struct GameCallSite {
    unsigned site, target;
    const char* name;
    const char* schema;
    unsigned worldPointer;
    unsigned result; // what a captured call answers the window
    bool orDepot;    // when the routine answers false, the window sends the vehicle (argument 2) to its depot
    int special;
};

enum {
    CALL_PLAIN = 0,
    // Not made during a session at all: the window changes the simulation every
    // frame on this PC only (it shows what the simulation last computed instead).
    CALL_PRESENTATION,
    // The line window's Accept: the copy goes to line_accept.cpp.
    CALL_LINE_ACCEPT,
    // The Accept block's later call (presentation): the vehicles' +66c are put back first.
    CALL_ACCEPT_MEASURES,
    // The lines list's Delete: +1 = 0, 499600, then 4962c0(manager, 1).
    CALL_DELETE_LINE,
    // The junction window's Accept: the copy goes to junction_accept.cpp.
    CALL_JUNCTION_ACCEPT,
    // The settings page applies its copy of the game rules: the copy goes to commands.cpp.
    CALL_GAME_RULES,
    // Made on this PC only, never carried: a cache the simulation rebuilds before it reads it.
    CALL_LOCAL,
    // The routine reads the depot window's dragged vehicle (exe+996b98): it travels as argument 0,
    // and every PC puts it in its own global for the call.
    CALL_DRAG,
    // The rename window's write (5290 = swprintf): a city's or a crossroad's name goes to rename.cpp.
    CALL_RENAME,
    // Residential building window (6f8cc0): invite immigrants/experts buttons (6fee1e, 6ff31a, 6ff52d, 6ffa4e).
    CALL_INVITE_CITIZENS,
    // Depot window row drop (7c7e87 uncouple + 7c7ed8 couple): relay passes hovered vehicle r15 in r8
    // and raw slot vehicle r14 in r9 to guard against self-drops on click/double-click.
    CALL_DEPOT_ROW_UNCOUPLE,
    CALL_DEPOT_ROW_COUPLE,
    // Vehicle window (7d6b00): add Soviet/Western border stop, delete stop, change current stop, release vehicle.
    CALL_ADD_BORDER_STOP,
    CALL_DELETE_STOP,
    CALL_CHANGE_STOP,
    CALL_RELEASE_VEHICLE,
    CALL_MANUAL_BUY_RES,
    CALL_DENOMINATION,
    CALL_AUTO_REPLACE_CLEAR,
    CALL_DETACH_PERSONAL_CAR,
    CALL_AUTO_BUY_RES,
    CALL_WASTE_CONTAINER,
    CALL_SET_FOR_BIO,
    CALL_FIRE_DISPATCH,
    CALL_DISCARD_VEH_CARGO,
    CALL_EMPTY_STORAGE,
    CALL_CANCEL_CRIME_ASSIGN,
    CALL_DO_FIND_CONNECTIONS,
    CALL_GAME_RULES_REBUILD_STORAGES,
    CALL_SPACE_LAUNCH,
    CALL_SPACE_ORBIT_ATTACH,
    CALL_SPACE_ORBIT_DETACH,
};

// Appended only: a command names its site by index.
static const GameCallSite kSites[] = {
    { 0x7E8161, 0x4BDF90, "line window: copy schedule to vehicle", "MOObo", 0x128B8, 0, false },
    { 0x7E8175, 0x3DA390, "line window: refresh vehicle after schedule copy", "WO", 0, 0, false },
    { 0x7E82A9, 0x1C3780, "line window: replace vehicle", "WoOb", 0, 0, false },
    { 0x7E88C9, 0x3DA390, "line window: refresh vehicle", "WO", 0, 0, false },
    { 0x8187AA, 0x6F3220, "vehicle window: rebuild route after assignment", "Vbbb", 0, 0, false, CALL_PRESENTATION },
    { 0x818A9C, 0x6F3220, "vehicle window: rebuild route after assignment (second)", "Vbbb", 0, 0, false, CALL_PRESENTATION },
    { 0x8190EE, 0x6F9320, "vehicle window: release vehicle", "V", 0, 0, false, CALL_RELEASE_VEHICLE },
    { 0x8190F9, 0x3DA390, "vehicle window: refresh vehicle", "WO", 0, 0, false },
    { 0x818F8F, 0x6EB6C0, "vehicle window: toggle vehicle state", "V", 0, 0, false },
    { 0x819173, 0x6EB6C0, "vehicle window: toggle vehicle state (second)", "V", 0, 0, false },
    { 0x815BE6, 0x41F0F0, "vehicle window: send to depot (keyboard)", "WVbbbb", 0, 0, false },
    { 0x818F2B, 0x41F0F0, "vehicle window: send to depot", "WVbbbb", 0, 0, false },
    { 0x82736A, 0x4BDF90, "vehicle window: clear the vehicle's line", "MoVbo", 0x128B8, 0, false },
    { 0x827372, 0x6AF130, "vehicle window: refresh the vehicle after clearing its line", "V", 0, 0, false },
    { 0x818F38, 0x41EC10, "vehicle window: send back to workplace", "xV", 0, 1, true },
    { 0x81964B, 0x6A20E0, "vehicle window: next color/skin", "VI", 0, 0, false },
    { 0x813708, 0x3DA390, "line window: launch vehicle", "WO", 0, 0, false },
    { 0x818FD5, 0x63C3B0, "vehicle window: locomotive back to auto-replacement", "MV", 0xD4E0, 0, false },
    { 0x811F77, 0x4B7A30, "line window: clear line data", "L", 0, 0, false },
    { 0x377D57, 0x4BD260, "lines list: create new line", "MI", 0x128B8, 0, false },
    { 0x737F2E, 0x41F0F0, "building window: call all vehicles home (each vehicle)", "WVbbbb", 0, 0, false },
    { 0x77B9E3, 0x204DA0, "building window: try sending all vehicles with cargo", "WO", 0, 0, false },
    { 0x77FA69, 0x204EA0, "building window (second): try sending all vehicles with cargo", "WO", 0, 0, false },
    // 6bf1d0 rebuilds the cargo summary (vehicle +458/+470, the window's "Carried" list) from the
    // train's cargo; it writes nothing else, and the simulation's readers rebuild it first.
    { 0x815A0B, 0x6F3220, "vehicle window: cargo summary for display", "Vbbb", 0, 0, false, CALL_LOCAL },
    { 0x829BE3, 0x6F3220, "vehicle window: cargo summary for the schedule list", "Vbbb", 0, 0, false, CALL_LOCAL },
    { 0x810390, 0x4BBCB0, "line window: accept changes", "xLxx", 0, 0, false, CALL_LINE_ACCEPT },
    { 0x81039B, 0x4BAA20, "line window: accept (merge equal lines)", "ML", 0x128B8, 0, false, CALL_PRESENTATION },
    { 0x81041E, 0x245730, "line window: accept (mark the line changed)", "Lx", 0, 0, false, CALL_ACCEPT_MEASURES },
    { 0x81042D, 0x4BDAD0, "line window: accept (vehicles take the stops)", "ML", 0x128B8, 0, false, CALL_PRESENTATION },
    { 0x81043B, 0x4BFA80, "line window: accept (name a private line)", "xL", 0, 0, false, CALL_PRESENTATION },
    { 0x377FD1, 0x4BFA80, "lines list: delete line", "xL", 0, 0, false, CALL_DELETE_LINE },
    { 0x377FDF, 0x4BC740, "lines list: delete line (cleanup)", "Mb", 0x128B8, 0, false, CALL_PRESENTATION },
    // A late-phase tool (main thread): building_addfield adds the picked field to the farm +d298.
    { 0x1F3104, 0x17AA50, "field tool: add a field to a farm", "WBOF", 0, 0, false },
    // The junction window's Accept block (7595bb..7595f9): the copy into the junction is carried,
    // the rest of the block is made by the command on every PC.
    { 0x7969E2, 0x23F360, "junction window: accept (reset the junction)", "x", 0, 0, false, CALL_PRESENTATION },
    { 0x7969ED, 0x241590, "junction window: accept (copy into the junction)", "xx", 0, 0, false, CALL_JUNCTION_ACCEPT },
    { 0x796A05, 0x245730, "junction window: accept (mark the junction changed)", "xx", 0, 0, false, CALL_PRESENTATION },
    { 0x796A0C, 0x111350, "junction window: accept (take the junction off the list)", "xx", 0, 0, false, CALL_PRESENTATION },
    // The game menu's settings page: "Save settings", closing the window and the "Change settings?"
    // popup apply the page's copy of the game rules with 337170(world).
    { 0x35923F, 0x355DD0, "settings page: save settings", "W", 0, 0, false, CALL_GAME_RULES },
    { 0x355D6F, 0x355DD0, "settings page: close", "W", 0, 0, false, CALL_GAME_RULES },
    { 0x83F49F, 0x355DD0, "settings popup: change settings", "W", 0, 0, false, CALL_GAME_RULES },
    // Selling a vehicle: the confirm window's Yes (7f2d50) and the building windows' "sell all
    // vehicles" prompts call 3dee50(world, vehicle, 1, 0, 0, 0, 0.0f), which queues the sale.
    { 0x833130, 0x3FE170, "sell a vehicle", "WObbbbF", 0, 0, false },
    { 0x833C00, 0x3FE170, "sell vehicles of a building", "WObbbbF", 0, 0, false },
    { 0x833CFE, 0x3FE170, "sell a listed vehicle", "WObbbbF", 0, 0, false },
    // Links and office assignments the building windows remove or make: lists of
    // the buildings (+f98/+fb0, the assigned building's +888), heap only.
    { 0x77C63F, 0x1E2120, "building window: remove the building from its partner's list", "xOO", 0, 0, false },
    { 0x77C64A, 0x17B490, "building window: remove link record by index", "xOI", 0, 0, false },
    { 0x780A16, 0x1E2120, "building window (second): remove the building from its partner's list", "xOO", 0, 0, false },
    { 0x780A24, 0x17B490, "building window (second): remove link record by index", "xOI", 0, 0, false },
    { 0x783A19, 0x17B490, "station window: remove link record by index", "xOI", 0, 0, false },
    { 0x7A4AFA, 0x1E2120, "link list window: remove the building from its partner's list", "xOO", 0, 0, false },
    { 0x7A4B0A, 0x17B520, "link list window: remove the link record to a partner", "xOO", 0, 0, false },
    { 0x7A4C1E, 0x17ACB0, "link list window: unassign building from office", "WOO", 0, 0, false },
    { 0x7ACD1A, 0x17ACB0, "office window: unassign building from office", "WOO", 0, 0, false },
    { 0x7ADB95, 0x17ACB0, "office list: unassign building from office", "WOO", 0, 0, false },
    { 0x77CF89, 0x17B380, "clear all links (confirmation)", "xO", 0, 0, false },
    { 0x74A99A, 0x17A5E0, "assign construction office", "WOOFbb", 0, 0, false },
    { 0x74AA1F, 0x17ACB0, "unassign construction office", "WOO", 0, 0, false },
    { 0x74E19A, 0x17A5E0, "assign construction office (second window)", "WOOFbb", 0, 0, false },
    { 0x74E220, 0x17ACB0, "unassign construction office (second window)", "WOO", 0, 0, false },
    // The depot window composes trains by drag and drop: 3fdef0(world, vehicle) takes the dragged
    // vehicle off its head, 3fd5d0(world, head, vehicle, index, 1, 0, &result) couples it at the
    // index (-1 the end; the result only picks the window's message), 3fe520(-, head) moves the
    // dragged vehicle and its wagons onto the head. With the vehicle window's replace or line copy
    // tool selected, its rows act like the line window's.
    { 0x806058, 0x421280, "depot window: uncouple the dragged vehicle (train drop)", "WV", 0, 0, false },
    { 0x806065, 0x4218B0, "depot window: attach the dragged train to the vehicle", "VV", 0, 0, false, CALL_DRAG },
    { 0x8064D7, 0x421280, "depot window: uncouple the dragged vehicle (row drop)", "WV", 0, 0, false, CALL_DEPOT_ROW_UNCOUPLE },
    { 0x806528, 0x420960, "depot window: couple the dragged vehicle at the row", "WVVIbbx", 0, 0, false, CALL_DEPOT_ROW_COUPLE },
    { 0x807300, 0x421280, "depot window: uncouple the dragged vehicle (end drop)", "WV", 0, 0, false },
    { 0x807337, 0x420960, "depot window: couple the dragged vehicle at the end", "WVVIbbx", 0, 0, false },
    { 0x806844, 0x1C3F50, "depot window: replace tool (prepare the replaced vehicle)", "WV", 0, 0, false },
    { 0x806855, 0x1C3780, "depot window: replace tool (replace by the row's vehicle)", "WoOb", 0, 0, false },
    { 0x806AA8, 0x4BDF90, "depot window: line copy tool (put the row's vehicle on the line)", "MLVbo", 0x128B8, 0, false },
    { 0x806ABC, 0x3DA390, "depot window: line copy tool (refresh the vehicle)", "WO", 0, 0, false },
    { 0x842330, 0x52D0, "rename window: write the name", "xxx", 0, 0, false, CALL_RENAME },
    { 0x734FDE, 0x422E60, "building window: invite Third World immigrants (USD)", "WxxB", 0, 0x1CE, false, CALL_INVITE_CITIZENS },
    { 0x7354DA, 0x422E60, "building window: invite Soviet immigrants (tutorial)", "WxxB", 1, 0x187, false, CALL_INVITE_CITIZENS },
    { 0x7356ED, 0x422E60, "building window: invite Soviet immigrants (RUB)", "WxxB", 2, 0x1A2, false, CALL_INVITE_CITIZENS },
    { 0x735C0E, 0x422E60, "building window: invite educated Soviet experts (RUB)", "WxxB", 3, 0x1FA, false, CALL_INVITE_CITIZENS },
    { 0x1F5402, 0x17A5E0, "demolition tool: assign office to network building", "WOOFbb", 0, 0, false },
    { 0x1F5419, 0x1B91B0, "demolition tool: set priority on network building", "WOb", 0, 0, false },
    { 0x1F59AD, 0x17A5E0, "demolition tool: assign office to building", "WOOFbb", 0, 0, false },
    { 0x1F59D1, 0x1B91B0, "demolition tool: set priority on building", "WOb", 0, 0, false },
    { 0x7AD844, 0x1B91B0, "office window: toggle building priority", "WOb", 0, 0, false },
    { 0x7BB137, 0x1B91B0, "building window: toggle construction/demolition priority", "WOb", 0, 0, false },
    { 0x81873A, RVA_VEH_ADD_STOP, "vehicle window: add Soviet border stop", "VMIx", WORLD_SOVIET_BORDER_BLD_OFF, 0x1EF, false, CALL_ADD_BORDER_STOP },
    { 0x818A2C, RVA_VEH_ADD_STOP, "vehicle window: add Western border stop", "VMIx", WORLD_WESTERN_BORDER_BLD_OFF, 0x1ED, false, CALL_ADD_BORDER_STOP },
    { 0x818D5D, RVA_VEH_DEL_STOP, "vehicle window: delete stop", "VIx", 0, 0x50, false, CALL_DELETE_STOP },
    { 0x818E9C, RVA_HELI_REROUTE, "vehicle window: change current stop", "VI", 0, 0, false, CALL_CHANGE_STOP },
    { 0x8196B7, RVA_VEH_INVERT_STOPS, "vehicle window: invert stop order", "V", 0, 0, false },
    { SITE_BLD_MANUAL_BUY_RES_RVA, BLD_MANUAL_BUY_RES_RVA, "building window: manual buy resources", "WBI", 0, 0, false, CALL_MANUAL_BUY_RES },
    { SITE_COPY_OFFICE_ASSIGN_NET_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "copy office tool: assign office to network building", "WOOFbb", 0, 0, false },
    { SITE_COPY_OFFICE_ASSIGN_BLD_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "copy office tool: assign office to building", "WOOFbb", 0, 0, false },
    { SITE_CONSTRUCT_TOOL_START_PLAN_RVA, RVA_START_PLANNED_CONSTRUCTION, "construction tool: start planned network construction", "WObx", 0, 0, false },
    { SITE_CONSTRUCT_TOOL_ASSIGN_NET_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "construction tool: assign office to network building", "WOOFbb", 0, 0, false },
    { SITE_CONSTRUCT_TOOL_ASSIGN_BLD_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "construction tool: assign office to building", "WOOFbb", 0, 0, false },
    { SITE_COPY_DIST_OFFICE_RVA, FN_COPY_DIST_OFFICE_RVA, "copy tool: copy distribution office settings", "WBB", 0, 0, false },
    { SITE_COPY_WASTE_SETTINGS_RVA, FN_COPY_WASTE_SETTINGS_RVA, "copy tool: copy technical services waste settings", "WBB", 0, 0, false },
    { SITE_COPY_TRANSFER_SETTINGS_RVA, FN_COPY_TRANSFER_SETTINGS_RVA, "copy tool: copy factory connection settings", "WBB", 0, 0, false },
    { SITE_FACTORY_REPLACE_MACHINES_2_RVA, RVA_START_PLANNED_CONSTRUCTION, "factory window: replace machines", "WObb", 0, 0, false },
    // 0x7D8738 -> 0x664940 omitted: pure read-only per-frame vehicle-window predicate (interception flooded Lockstep).
    { SITE_DENOMINATION_RVA, FN_CURRENCY_DENOMINATION_RVA, "denomination popup: redenominate currency", "W", 0, 0, false, CALL_DENOMINATION },
    { SITE_FACTORY_REPLACE_MACHINES_1_RVA, RVA_START_PLANNED_CONSTRUCTION, "factory window: replace machines (first currency)", "WObb", 0, 0, false },
    { SITE_AUTO_REPLACE_CLEAR_RVA, RVA_SET_AUTO_REPLACE, "purchase window: clear auto-replace rule", "Mxx", WORLD_AUTO_REPLACE_MGR_OFFSET, 0, false, CALL_AUTO_REPLACE_CLEAR },
    { SITE_LINES_LIST_ASSIGN_VEHICLE_RVA, RVA_LINES_ASSIGN_VEHICLE, "lines list: assign line to vehicle (line_set)", "MLVbo", WORLD_LINES_OFFSET, 0, false },
    { SITE_RECALL_DETACH_PERSONAL_CAR_RVA, RVA_DETACH_PERSONAL_CAR, "building window: detach personal car from citizen", "WV", 0, 0, false, CALL_DETACH_PERSONAL_CAR },
    { SITE_RECALL_SEND_TO_DEPOT_RVA, SEND_TO_DEPOT, "building window: recall personal car to depot", "WVbbbb", 0, 0, false },
    { SITE_BLD_INIT_SLIDERS_DISABLE_RVA, BLD_INIT_RES_SLIDERS_RVA, "building window: init auto-buy disable sliders", "WBb", 0, 0, false, CALL_LOCAL },
    { SITE_BLD_INIT_SLIDERS_CANCEL_RVA, BLD_INIT_RES_SLIDERS_RVA, "building window: restore manual-buy cancel sliders", "WBb", 0, 0, false, CALL_LOCAL },
    { SITE_BLD_AUTO_BUY_DISABLE_RVA, BLD_APPLY_AUTO_BUY_RVA, "building window: disable auto-buy resources", "WBI", 1, 0, false, CALL_AUTO_BUY_RES },
    { SITE_BLD_AUTO_BUY_APPLY_RVA, BLD_APPLY_AUTO_BUY_RVA, "building window: apply auto-buy resources", "WBI", 0, 0, false, CALL_AUTO_BUY_RES },
    { SITE_FACTORY_QUEUE_LIMIT_DEC_RVA, RVA_RECOMPUTE_FACTORY_QUEUE_LIMIT, "factory window: recompute queue worker limit (-)", "xB", 0, 0, false, CALL_PRESENTATION },
    { SITE_FACTORY_QUEUE_LIMIT_INC_RVA, RVA_RECOMPUTE_FACTORY_QUEUE_LIMIT, "factory window: recompute queue worker limit (+)", "xB", 0, 0, false, CALL_PRESENTATION },
    { SITE_WASTE_CONTAINER_SPLIT_RVA, FN_WASTE_CONTAINER_SPLIT_RVA, "waste window: split waste container", "xBI", 0, 0, false, CALL_WASTE_CONTAINER },
    { SITE_WASTE_CONTAINER_MERGE_RVA, FN_WASTE_CONTAINER_MERGE_RVA, "waste window: merge waste container", "WBI", 0, 0, false, CALL_WASTE_CONTAINER },
    { SITE_SET_FOR_BIO_WASTE_WIN_RVA, FN_SET_FOR_BIO_RVA, "waste window: transfer bio-waste to compost/fertilizer slot", "BIIF", 0, 0, false, CALL_SET_FOR_BIO },
    { SITE_SET_FOR_BIO_RES_WIN_RVA, FN_SET_FOR_BIO_RVA, "building window: transfer bio-waste to compost/fertilizer slot", "BIIF", 0, 0, false, CALL_SET_FOR_BIO },
    { SITE_FIRESTATION_DISPATCH_ROAD_RVA, FN_FIRE_DISPATCH_RVA, "firestation tool: dispatch road vehicle to fire", "xBV", 0, 0, false, CALL_FIRE_DISPATCH },
    { SITE_FIRESTATION_DISPATCH_HELI_RVA, FN_FIRE_DISPATCH_RVA, "firestation tool: dispatch helicopter to fire", "xBV", 0, 0, false, CALL_FIRE_DISPATCH },
    { SITE_ASSIGN_CO_SINGLE_START_RVA, RVA_START_PLANNED_CONSTRUCTION, "assign co tool: start planned construction (single)", "WObx", 0, 0, false },
    { SITE_ASSIGN_CO_SINGLE_ASSIGN_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "assign co tool: assign office (single)", "WOOFbb", 0, 0, false },
    { SITE_ASSIGN_CO_SINGLE_RAIL_START_RVA, RVA_START_PLANNED_CONSTRUCTION, "assign co tool: start planned construction (single rail)", "WObx", 0, 0, false },
    { SITE_ASSIGN_CO_SINGLE_RAIL_ASSIGN_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "assign co tool: assign rail office (single)", "WOOFbb", 0, 0, false },
    { SITE_ASSIGN_CO_RECT_START_RVA, RVA_START_PLANNED_CONSTRUCTION, "assign co tool: start planned construction (rect)", "WObx", 0, 0, false },
    { SITE_ASSIGN_CO_RECT_ASSIGN_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "assign co tool: assign office (rect)", "WOOFbb", 0, 0, false },
    { SITE_ASSIGN_CO_RECT_RAIL_START_RVA, RVA_START_PLANNED_CONSTRUCTION, "assign co tool: start planned construction (rect rail)", "WObx", 0, 0, false },
    { SITE_ASSIGN_CO_RECT_RAIL_ASSIGN_RVA, RVA_ASSIGN_CONSTRUCTION_OFFICE, "assign co tool: assign rail office (rect)", "WOOFbb", 0, 0, false },
    { SITE_ASSIGN_CO_SINGLE_UNASSIGN_RVA, RVA_UNASSIGN_CONSTRUCTION_OFFICE, "assign co tool: unassign office (single)", "WOO", 0, 0, false },
    { SITE_ASSIGN_CO_RECT_UNASSIGN_RVA, RVA_UNASSIGN_CONSTRUCTION_OFFICE, "assign co tool: unassign office (rect)", "WOO", 0, 0, false },
    { SITE_DISCARD_VEH_CARGO_RVA, FN_DISCARD_VEH_CARGO_RVA, "discard popup: discard vehicle cargo", "Vb", 0, 0, false, CALL_DISCARD_VEH_CARGO },
    { SITE_DISCARD_CARRIED_VEH_RVA, FN_DISCARD_CARRIED_VEH_RVA, "discard popup: discard carried vehicle", "WVbbbbI", 0, 0, false },
    { SITE_EMPTY_STORAGE_RVA, FN_CAN_DISCARD_STORAGE_RVA, "discard popup: empty whole building storage", "BI", 0, 0, false, CALL_EMPTY_STORAGE },
    { SITE_EMPTY_BLD_VEH_CARGO_POPUP_RVA, FN_DISCARD_VEH_CARGO_RVA, "discard popup: empty parked vehicle cargo", "Vb", 0, 0, false },
    { SITE_EMPTY_BLD_VEH_CARGO_CONFIRM_RVA, FN_DISCARD_VEH_CARGO_RVA, "building confirm: empty parked vehicle cargo", "Vb", 0, 0, false },
    { SITE_REPAIR_CANCEL_QUEUE_RVA, FN_REPAIR_CANCEL_QUEUE_RVA, "repair station: cancel vehicle repair queue item", "WBII", 0, 0, false },
    { SITE_CANCEL_CRIME_ASSIGN_RVA, FN_UI_PLAY_SOUND_RVA, "crime window: cancel case assignment", "WxIBI", 0, 0, false, CALL_CANCEL_CRIME_ASSIGN },
    { SITE_DO_FIND_CONNECTIONS_RVA, FN_PF_CTOR_RVA, "distribution office: find factory/storage connections", "xWB", 0, 0, false, CALL_DO_FIND_CONNECTIONS },
    { SITE_GAME_RULES_REBUILD_1_RVA, FN_REBUILD_BLD_STORAGES_RVA, "settings page: rebuild storages before close", "WB", 0, 0, false, CALL_GAME_RULES_REBUILD_STORAGES },
    { SITE_GAME_RULES_REBUILD_2_RVA, FN_REBUILD_BLD_STORAGES_RVA, "settings page: rebuild storages before save", "WB", 0, 0, false, CALL_GAME_RULES_REBUILD_STORAGES },
    { SITE_GAME_RULES_REBUILD_3_RVA, FN_REBUILD_BLD_STORAGES_RVA, "settings popup: rebuild storages before apply", "WB", 0, 0, false, CALL_GAME_RULES_REBUILD_STORAGES },
    { SITE_SPACE_LAUNCH_NEW_ORBIT_RVA, FN_SPACE_LAUNCH_ROCKET_RVA, "launch pad: launch rocket into new orbit", "VI", 0, 0, false, CALL_SPACE_LAUNCH },
    { SITE_SPACE_LAUNCH_CATCH_ORBIT_RVA, FN_SPACE_LAUNCH_ROCKET_RVA, "launch pad: launch rocket into existing orbit", "VI", 0, 0, false, CALL_SPACE_LAUNCH },
    { SITE_SPACE_ORBIT_ATTACH_RVA, FN_SPACE_ORBIT_ATTACH_RVA, "orbital attach tool: dock spacecraft to station", "VVI", 0, 0, false, CALL_SPACE_ORBIT_ATTACH },
    { SITE_SPACE_ORBIT_DETACH_RVA, FN_SPACE_ORBIT_DETACH_RVA, "vehicle window: undock spacecraft", "V", 0, 0, false, CALL_SPACE_ORBIT_DETACH },
};
#define SITE_COUNT (sizeof(kSites) / sizeof(kSites[0]))

enum { OBJ_NONE = 0, OBJ_VEHICLE = 1, OBJ_BUILDING = 2, OBJ_LINE = 3 };

#pragma pack(push, 1)
struct GameCallMsg {
    unsigned index;
    unsigned target;              // the site's routine, a check
    unsigned char kinds[MAX_ARGS]; // OBJ_* of an object argument
    RouteRef refs[MAX_ARGS];
    unsigned values[MAX_ARGS];    // b / I arguments
};
#pragma pack(pop)

void GameCalls_Bind(const TsmHost* host)
{
    TsmBind(host);
}
static BYTE* World() { return g_exeBase + WORLD_RVA; }
static U64 Q(U64 at) { return *(U64*)at; }

typedef U64 (*CallFn)(U64, U64, U64, U64, U64, U64, U64);
typedef U64 (*CallF4Fn)(U64, U64, U64, float, U64, U64, U64);

// A site whose fourth argument is a float (kept as its bits in a[3]).
static bool Float4(const GameCallSite& s)
{
    return s.schema[0] && s.schema[1] && s.schema[2] && s.schema[3] == 'F';
}

static float AsFloat(U64 bits)
{
    unsigned b = (unsigned)bits;
    float f;
    memcpy(&f, &b, 4);
    return f;
}

static U64 CallSite(const GameCallSite& s, const U64* a)
{
    if (Float4(s))
        return ((CallF4Fn)(g_exeBase + s.target))(a[0], a[1], a[2], AsFloat(a[3]), a[4], a[5], a[6]);
    return ((CallFn)(g_exeBase + s.target))(a[0], a[1], a[2], a[3], a[4], a[5], a[6]);
}

static void LinkSpawnedChildToParent(U64 world)
{
    U64 wBeg = Q(world + WORLD_CITIZENS_OFFSET), wEnd = Q(world + WORLD_CITIZENS_OFFSET + 8);
    if (!wBeg || wEnd < wBeg + 16) return;
    U64 count = (wEnd - wBeg) >> 3;
    U64 child  = Q(wBeg + (count - 1) * 8);
    U64 parent = Q(wBeg + (count - 2) * 8);
    if (child && parent) {
        *(U64*)(child + CIT_PARENT_PTR_OFF) = parent;
        *(U64*)(parent + CIT_CHILD_PTR_OFF) = child;
    }
}

#ifndef BLD_CAT_RESIDENTIAL
#define BLD_CAT_RESIDENTIAL 2
#endif

static bool ValidateInviteCitizensTarget(U64 building, U64* outBldType)
{
    const float progress = *(const float*)(building + BLD_PROGRESS_OFFSET);
    const unsigned char isDemolishing = *(const unsigned char*)(building + BLD_IS_DEMOLITION_SITE_OFFSET);
    if (!(progress >= 1.0f) || isDemolishing != 0) {
        Logf("republicmp  GAME CALL: invite_citizens skipped (not ready: progress=%.2f demol=%u)",
             progress, (unsigned)isDemolishing);
        return false;
    }

    const U64 bldType = Q(building + BLD_TYPE_OFFSET);
    const int cat = bldType ? *(const int*)(bldType + BLD_TYPE_CAT_OFF) : -1;
    if (!bldType || cat != BLD_CAT_RESIDENTIAL) {
        Logf("republicmp  GAME CALL: invite_citizens skipped (non-residential: cat=%d)", cat);
        return false;
    }

    if (TwoStates_IsActive()) {
        const int owner = TwoStates_GetCommandOwner();
        if (owner != 0) {
            const float* pos = (const float*)(building + OBJ_POS_OFFSET);
            if (!TwoStates_CanControlBuilding(*(const int*)building, pos[0], pos[2], owner)) {
                Logf("republicmp  GAME CALL: invite_citizens skipped (foreign owner=%d pos=(%.1f,%.1f))",
                     owner, pos[0], pos[2]);
                return false;
            }
        }
    }
    *outBldType = bldType;
    return true;
}

static void InviteCitizensNow(U64 world, U64 building, unsigned mode)
{
    if (!world || !building || mode > 3) return;
    U64 bldType = 0;
    if (!ValidateInviteCitizensTarget(building, &bldType)) return;
    typedef U64 (*SpawnCitizenFn)(U64 world, U64 bld, unsigned char isChild, unsigned char isSoviet, unsigned char isThirdWorld, unsigned char unusedZero);
    typedef int (*RandFn)();
    typedef float (*RandFloatFn)(float minVal, float maxVal);

    const BYTE* spawnSite = g_exeBase + RVA_SPAWN_CITIZEN;
    SpawnCitizenFn spawnCit = (spawnSite[0] == 0x48) ? (SpawnCitizenFn)spawnSite : *(const SpawnCitizenFn*)spawnSite;
    if (!spawnCit) return;
    RandFn randFn = *(const RandFn*)(g_exeBase + RVA_IAT_RAND);
    RandFloatFn randFloatFn = *(const RandFloatFn*)(g_exeBase + RVA_IAT_RAND_FLOAT);

    U64 cBeg = Q(building + BLD_CITIZENS_BEGIN_OFF), cEnd = Q(building + BLD_CITIZENS_END_OFF);
    int currentIndependent = 0;
    for (U64 p = cBeg; p && p < cEnd; p += 8) {
        U64 cit = Q(p);
        if (cit && Q(cit + CIT_PARENT_PTR_OFF) == 0) currentIndependent++;
    }
    U64 resSpec = Q(bldType + BLD_TYPE_RES_SPEC_PTR_OFF);
    if (!resSpec) return;
    int maxFlats = (int)(*(const float*)(resSpec + RES_SPEC_MAX_FLATS_FLOAT_OFF));
    if (currentIndependent >= maxFlats) return;

    U64 bldArea  = Q(building + BLD_AREA_PTR_OFF);
    U64 cityStat = bldArea ? Q(bldArea + AREA_CITY_STAT_PTR_OFF) : 0;

    const bool isUsd = (mode == 0);
    const bool isExpert = (mode == 3);
    const int maxBatch = isExpert ? 5 : 10;
    const int childMod = isUsd ? 3 : 2;
    const unsigned char isSoviet = isUsd ? 0 : 1;
    const unsigned char isThirdWorld = isUsd ? 1 : 0;
    const bool unlimitedMoney = (*(const int*)(world + WORLD_UNLIMITED_MONEY_OFFSET) != 0);

    float kExpertMult = *(const float*)(g_exeBase + RVA_INVITE_EXPERT_MULT_FLOAT);
    if (kExpertMult <= 0.0f) kExpertMult = 2.5f;
    float kEduMin = *(const float*)(g_exeBase + RVA_INVITE_EXPERT_EDU_MIN_FLOAT);
    if (kEduMin <= 0.0f) kEduMin = 2.05f;
    float kEduMax = *(const float*)(g_exeBase + RVA_INVITE_EXPERT_EDU_MAX_FLOAT);
    if (kEduMax <= 0.0f) kEduMax = 2.30f;

    double* treasury = (double*)(world + (isUsd ? WORLD_USD_OFFSET : WORLD_RUB_OFFSET));
    const unsigned spendOff = STAT_IMMIGRANT_SPEND_OFF + (isUsd ? 0u : 4u);
    const unsigned countOff = STAT_CITIZEN_COUNTS_OFF + (isUsd ? 16u : 12u);

    for (int i = 0; i < maxBatch; i++) {
        float rateMult = 1.0f;
        if (mode == 0)      rateMult = *(const float*)(world + WORLD_IMMIGRANT_RATE_MULT_USD_OFF);
        else if (mode == 2) rateMult = *(const float*)(world + WORLD_IMMIGRANT_RATE_MULT_RUB_OFF);
        else if (mode == 3) rateMult = *(const float*)(world + WORLD_IMMIGRANT_RATE_MULT_RUB_OFF) * kExpertMult;

        float basePrice = *(const float*)(world + (isUsd ? WORLD_PRICE_IMMIGRANT_USD_OFF : WORLD_PRICE_IMMIGRANT_RUB_OFF));
        double price = (double)(basePrice * rateMult);
        if (currentIndependent >= maxFlats) break;
        if (!unlimitedMoney && *treasury <= price) break;

        if (!unlimitedMoney) *treasury -= price;
        spawnCit(world, building, 0, isSoviet, isThirdWorld, 0);
        if (isExpert) {
            float edu = randFloatFn ? randFloatFn(kEduMin, kEduMax) : kEduMin;
            U64 wBeg = Q(world + WORLD_CITIZENS_OFFSET), wEnd = Q(world + WORLD_CITIZENS_OFFSET + 8);
            if (wBeg && wEnd >= wBeg + 8) {
                U64 lastCit = Q(wEnd - 8);
                if (lastCit) *(float*)(lastCit + CIT_EDUCATION_FLOAT_OFF) = edu;
            }
        }
        float baseSpend = *(const float*)(world + (isUsd ? WORLD_IMMIGRANT_BASE_SPEND_USD_OFF : WORLD_IMMIGRANT_BASE_SPEND_RUB_OFF));
        float statSpend = baseSpend * rateMult;
        *(int*)(world + WORLD_STAT_CURRENT_OFFSET + countOff) += 1;
        *(float*)(world + WORLD_STAT_CURRENT_OFFSET + spendOff) += statSpend;
        if (cityStat) {
            *(int*)(cityStat + countOff) += 1;
            *(float*)(cityStat + spendOff) += statSpend;
        }
        currentIndependent++;
        if (randFn && (randFn() % childMod) == 0) {
            spawnCit(world, building, 1, isSoviet, isThirdWorld, 0);
            LinkSpawnedChildToParent(world);
        }
    }
}

void GameCalls_InviteCitizensForTest(unsigned long long world, unsigned long long building, unsigned mode)
{
    InviteCitizensNow(world, building, mode);
}

static bool HasPassengersInCarriedSummary(U64 vehicle)
{
    U64 cBeg = Q(vehicle + 0x458), cEnd = Q(vehicle + 0x460);
    for (U64 p = cBeg; p && p + 16 <= cEnd; p += 16) {
        const char* resName = *(const char**)p;
        if (resName && strcmp(resName, "passengers") == 0) return true;
    }
    return false;
}

static void AddBorderStopNow(U64 world, U64 vehicle, U64 borderBld, int insertIdx)
{
    if (!world || !vehicle || !borderBld) return;
    typedef unsigned char (*AddStopFn)(U64 veh, U64 bld, unsigned idx, unsigned char flag);
    typedef void (*RebuildCargoSumFn)(U64 veh, unsigned char a, unsigned char b, unsigned char c);
    typedef void (*LinesNotifyVehFn)(U64 mgr, U64 veh);

    const BYTE* addStopCode = g_exeBase + RVA_VEH_ADD_STOP;
    if (addStopCode[0] != 0) {
        if (!(((AddStopFn)addStopCode)(vehicle, borderBld, (unsigned)insertIdx, 0) & 0xFF)) return;
    }
    const BYTE* rebuildCode = g_exeBase + RVA_VEH_REBUILD_CARGO_SUM;
    if (rebuildCode[0] != 0) {
        ((RebuildCargoSumFn)rebuildCode)(vehicle, 1, 0, 0);
    }

    unsigned char hasPass = HasPassengersInCarriedSummary(vehicle) ? 1 : 0;
    U64 sBeg = Q(vehicle + VEH_STOPS_LIST_OFFSET), sEnd = Q(vehicle + VEH_STOPS_LIST_OFFSET + 8);
    long long nStops = (sBeg && sEnd >= sBeg) ? (long long)((sEnd - sBeg) / VEH_STOP_RECORD_STRIDE) : 0;
    if (nStops > 0) {
        U64 vType = Q(vehicle + VEH_TYPE_PTR_OFFSET);
        int cat = vType ? *(const int*)(vType + VEH_TYPE_CATEGORY_OFFSET) : 0;
        if (*(const int*)(vehicle + 0x182C) == 1 && vType != 0 && nStops == 1 &&
            (cat == 6 || cat == 8 || cat == 10)) {
            U64 stopRec = sBeg + (U64)(nStops - 1) * VEH_STOP_RECORD_STRIDE;
            *(BYTE*)(stopRec + 0x00) = 0;
            *(BYTE*)(stopRec + VEH_STOP_HALF_STRIDE) = 0;
        } else {
            int targetStop = (insertIdx == -1) ? (int)(nStops - 1) : (insertIdx + 1);
            if (targetStop >= 0 && targetStop < (int)nStops) {
                U64 stopRec = sBeg + (U64)targetStop * VEH_STOP_RECORD_STRIDE;
                *(BYTE*)(stopRec + 0x00) = hasPass;
                *(BYTE*)(stopRec + VEH_STOP_HALF_STRIDE) = 1;
            }
        }
    }

    U64 linesMgr = Q(world + LINES_OFFSET);
    const BYTE* notifyCode = g_exeBase + RVA_LINES_NOTIFY_VEH;
    if (linesMgr && notifyCode[0] != 0) {
        ((LinesNotifyVehFn)notifyCode)(linesMgr, vehicle);
    }
}

static void DeleteStopNow(U64 world, U64 vehicle, int stopIdx)
{
    if (!world || !vehicle || stopIdx < 0) return;
    U64 sBeg = Q(vehicle + VEH_STOP_BLD_PTR_VEC_OFF), sEnd = Q(vehicle + VEH_STOP_BLD_PTR_VEC_OFF + 8);
    if (!sBeg || sEnd <= sBeg || (U64)stopIdx >= (sEnd - sBeg) / 8) return;
    U64 stopBld = Q(sBeg + (U64)stopIdx * 8);

    typedef unsigned char (*DelStopFn)(U64 veh, int idx);
    const BYTE* delCode = g_exeBase + RVA_VEH_DEL_STOP;
    if (delCode[0] != 0) {
        if (!(((DelStopFn)delCode)(vehicle, stopIdx) & 0xFF)) return;
    }

    U64 linesMgr = Q(world + LINES_OFFSET);
    const BYTE* notifyCode = g_exeBase + RVA_LINES_NOTIFY_VEH;
    if (linesMgr && notifyCode[0] != 0) {
        typedef void (*LinesNotifyVehFn)(U64 mgr, U64 veh);
        ((LinesNotifyVehFn)notifyCode)(linesMgr, vehicle);
    }
    *(BYTE*)(vehicle + 0xD78) = 1;
    if (Q(vehicle + VEH_STOPPED_BLD_OFFSET) == stopBld && *(const BYTE*)(vehicle + VEH_CUSTOM_LINE_FLAG_OFF) == 0) {
        *(U64*)(vehicle + VEH_STOPPED_BLD_OFFSET) = 0;
    }
}

static void ChangeCurrentStopNow(U64 vehicle, int stopIdx)
{
    if (!vehicle || stopIdx < 0) return;
    U64 sBeg = Q(vehicle + VEH_STOP_BLD_PTR_VEC_OFF), sEnd = Q(vehicle + VEH_STOP_BLD_PTR_VEC_OFF + 8);
    if (!sBeg || sEnd <= sBeg || (U64)stopIdx >= (sEnd - sBeg) / 8) return;
    U64 vType = Q(vehicle + VEH_TYPE_PTR_OFFSET);
    int cat = vType ? *(const int*)(vType + VEH_TYPE_CATEGORY_OFFSET) : 0;
    bool inDepot = (Q(vehicle + 0x528) == 0 && Q(vehicle + VEH_STOPPED_BLD_OFFSET) == 0 &&
                    (cat != 10 || Q(vehicle + 0xC80) == 0));
    if (inDepot) {
        *(int*)(vehicle + VEH_SCHED_IDX_OFFSET) = stopIdx;
        *(BYTE*)(vehicle + 0xD78) = 1;
        *(float*)(vehicle + 0x66C) = -1.0f;
        *(BYTE*)(vehicle + 0x668) = 1;
        if (cat == 4) *(BYTE*)(vehicle + 0xD79) = 1;
    } else {
        *(U64*)(vehicle + VEH_TARGET_STOP_BLD_OFF) = Q(sBeg + (U64)stopIdx * 8);
        *(float*)(vehicle + 0x66C) = -1.0f;
        *(BYTE*)(vehicle + 0x668) = 1;
        const BYTE* heliCode = g_exeBase + RVA_HELI_REROUTE;
        if (cat == 10 && *(const int*)(vehicle + VEH_HELI_FLIGHT_STATE_OFF) == 3 && heliCode[0] != 0) {
            typedef void (*HeliRerouteFn)(U64 veh);
            ((HeliRerouteFn)heliCode)(vehicle);
        }
    }
}

static void ReleaseVehicleNow(U64 vehicle)
{
    if (!vehicle) return;
    U64 vType = Q(vehicle + VEH_TYPE_PTR_OFFSET);
    int cat = vType ? *(const int*)(vType + VEH_TYPE_CATEGORY_OFFSET) : 0;
    if (cat == 7) {
        *(U64*)(vehicle + VEH_CUR_BLD_OFFSET) = 0;
        return;
    }
    if (cat == 6) *(BYTE*)(vehicle + VEH_CABLEWAY_START_FLAG_OFF) = 1;
    const BYTE* relCode = g_exeBase + RVA_VEH_RELEASE;
    if (relCode[0] != 0) {
        typedef void (*ReleaseVehFn)(U64 veh);
        ((ReleaseVehFn)relCode)(vehicle);
    }
}

void GameCalls_AddBorderStopForTest(unsigned long long world, unsigned long long vehicle,
                                    unsigned long long borderBld, int insertIdx)
{
    AddBorderStopNow(world, vehicle, borderBld, insertIdx);
}

void GameCalls_DeleteStopForTest(unsigned long long world, unsigned long long vehicle, int stopIdx)
{
    DeleteStopNow(world, vehicle, stopIdx);
}

void GameCalls_ChangeCurrentStopForTest(unsigned long long vehicle, int stopIdx)
{
    ChangeCurrentStopNow(vehicle, stopIdx);
}

void GameCalls_ReleaseVehicleForTest(unsigned long long vehicle)
{
    ReleaseVehicleNow(vehicle);
}

static bool ObjectRef(U64 object, unsigned char& kind, RouteRef& r)
{
    if (Ref_Vehicle(object, r)) kind = OBJ_VEHICLE;
    else if (Ref_Building(object, r)) kind = OBJ_BUILDING;
    else if (Ref_Line(object, r)) kind = OBJ_LINE;
    else return false;
    return true;
}

static U64 ObjectAt(unsigned char kind, const RouteRef& r)
{
    switch (kind) {
    case OBJ_VEHICLE: return Ref_VehicleAt(r);
    case OBJ_BUILDING: return Ref_BuildingAt(r);
    case OBJ_LINE: return Ref_LineAt(r);
    }
    return 0;
}

// The arguments as identities; nullptr, or why they cannot travel.
static const char* Capture(unsigned index, const U64* a, GameCallMsg& m)
{
    const GameCallSite& s = kSites[index];
    U64 world = (U64)World();
    memset(&m, 0, sizeof(m));
    m.index = index;
    m.target = s.target;
    for (int j = 0; j < MAX_ARGS; j++) m.refs[j] = kNoRef;
    for (int j = 0; s.schema[j]; j++) {
        switch (s.schema[j]) {
        case 'x': break;
        case 'W': if (a[j] != world) return "an argument is not the world"; break;
        case 'M': if (a[j] != Q(world + s.worldPointer)) return "an argument is not the world's object"; break;
        case 'V':
            if (!Ref_Vehicle(a[j], m.refs[j])) return "a vehicle is not in the world's list";
            m.kinds[j] = OBJ_VEHICLE;
            break;
        case 'B':
            if (!Ref_Building(a[j], m.refs[j])) return "a building is not in the world's list";
            m.kinds[j] = OBJ_BUILDING;
            break;
        case 'L':
            if (!Ref_Line(a[j], m.refs[j])) return "a line is not in the lines manager";
            m.kinds[j] = OBJ_LINE;
            break;
        case 'o':
            if (!a[j]) break;
            // fall through
        case 'O':
            if (!ObjectRef(a[j], m.kinds[j], m.refs[j])) return "an object is not in the world's lists";
            break;
        case 'b': m.values[j] = (unsigned)(a[j] & 0xff); break;
        case 'I': case 'F': m.values[j] = (unsigned)a[j]; break;
        default: return "unknown argument kind";
        }
    }
    if (s.special == CALL_SPACE_LAUNCH && IsPointerLikeX64(a[0])) {
        U64 curBld = 0;
        if (SafeReadPod((const U64*)(a[0] + VEH_CUR_BLD_OFFSET), &curBld) && IsPointerLikeX64(curBld)) {
            uint32_t padOrbitType = 0;
            uint32_t padOrbitParams[4] = {};
            if (SafeReadPod((const uint32_t*)(curBld + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF), &padOrbitType) &&
                SafeMemcpyPod(padOrbitParams, (const void*)(curBld + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF),
                              sizeof(padOrbitParams))) {
                m.values[0] = 1u;
                m.values[2] = padOrbitType;
                m.values[3] = padOrbitParams[0];
                m.values[4] = padOrbitParams[1];
                m.values[5] = padOrbitParams[2];
                m.values[6] = padOrbitParams[3];
            }
        }
    }
    return nullptr;
}

static const char* Rebuild(const GameCallMsg& m, U64* a)
{
    const GameCallSite& s = kSites[m.index];
    U64 world = (U64)World();
    for (int j = 0; j < MAX_ARGS; j++) a[j] = 0;
    for (int j = 0; s.schema[j]; j++) {
        switch (s.schema[j]) {
        case 'W': a[j] = world; break;
        case 'M': a[j] = Q(world + s.worldPointer); break;
        case 'V': case 'B': case 'L': case 'O': case 'o':
            if (m.kinds[j] == OBJ_NONE) {
                if (s.schema[j] != 'o') return "an object is missing";
                break;
            }
            if (!(a[j] = ObjectAt(m.kinds[j], m.refs[j]))) return "an object is gone";
            break;
        case 'b': a[j] = m.values[j] & 0xff; break;
        case 'I': case 'F': a[j] = m.values[j]; break;
        }
    }
    if (s.special == CALL_SPACE_LAUNCH && m.values[0] == 1u) {
        a[2] = (1ull << 32) | (U64)m.values[2];
        a[3] = (U64)m.values[3];
        a[4] = (U64)m.values[4];
        a[5] = (U64)m.values[5];
        a[6] = (U64)m.values[6];
    }
    return nullptr;
}

static bool g_skipDepotRowCouple = false;
static volatile LONG g_borderStopBadWinLogs = 0;

bool GameCalls_IsDepotRowSelfDrop(unsigned long long dragged, unsigned long long hoveredResolved,
                                  unsigned long long hoveredRaw, unsigned long long rowHead)
{
    if (!dragged) return false;
    if (dragged == hoveredResolved || dragged == hoveredRaw || dragged == rowHead) return true;
    U64 parent = 0;
    if (IsPointerLikeX64(hoveredResolved) &&
        SafeReadPod((const U64*)(hoveredResolved + VEH_PARENT_PTR_OFFSET), &parent) &&
        parent == dragged) {
        return true;
    }
    if (IsPointerLikeX64(hoveredRaw) &&
        SafeReadPod((const U64*)(hoveredRaw + VEH_PARENT_PTR_OFFSET), &parent) &&
        parent == dragged) {
        return true;
    }
    return false;
}

static bool IsReturnSkipSite(int special)
{
    return special == CALL_INVITE_CITIZENS || special == CALL_ADD_BORDER_STOP || special == CALL_DELETE_STOP;
}

static bool IsCommandSpecialSite(int special)
{
    return special == CALL_PLAIN || special == CALL_DELETE_LINE || special == CALL_DRAG ||
           special == CALL_INVITE_CITIZENS || special == CALL_DEPOT_ROW_UNCOUPLE ||
           special == CALL_DEPOT_ROW_COUPLE || special == CALL_ADD_BORDER_STOP ||
           special == CALL_DELETE_STOP || special == CALL_CHANGE_STOP || special == CALL_RELEASE_VEHICLE ||
           special == CALL_DENOMINATION || special == CALL_DETACH_PERSONAL_CAR ||
           special == CALL_WASTE_CONTAINER || special == CALL_SET_FOR_BIO ||
           special == CALL_FIRE_DISPATCH || special == CALL_DISCARD_VEH_CARGO ||
           special == CALL_EMPTY_STORAGE || special == CALL_CANCEL_CRIME_ASSIGN ||
           special == CALL_DO_FIND_CONNECTIONS || special == CALL_SPACE_LAUNCH ||
           special == CALL_SPACE_ORBIT_ATTACH || special == CALL_SPACE_ORBIT_DETACH;
}

static bool IsVehicleToggleStateSafe(U64 veh)
{
    if (!IsPointerLikeX64(veh)) return false;
    U64 cur600 = 0;
    if (!SafeReadPod((const U64*)(veh + 0x600u), &cur600)) return false;
    if (cur600 != 0) return true;
    unsigned char f5fd = 0;
    U64 p530 = 0;
    if (SafeReadPod((const unsigned char*)(veh + 0x5FDu), &f5fd) && f5fd == 1 &&
        SafeReadPod((const U64*)(veh + 0x530u), &p530) && p530 != 0) {
        return true;
    }
    U64 vec638 = 0, vec680Begin = 0, vec680End = 0;
    return SafeReadPod((const U64*)(veh + 0x638u), &vec638) && IsPointerLikeX64(vec638) &&
           SafeReadPod((const U64*)(veh + 0x680u), &vec680Begin) &&
           SafeReadPod((const U64*)(veh + 0x688u), &vec680End) &&
           vec680End > vec680Begin;
}

static void RestoreMechToBuildingInventory(U64 mech, U64 carrier)
{
    if (!mech || !carrier) return;
    *(U64*)(mech + VEH_LINK_PTR_OFFSET) = 0;
    U64 wpBld = *(U64*)(carrier + VEH_WORKPLACE_BLD_OFFSET);
    U64 depBld = *(U64*)(carrier + VEH_DEPOT_PTR_OFFSET);
    U64 homeBld = wpBld ? wpBld : depBld;
    if (!homeBld) return;
    if (*(U64*)(mech + VEH_WORKPLACE_BLD_OFFSET) == 0 && *(U64*)(mech + VEH_DEPOT_PTR_OFFSET) == 0) {
        if (wpBld) *(U64*)(mech + VEH_WORKPLACE_BLD_OFFSET) = wpBld;
        else *(U64*)(mech + VEH_DEPOT_PTR_OFFSET) = depBld;
    }
    U64 b = *(U64*)(homeBld + BLD_VEHICLES_BEGIN_OFFSET);
    U64 e = *(U64*)(homeBld + BLD_VEHICLES_END_OFFSET);
    U64 cap = *(U64*)(homeBld + BLD_VEHICLES_END_OFFSET + 8);
    for (U64 p = b; p && p + 8 <= e; p += 8) {
        if (*(U64*)p == mech) return;
    }
    if (b && e >= b && e + 8 <= cap) {
        *(U64*)e = mech;
        *(U64*)(homeBld + BLD_VEHICLES_END_OFFSET) = e + 8;
    } else if (g_exeBase && g_exeBase[RVA_VEC_PTR_PUSH_BACK] != 0) {
        ((void (*)(U64, const U64*))(g_exeBase + RVA_VEC_PTR_PUSH_BACK))(homeBld + BLD_VEHICLES_BEGIN_OFFSET, &mech);
    }
}

static bool IsOrphanedCarriedMechanism(U64 carrier, U64 mech)
{
    if (!IsPointerLikeX64(carrier) || !IsPointerLikeX64(mech)) return false;
    return *(U64*)(carrier + VEH_WORKPLACE_BLD_OFFSET) != 0 &&
           *(U64*)(mech + VEH_LINK_PTR_OFFSET) == carrier &&
           *(U64*)(mech + VEH_WORKPLACE_BLD_OFFSET) == 0 &&
           *(U64*)(mech + VEH_DEPOT_PTR_OFFSET) == 0;
}

static void DetachSingleMechFromCarrier(U64 carrier, U64 mech)
{
    if (!IsPointerLikeX64(carrier) || !IsPointerLikeX64(mech)) return;
    U64 b = *(U64*)(carrier + VEH_CARRIED_BEGIN_OFFSET);
    U64 e = *(U64*)(carrier + VEH_CARRIED_END_OFFSET);
    bool found = false;
    if (IsPointerLikeX64(b) && e > b && (e - b) <= 64 * 8) {
        U64 writePtr = b;
        for (U64 p = b; p + 8 <= e; p += 8) {
            U64 cur = *(U64*)p;
            if (cur == mech) {
                found = true;
            } else {
                *(U64*)writePtr = cur;
                writePtr += 8;
            }
        }
        if (found && IsOrphanedCarriedMechanism(carrier, mech)) {
            *(U64*)(carrier + VEH_CARRIED_END_OFFSET) = writePtr;
        }
    }
    if (found && IsOrphanedCarriedMechanism(carrier, mech)) {
        RestoreMechToBuildingInventory(mech, carrier);
    }
}

static void RecoverOrphanedCarrierMechanisms(U64 veh)
{
    if (!IsPointerLikeX64(veh)) return;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 carrier = *(U64*)(veh + VEH_LINK_PTR_OFFSET);
        if (carrier) {
            DetachSingleMechFromCarrier(carrier, veh);
        }
        U64 b = *(U64*)(veh + VEH_CARRIED_BEGIN_OFFSET);
        U64 e = *(U64*)(veh + VEH_CARRIED_END_OFFSET);
        if (IsPointerLikeX64(b) && e > b && (e - b) <= 64 * 8) {
            U64 count = (e - b) / 8;
            U64 mechs[64] = {};
            U64 recoveredCount = 0;
            U64 writePtr = b;
            for (U64 i = 0; i < count; i++) {
                U64 cur = *(U64*)(b + i * 8);
                if (IsOrphanedCarriedMechanism(veh, cur)) {
                    mechs[recoveredCount++] = cur;
                } else {
                    *(U64*)writePtr = cur;
                    writePtr += 8;
                }
            }
            if (recoveredCount > 0) {
                *(U64*)(veh + VEH_CARRIED_END_OFFSET) = writePtr;
                for (U64 i = 0; i < recoveredCount; i++) {
                    RestoreMechToBuildingInventory(mechs[i], veh);
                }
            }
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[GAME_CALL] carrier_recover_seh veh=%llX SEH fault 0x%08lX",
                       (unsigned long long)veh, (unsigned long)faultCode);
    }
}

void GameCalls_RecoverOrphanedCarrierMechanismsForTest(unsigned long long vehicle)
{
    RecoverOrphanedCarrierMechanisms(vehicle);
}

static bool IsCarrierRecoverySite(unsigned site, unsigned target, const char* schema)
{
    if (target == SEND_TO_DEPOT || target == 0x41EC10) return true;
    return target == 0x4BDF90 && site == 0x82736a && schema && schema[2] == 'V';
}

bool GameCalls_ShouldRecoverCarrierForSiteForTest(unsigned callAt, unsigned target, const char* schema)
{
    return IsCarrierRecoverySite(callAt, target, schema);
}

static U64 ExtractCarrierRecoveryVehicle(const GameCallSite& s, const U64* a)
{
    if (!IsCarrierRecoverySite(s.site, s.target, s.schema)) return 0;
    if (s.target == SEND_TO_DEPOT || s.target == 0x41EC10) return a[1];
    if (s.target == 0x4BDF90) return a[2];
    return 0;
}

static const unsigned long long kDenominationCooldownTicks = 150ULL;
static bool g_hasDenominationStep = false;
static unsigned long long g_lastDenominationStep = 0;

typedef unsigned char (__fastcall* SpaceHasReentryFn)(U64 veh);
typedef void (__fastcall* SpaceVehMutatorFn)(U64 veh);
static SpaceHasReentryFn g_testSpaceHasReentryFn = nullptr;
static SpaceVehMutatorFn g_testSpaceSetupReentryFn = nullptr;
static SpaceVehMutatorFn g_testSpaceSetupDeorbitFn = nullptr;
static bool g_lastSpaceActionStationError = false;

void GameCalls_ResetSessionState()
{
    g_hasDenominationStep = false;
    g_lastDenominationStep = 0;
    g_skipDepotRowCouple = false;
    InterlockedExchange(&g_borderStopBadWinLogs, 0);
    g_testSpaceHasReentryFn = nullptr;
    g_testSpaceSetupReentryFn = nullptr;
    g_testSpaceSetupDeorbitFn = nullptr;
    g_lastSpaceActionStationError = false;
}

bool GameCalls_IsDenominationCommand(const void* data, size_t size)
{
    if (!data || size != sizeof(GameCallMsg)) return false;
    GameCallMsg m;
    memcpy(&m, data, sizeof(m));
    return m.target == FN_CURRENCY_DENOMINATION_RVA && m.index < SITE_COUNT &&
           kSites[m.index].special == CALL_DENOMINATION;
}

static void ExecuteDenominationNow(const GameCallSite& s, const U64* a)
{
    BYTE* world = (BYTE*)a[0];
    const unsigned long long curStep = Determinism_StepCount();
    if (g_hasDenominationStep && curStep >= g_lastDenominationStep &&
        (curStep - g_lastDenominationStep) < kDenominationCooldownTicks) {
        Logf("republicmp  GAME CALL: skipping duplicate denomination within cooldown (%llu < %llu)",
             curStep - g_lastDenominationStep, kDenominationCooldownTicks);
        TwoStates_CloseDenominationPopups(world);
        return;
    }
    g_hasDenominationStep = true;
    g_lastDenominationStep = curStep;
    if (g_exeBase && g_exeBase[s.target] != 0) {
        CallSite(s, a);
    }
    TwoStates_ApplyDenomination(world);
}

static void DetachPersonalCarNow(U64 world, U64 veh)
{
    if (!world || !IsPointerLikeX64(veh)) return;
    U64 citizen = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_OWNER_CITIZEN_OFFSET), &citizen) || !IsPointerLikeX64(citizen)) return;
    U64 linkedVeh = 0;
    if (!SafeReadPod((const U64*)(citizen + CIT_PERSONAL_CAR_OFFSET), &linkedVeh) || linkedVeh != veh) return;
    if (g_exeBase && g_exeBase[RVA_DETACH_PERSONAL_CAR] != 0) {
        typedef void (*DetachCarFn)(U64 world, U64 citizen);
        ((DetachCarFn)(g_exeBase + RVA_DETACH_PERSONAL_CAR))(world, citizen);
    }
}

static bool ReadBuildingStorageRange(U64 bld, U64& outBeg, U64& outCount)
{
    outBeg = 0;
    outCount = 0;
    if (!IsPointerLikeX64(bld)) return false;
    U64 v[2] = {};
    if (!SafeMemcpyPod(v, (const void*)(bld + BLD_STORAGE_OFFSET), sizeof(v))) return false;
    if (!IsPointerLikeX64(v[0]) || v[1] <= v[0] || (v[1] - v[0]) % BLD_STORAGE_SLOT_SIZE != 0) return false;
    const U64 count = (v[1] - v[0]) / BLD_STORAGE_SLOT_SIZE;
    if (count == 0 || count > 64) return false;
    outBeg = v[0];
    outCount = count;
    return true;
}

static bool FindSlotIndexInBuilding(U64 bld, U64 slotPtr, unsigned& outIdx)
{
    outIdx = 0;
    U64 beg = 0, count = 0;
    if (!IsPointerLikeX64(slotPtr) || !ReadBuildingStorageRange(bld, beg, count)) return false;
    const U64 end = beg + count * (U64)BLD_STORAGE_SLOT_SIZE;
    if (slotPtr < beg || slotPtr >= end || (slotPtr - beg) % BLD_STORAGE_SLOT_SIZE != 0) return false;
    outIdx = (unsigned)((slotPtr - beg) / BLD_STORAGE_SLOT_SIZE);
    return true;
}

template <typename Pred>
static U64 FindWorldBuilding(Pred pred)
{
    if (!g_exeBase) return 0;
    const unsigned kVecRvas[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
    for (unsigned vecRva : kVecRvas) {
        U64 v[2] = {};
        if (!SafeMemcpyPod(v, g_exeBase + vecRva, sizeof(v)) || !IsPointerLikeX64(v[0]) || v[1] <= v[0]) continue;
        const U64 n = (v[1] - v[0]) / sizeof(U64);
        const U64 limit = n < 16384u ? n : 16384u;
        for (U64 i = 0; i < limit; ++i) {
            U64 b = 0;
            if (!SafeReadPod((const void*)(v[0] + i * sizeof(U64)), &b)) continue;
            if (pred(b)) return b;
        }
    }
    return 0;
}

static bool ReadVectorByteRange(U64 vecAddr, size_t stride, U64 outVec[2], U64& outCount)
{
    outVec[0] = 0;
    outVec[1] = 0;
    outCount = 0;
    if (!stride || !SafeMemcpyPod(outVec, (const void*)vecAddr, 2u * sizeof(U64))) return false;
    if (!IsPointerLikeX64(outVec[0]) || outVec[1] <= outVec[0]) return false;
    const U64 diff = outVec[1] - outVec[0];
    if ((diff % stride) != 0) return false;
    outCount = diff / stride;
    return true;
}

static bool ReadPtrVectorRange(U64 vecAddr, U64 outVec[2], U64& outCount)
{
    return ReadVectorByteRange(vecAddr, sizeof(U64), outVec, outCount);
}

static bool FindBuildingOwningSingleSlot(U64 slotPtr, U64& outBld, unsigned& outSlotIdx)
{
    outBld = 0;
    outSlotIdx = 0;
    if (!g_exeBase || !IsPointerLikeX64(slotPtr)) return false;
    U64 activeBld = 0;
    if (SafeReadPod(World() + WORLD_ACTIVE_WINDOW_BLD_OFF, &activeBld) &&
        FindSlotIndexInBuilding(activeBld, slotPtr, outSlotIdx)) {
        outBld = activeBld;
        return true;
    }
    const U64 matched = FindWorldBuilding([&](U64 b) {
        return FindSlotIndexInBuilding(b, slotPtr, outSlotIdx);
    });
    if (!matched) return false;
    outBld = matched;
    return true;
}

static bool FindBuildingOwningSlots(U64 srcSlot, U64 dstSlot, U64& outBld, unsigned& outSrcIdx, unsigned& outDstIdx)
{
    outBld = 0;
    outSrcIdx = 0;
    outDstIdx = 0;
    if (!g_exeBase || !IsPointerLikeX64(srcSlot) || !IsPointerLikeX64(dstSlot) || srcSlot == dstSlot) return false;
    U64 bld = 0;
    unsigned srcIdx = 0;
    unsigned dstIdx = 0;
    if (!FindBuildingOwningSingleSlot(srcSlot, bld, srcIdx) ||
        !FindSlotIndexInBuilding(bld, dstSlot, dstIdx)) {
        return false;
    }
    outBld = bld;
    outSrcIdx = srcIdx;
    outDstIdx = dstIdx;
    return true;
}

static U64 FindBuildingByFireObj(U64 fireObj)
{
    if (!g_exeBase || !IsPointerLikeX64(fireObj)) return 0;
    return FindWorldBuilding([fireObj](U64 b) {
        U64 fo = 0;
        return IsPointerLikeX64(b) &&
               SafeReadPod((const U64*)(b + BLD_FIRE_OBJ_OFFSET), &fo) &&
               fo == fireObj;
    });
}

static U64 ResolveBuildingSlotPtr(U64 bld, unsigned slotIdx)
{
    U64 beg = 0, count = 0;
    if (!ReadBuildingStorageRange(bld, beg, count) || (U64)slotIdx >= count) return 0;
    return beg + (U64)slotIdx * (U64)BLD_STORAGE_SLOT_SIZE;
}

static void ExecuteWasteContainerNow(const GameCallSite& s, const U64* a, U64& r)
{
    U64 slotPtr = ResolveBuildingSlotPtr(a[1], (unsigned)a[2]);
    if (!slotPtr) return;
    U64 callArgs[MAX_ARGS] = { a[0], a[1], slotPtr, a[3], a[4], a[5], a[6] };
    if (g_exeBase && g_exeBase[s.target] != 0) {
        r = CallSite(s, callArgs);
    }
}

static void ExecuteSetForBioNow(const GameCallSite& s, const U64* a, U64& r)
{
    const U64 bld = a[0];
    const float maxReq = AsFloat(a[3]);
    if (!IsPointerLikeX64(bld) || !isfinite(maxReq) || maxReq <= 0.0f || maxReq >= 1.0e7f) return;
    const U64 srcSlot = ResolveBuildingSlotPtr(bld, (unsigned)a[1]);
    const U64 dstSlot = ResolveBuildingSlotPtr(bld, (unsigned)a[2]);
    if (!srcSlot || !dstSlot || srcSlot == dstSlot) return;
    if (!g_exeBase || g_exeBase[s.target] == 0) return;
    typedef float (*SetForBioFn)(U64 unused, U64 src, U64 dst, float maxReqArg);
    const float moved = ((SetForBioFn)(g_exeBase + s.target))(0, srcSlot, dstSlot, maxReq);
    unsigned bits = 0;
    memcpy(&bits, &moved, 4);
    r = (U64)bits;
    if (s.site == SITE_SET_FOR_BIO_RES_WIN_RVA && isfinite(moved) && moved > 0.0f) {
        float scale = 60.0f;
        float romScale = 0.0f;
        if (SafeReadPod(g_exeBase + FLT_BIO_SCALE_130C_RVA, &romScale) &&
            isfinite(romScale) && romScale > 0.0f) {
            scale = romScale;
        }
        *(float*)(bld + BLD_BIO_TRANSFER_LOG0_OFFSET) += moved;
        *(float*)(bld + BLD_BIO_TRANSFER_LOG1_OFFSET) += moved * scale;
    }
}

static void ExecuteFireDispatchNow(const GameCallSite& s, const U64* a)
{
    U64 fireObj = 0;
    if (!IsPointerLikeX64(a[1]) || !IsPointerLikeX64(a[2])) return;
    if (!SafeReadPod((const U64*)(a[1] + BLD_FIRE_OBJ_OFFSET), &fireObj) || !IsPointerLikeX64(fireObj)) return;
    U64 callArgs[MAX_ARGS] = { 0, fireObj, a[2], 0, 0, 0, 0 };
    if (g_exeBase && g_exeBase[s.target] != 0) {
        CallSite(s, callArgs);
    }
    if (s.site == SITE_FIRESTATION_DISPATCH_HELI_RVA) {
        SafeWritePod((BYTE*)(a[2] + VEH_BAY_ARRIVED_FLAG_OFFSET), (BYTE)0);
    }
}

static void ResetVehicleUnloadingCounters(U64 veh)
{
    if (!IsPointerLikeX64(veh)) return;
    SafeWritePod((U64*)(veh + VEH_LOAD_TIMER_55C_OFF), (U64)0);
    SafeWritePod((U64*)(veh + VEH_LOAD_TIMER_594_OFF), (U64)0);
    SafeWritePod((float*)(veh + VEH_LOAD_RATE_568_OFF), 1.0f);
    SafeWritePod((uint32_t*)(veh + VEH_LOAD_STATE_179C_OFF), (uint32_t)0);
    SafeWritePod((uint32_t*)(veh + VEH_LOAD_STATE_564_OFF), (uint32_t)0);
    SafeWritePod((uint32_t*)(veh + VEH_LOAD_STATE_1310_OFF), (uint32_t)0);
    SafeWritePod((BYTE*)(veh + VEH_LOAD_FLAG_59C_OFF), (BYTE)0);
}

static void ExecuteDiscardVehCargoNow(const GameCallSite& s, const U64* a)
{
    const U64 veh = a[0];
    if (!IsPointerLikeX64(veh)) return;
    if (g_exeBase && g_exeBase[s.target] != 0) {
        CallSite(s, a);
    }
    U64 bayTargetBld = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_BAY_TARGET_BLD_OFFSET), &bayTargetBld) || bayTargetBld == 0) {
        return;
    }
    U64 wagonsVec[2] = {};
    U64 count = 0;
    // Mirror 0x8084DC..0x8084F0 (je 0x808598): game resets unloading counters only when 0x3A0..0x3A8 is non-empty.
    if (!ReadPtrVectorRange(veh + VEH_ATTACHED_WAGONS_BEGIN_OFF, wagonsVec, count)) return;
    const U64 limit = count < 256u ? count : 256u;
    ResetVehicleUnloadingCounters(veh);
    for (U64 i = 0; i < limit; ++i) {
        U64 wagon = 0;
        if (SafeReadPod((const U64*)(wagonsVec[0] + i * sizeof(U64)), &wagon)) {
            ResetVehicleUnloadingCounters(wagon);
        }
    }
}

static bool CanDiscardStorageSlot(U64 slotPtr)
{
    if (!IsPointerLikeX64(slotPtr)) return false;
    if (g_exeBase && g_exeBase[FN_CAN_DISCARD_STORAGE_RVA] != 0) {
        typedef unsigned char (*CanDiscardStorageFn)(U64 slot);
        if ((((CanDiscardStorageFn)(g_exeBase + FN_CAN_DISCARD_STORAGE_RVA))(slotPtr) & 0xFFu) == 0) {
            return false;
        }
    }
    return true;
}

static void ExecuteEmptyStorageNow(const U64* a)
{
    const U64 slotPtr = ResolveBuildingSlotPtr(a[0], (unsigned)a[1]);
    if (!CanDiscardStorageSlot(slotPtr)) return;
    U64 vec[2] = {};
    if (!SafeMemcpyPod(vec, (const void*)slotPtr, sizeof(vec)) ||
        !IsPointerLikeX64(vec[0]) || vec[1] <= vec[0] || ((vec[1] - vec[0]) & 0xFu) != 0) {
        return;
    }
    const U64 count = (vec[1] - vec[0]) / 16u;
    const U64 limit = count < 256u ? count : 256u;
    for (U64 i = 0; i < limit; ++i) {
        SafeWritePod((uint32_t*)(vec[0] + i * 16u + 8u), (uint32_t)0);
    }
}

static bool ComputeCrimeCaseCheck(U64 crimeCase, unsigned& outCheck)
{
    outCheck = 0;
    if (!IsPointerLikeX64(crimeCase)) return false;
    int32_t status = 0;
    int32_t crimeType = 0;
    U64 crimeBld = 0;
    if (!SafeReadPod((const int32_t*)(crimeCase + CASE_STATUS_OFF), &status) ||
        !SafeReadPod((const int32_t*)(crimeCase + CASE_TYPE_OFF), &crimeType) ||
        !SafeReadPod((const U64*)(crimeCase + CASE_BLD_OFF), &crimeBld)) {
        return false;
    }
    uint32_t crimeBldId = 0;
    if (crimeBld != 0) {
        if (!IsPointerLikeX64(crimeBld) ||
            !SafeReadPod((const uint32_t*)crimeBld, &crimeBldId)) {
            return false;
        }
    }
    outCheck = ((unsigned)crimeType & 0xFFu) |
               (((unsigned)status & 0xFFu) << 8) |
               ((crimeBldId & 0xFFFFu) << 16);
    return true;
}

static void IncrementCrimeTypeStat(U64 baseAddr, int32_t crimeType, unsigned off0, unsigned off2, unsigned off3)
{
    unsigned off = 0;
    if (crimeType == 2) off = off2;
    else if (crimeType == 3) off = off3;
    else if (crimeType == 0) off = off0;
    else return;
    uint32_t val = 0;
    if (SafeReadPod((const uint32_t*)(baseAddr + off), &val)) {
        SafeWritePod((uint32_t*)(baseAddr + off), val + 1u);
    }
}

static void ExecuteCancelCrimeAssignNow(const U64* a)
{
    const U64 world = a[0];
    const U64 caseIdx = a[2];
    const U64 windowBld = a[3];
    const unsigned expectedCheck = (unsigned)a[4];
    if (world != (U64)World() || !IsPointerLikeX64(windowBld)) return;

    U64 casesVec[2] = {};
    U64 count = 0;
    if (!ReadPtrVectorRange(world + WORLD_CRIME_CASES_BEGIN_OFF, casesVec, count) ||
        caseIdx >= count || caseIdx >= 65536u) {
        return;
    }

    U64 crimeCase = 0;
    unsigned actualCheck = 0;
    if (!SafeReadPod((const U64*)(casesVec[0] + caseIdx * sizeof(U64)), &crimeCase) ||
        !ComputeCrimeCaseCheck(crimeCase, actualCheck) || actualCheck != expectedCheck) {
        return;
    }

    int32_t status = 0;
    int32_t crimeType = 0;
    U64 crimeBld = 0;
    if (!SafeReadPod((const int32_t*)(crimeCase + CASE_STATUS_OFF), &status) ||
        !SafeReadPod((const int32_t*)(crimeCase + CASE_TYPE_OFF), &crimeType) ||
        !SafeReadPod((const U64*)(crimeCase + CASE_BLD_OFF), &crimeBld)) {
        return;
    }

    if (IsPointerLikeX64(crimeBld)) {
        U64 region = 0;
        U64 cityStats = 0;
        if (SafeReadPod((const U64*)(crimeBld + BLD_CITY_REGION_PTR_OFF), &region) && IsPointerLikeX64(region) &&
            SafeReadPod((const U64*)(region + REGION_CITY_STATS_PTR_OFF), &cityStats) && IsPointerLikeX64(cityStats)) {
            IncrementCrimeTypeStat(cityStats, crimeType, CITY_STATS_CRIME0_OFF, CITY_STATS_CRIME2_OFF, CITY_STATS_CRIME3_OFF);
        }
    }
    IncrementCrimeTypeStat(world, crimeType, WORLD_CRIME_EXPIRED_STAT0_OFF, WORLD_CRIME_EXPIRED_STAT2_OFF, WORLD_CRIME_EXPIRED_STAT3_OFF);

    if (g_exeBase && g_exeBase[RVA_CRIME_EXPIRE_CASE] != 0) {
        typedef void (*CrimeExpireFn)(U64 w, U64 cc, float zero);
        ((CrimeExpireFn)(g_exeBase + RVA_CRIME_EXPIRE_CASE))(world, crimeCase, 0.0f);
    }
    if (g_exeBase && g_exeBase[FN_CRIME_DELETE_CASE_RVA] != 0) {
        typedef void (*CrimeDeleteFn)(U64 w, U64 cc);
        ((CrimeDeleteFn)(g_exeBase + FN_CRIME_DELETE_CASE_RVA))(world, crimeCase);
    }
    if (status >= 3 && status <= 12) {
        const U64 counterOff = BLD_CRIME_CANCEL_COUNTERS_OFF + (U64)(status - 3) * 4u;
        uint16_t cnt = 0;
        if (SafeReadPod((const uint16_t*)(windowBld + counterOff), &cnt)) {
            SafeWritePod((uint16_t*)(windowBld + counterOff), (uint16_t)(cnt + 1u));
        }
    }
}

static void ClearExistingDoConnections(U64 doBld)
{
    U64 connVec[2] = {};
    U64 count = 0;
    if (ReadPtrVectorRange(doBld + BLD_DO_CONNECTIONS_BEGIN_OFF, connVec, count) &&
        g_exeBase && g_exeBase[FN_DO_REMOVE_LINK_RVA] != 0) {
        typedef void (*DoRemoveLinkFn)(U64 unused, U64 doBuilding, U64 targetBuilding);
        const auto removeFn = (DoRemoveLinkFn)(g_exeBase + FN_DO_REMOVE_LINK_RVA);
        const U64 limit = count < 256u ? count : 256u;
        for (U64 i = 0; i < limit; ++i) {
            U64 entry = 0;
            U64 targetBld = 0;
            if (SafeReadPod((const U64*)(connVec[0] + i * sizeof(U64)), &entry) && IsPointerLikeX64(entry) &&
                SafeReadPod((const U64*)(entry + 8u), &targetBld) && IsPointerLikeX64(targetBld)) {
                removeFn(0, doBld, targetBld);
            }
        }
    }
    U64 begPtr = 0;
    if (SafeReadPod((const U64*)(doBld + BLD_DO_CONNECTIONS_BEGIN_OFF), &begPtr) &&
        (begPtr == 0 || IsPointerLikeX64(begPtr))) {
        SafeWritePod((U64*)(doBld + BLD_DO_CONNECTIONS_END_OFF), begPtr);
    }
}

static void SeedDoPathfinderStarts(U64 doBld, BYTE* pf)
{
    if (!g_exeBase || g_exeBase[FN_PF_ADD_START_RVA] == 0) return;
    U64 vehVec[2] = {};
    if (!SafeMemcpyPod(vehVec, (const void*)(doBld + BLD_DO_VEH_ENTRIES_BEGIN_OFF), sizeof(vehVec)) ||
        !IsPointerLikeX64(vehVec[0]) || vehVec[1] <= vehVec[0] ||
        ((vehVec[1] - vehVec[0]) % BLD_DO_VEH_ENTRY_STRIDE) != 0) {
        return;
    }
    float negOne = -1.0f;
    float romNegOne = 0.0f;
    if (SafeReadPod(g_exeBase + FLT_NEG_ONE_RVA, &romNegOne) && isfinite(romNegOne) && romNegOne < 0.0f) {
        negOne = romNegOne;
    }
    typedef void (*PfAddStartFn)(void* pfPtr, U64 nodePtr, float startCost, int zeroFlag, float maxCost);
    const auto addStartFn = (PfAddStartFn)(g_exeBase + FN_PF_ADD_START_RVA);
    const U64 count = (vehVec[1] - vehVec[0]) / BLD_DO_VEH_ENTRY_STRIDE;
    const U64 limit = count < 256u ? count : 256u;
    for (U64 i = 0; i < limit; ++i) {
        const U64 entryAddr = vehVec[0] + i * BLD_DO_VEH_ENTRY_STRIDE;
        int32_t entryKind = 0;
        U64 nodePtr = 0;
        if (SafeReadPod((const int32_t*)entryAddr, &entryKind) && entryKind == 3 &&
            SafeReadPod((const U64*)(entryAddr + 0x30), &nodePtr) && IsPointerLikeX64(nodePtr)) {
            addStartFn(pf, nodePtr, 0.0f, 0, negOne);
        }
    }
}

static U64 ResolveDoResultTargetBuilding(U64 res)
{
    U64 pathBld = 0;
    U64 bldType = 0;
    int32_t bldCat = 0;
    if (!IsPointerLikeX64(res) ||
        !SafeReadPod((const U64*)(res + 0x40), &pathBld) || !IsPointerLikeX64(pathBld) ||
        !SafeReadPod((const U64*)(pathBld + BLD_TYPE_OFFSET), &bldType) || !IsPointerLikeX64(bldType) ||
        !SafeReadPod((const int32_t*)(bldType + 0x368), &bldCat) || bldCat == 0x2D) {
        return 0;
    }
    U64 nodesVec[2] = {};
    U64 count = 0;
    if (!ReadPtrVectorRange(res, nodesVec, count)) return 0;
    U64 lastNode = 0;
    U64 bldListPtr = 0;
    U64 resolvedBld = 0;
    if (!SafeReadPod((const void*)(nodesVec[1] - sizeof(U64)), &lastNode) || !IsPointerLikeX64(lastNode) ||
        !SafeReadPod((const U64*)(lastNode + 0x70), &bldListPtr) || !IsPointerLikeX64(bldListPtr) ||
        !SafeReadPod((const U64*)bldListPtr, &resolvedBld) || !IsPointerLikeX64(resolvedBld)) {
        return 0;
    }
    return resolvedBld;
}

static void InitDoConnectionCfg(BYTE* cfg)
{
    cfg[0x00] = 1;
    cfg[0xC8] = 1;
    *(float*)(cfg + 0x04) = 1.0f;
    *(U64*)(cfg + 0x10) = *(const U64*)(cfg + 0x08);
    *(float*)(cfg + 0xCC) = 1.0f;
    *(U64*)(cfg + 0xD8) = *(const U64*)(cfg + 0xD0);
    *(U64*)(cfg + 0x190) = 0;
    *(U64*)(cfg + 0x20) = 0;
    cfg[0x28] = 1;
    *(U64*)(cfg + 0xE8) = 0;
    cfg[0xF0] = 1;
}

static bool AttachSingleDoConnection(U64 doBld, U64 res)
{
    const U64 targetBld = ResolveDoResultTargetBuilding(res);
    if (!targetBld) return false;
    typedef void* (*OpNewFn)(size_t bytes);
    typedef void (*VecPushFn)(void* vec, void** elem);
    typedef void* (*CfgCtorFn)(void* cfg);
    const auto opNew = (OpNewFn)(g_exeBase + FN_GAME_OP_NEW_RVA);
    const auto vecPush = (VecPushFn)(g_exeBase + FN_DO_VEC_PUSH_RVA);
    const auto cfgCtor = (CfgCtorFn)(g_exeBase + FN_DO_CFG_CTOR_RVA);

    void* rawCfg = opNew(0x198u);
    if (!rawCfg) return false;
    memset(rawCfg, 0, 0x198u);
    BYTE* cfg = (BYTE*)cfgCtor(rawCfg);
    if (!cfg) return false;
    InitDoConnectionCfg(cfg);

    BYTE* doEntry = (BYTE*)opNew(0x18u);
    if (!doEntry) return false;
    doEntry[0] = 0;
    *(U64*)(doEntry + 0x08) = targetBld;
    *(U64*)(doEntry + 0x10) = (U64)(uintptr_t)cfg;

    void* pushVal = doEntry;
    vecPush((void*)(doBld + BLD_DO_CONNECTIONS_BEGIN_OFF), &pushVal);

    SafeWritePod((BYTE*)(doBld + BLD_DO_HAS_CONN_FLAG_OFF), (BYTE)1);
    SafeWritePod((float*)(doBld + BLD_DO_TIMER_OFF), 3.0f);
    return true;
}

static void AttachDoFindConnectionResults(U64 doBld, const BYTE* pf)
{
    if (!g_exeBase || g_exeBase[FN_GAME_OP_NEW_RVA] == 0 ||
        g_exeBase[FN_DO_VEC_PUSH_RVA] == 0 || g_exeBase[FN_DO_CFG_CTOR_RVA] == 0) {
        return;
    }
    U64 resVec[2] = {};
    U64 count = 0;
    if (!ReadPtrVectorRange((U64)(uintptr_t)(pf + 0x1B0), resVec, count)) return;
    const U64 limit = count < 1024u ? count : 1024u;
    int attached = 0;
    for (U64 i = 0; i < limit; ++i) {
        U64 res = 0;
        if (!SafeReadPod((const U64*)(resVec[0] + i * sizeof(U64)), &res)) continue;
        if (AttachSingleDoConnection(doBld, res)) {
            ++attached;
            if (attached > 5) break;
        }
    }
}

static void ExecuteDoFindConnectionsNow(const U64* a)
{
    const U64 world = a[1];
    const U64 doBld = a[2];
    if (world != (U64)World() || !IsPointerLikeX64(doBld)) return;
    if (!g_exeBase || g_exeBase[FN_PF_CTOR_RVA] == 0) return;

    alignas(16) BYTE pf[0x400] = {};
    typedef void* (*PfCtorFn)(void* pfPtr);
    typedef void (*PfDtorFn)(void* pfPtr);
    ((PfCtorFn)(g_exeBase + FN_PF_CTOR_RVA))(pf);

    ClearExistingDoConnections(doBld);
    *(int32_t*)(pf + 0xB4) = 4;
    *(int32_t*)(pf + 0xB0) = 2;
    *(float*)(pf + 0x2C) = 30.0f;
    SeedDoPathfinderStarts(doBld, pf);
    if (g_exeBase[FN_PF_RUN_RVA] != 0) {
        typedef void (*PfRunFn)(void* pfPtr);
        ((PfRunFn)(g_exeBase + FN_PF_RUN_RVA))(pf);
    }
    AttachDoFindConnectionResults(doBld, pf);

    if (g_exeBase[FN_PF_DTOR_RVA] != 0) {
        ((PfDtorFn)(g_exeBase + FN_PF_DTOR_RVA))(pf);
    }
}

static bool ReadWorldOrbitCount(size_t& outCount)
{
    outCount = 0;
    if (!g_exeBase) return false;
    U64 vec[2] = {};
    if (!SafeMemcpyPod(vec, World() + WORLD_ORBITS_VEC_OFFSET, sizeof(vec))) return false;
    if (!vec[0] || !vec[1]) return vec[0] == vec[1];
    if (!IsPointerLikeX64(vec[0]) || vec[1] < vec[0] || ((vec[1] - vec[0]) % ORBIT_SLOT_STRIDE) != 0) return false;
    outCount = (size_t)((vec[1] - vec[0]) / ORBIT_SLOT_STRIDE);
    return true;
}

static bool CheckReplaySpaceVehicleOwner(U64 veh)
{
    if (!TwoStates_IsActive()) return true;
    const int cmdOwner = TwoStates_GetCommandOwner();
    if (cmdOwner != 1 && cmdOwner != 2) return true;
    int vehId = 0;
    if (!IsPointerLikeX64(veh) || !SafeReadPod((const int*)(veh + VEH_ID_OFFSET), &vehId)) return false;
    return TwoStates_GetVehicleOwner(vehId, (const BYTE*)veh) == cmdOwner;
}

struct SpaceLaunchCameraSnap {
    bool  hasCam;
    BYTE  savedCam[0xBC];
    BYTE* camMgr;
    BYTE  savedCamMgr[CAM_MGR_STRUCT_BYTES];
    BYTE* pidPtrs[CAM_MGR_PID_COUNT];
    BYTE  savedPids[CAM_MGR_PID_COUNT][CAM_MGR_PID_STRUCT_BYTES];
};

static void CaptureLaunchCameraState(SpaceLaunchCameraSnap& snap)
{
    memset(&snap, 0, sizeof(snap));
    if (!g_exeBase) return;
    snap.hasCam = SafeMemcpyPod(snap.savedCam, g_exeBase + CAMERA_RVA, sizeof(snap.savedCam));
    BYTE* camMgr = nullptr;
    if (!SafeReadPod((const BYTE* const*)(World() + WORLD_CAMERA_MGR_PTR_OFF), &camMgr) ||
        !IsPointerLikeX64((U64)(uintptr_t)camMgr)) {
        return;
    }
    if (!SafeMemcpyPod(snap.savedCamMgr, camMgr, CAM_MGR_STRUCT_BYTES)) return;
    snap.camMgr = camMgr;
    for (int i = 0; i < CAM_MGR_PID_COUNT; ++i) {
        BYTE* pid = nullptr;
        memcpy(&pid, snap.savedCamMgr + CAM_MGR_PID_PTRS_OFFSET + (size_t)i * sizeof(BYTE*), sizeof(pid));
        if (IsPointerLikeX64((U64)(uintptr_t)pid) &&
            SafeMemcpyPod(snap.savedPids[i], pid, CAM_MGR_PID_STRUCT_BYTES)) {
            snap.pidPtrs[i] = pid;
        }
    }
}

static void RestoreLaunchCameraState(const SpaceLaunchCameraSnap& snap)
{
    if (!g_exeBase) return;
    if (snap.hasCam) {
        SafeMemcpyPod(g_exeBase + CAMERA_RVA, snap.savedCam, sizeof(snap.savedCam));
    }
    if (!snap.camMgr) return;
    SafeMemcpyPod(snap.camMgr, snap.savedCamMgr, CAM_MGR_STRUCT_BYTES);
    for (int i = 0; i < CAM_MGR_PID_COUNT; ++i) {
        if (!snap.pidPtrs[i]) continue;
        BYTE* livePid = nullptr;
        if (SafeReadPod((const BYTE* const*)(snap.camMgr + CAM_MGR_PID_PTRS_OFFSET + (size_t)i * sizeof(BYTE*)), &livePid) &&
            livePid == snap.pidPtrs[i]) {
            SafeMemcpyPod(livePid, snap.savedPids[i], CAM_MGR_PID_STRUCT_BYTES);
        }
    }
}

static void CallSpaceLaunchWithOptionalCamRestore(const GameCallSite& s, const U64* callArgs, bool preserveCamera)
{
    SpaceLaunchCameraSnap camSnap = {};
    if (preserveCamera) CaptureLaunchCameraState(camSnap);
    __try {
        CallSite(s, callArgs);
    } __finally {
        if (preserveCamera) RestoreLaunchCameraState(camSnap);
    }
}

static void ExecuteSpaceLaunchNow(const GameCallSite& s, const U64* a)
{
    const U64 veh = a[0];
    const int targetOrbitIdx = (int)(unsigned)a[1];
    if (!IsPointerLikeX64(veh)) return;
    if (!CheckReplaySpaceVehicleOwner(veh)) {
        Logf("republicmp  GAME CALL: %s skipped (foreign rocket owner)", s.name);
        return;
    }
    U64 curBld = 0;
    int32_t flightState = 0;
    int32_t orbitIdx = -1;
    if (!SafeReadPod((const U64*)(veh + VEH_CUR_BLD_OFFSET), &curBld) || !IsPointerLikeX64(curBld) ||
        !SafeReadPod((const int32_t*)(veh + VEH_ROCKET_FLIGHT_STATE_OFFSET), &flightState) ||
        !SafeReadPod((const int32_t*)(veh + VEH_ORBIT_INDEX_OFFSET), &orbitIdx)) {
        Logf("republicmp  GAME CALL: %s skipped (rocket no longer on launch pad)", s.name);
        return;
    }
    if (!Ref_IsSpaceLaunchPadBuilding(curBld)) {
        Logf("republicmp  GAME CALL: %s skipped (curBld is not a space launch pad)", s.name);
        return;
    }
    const int cmdOwner = TwoStates_GetCommandOwner();
    const bool checkStateOwner = TwoStates_IsActive() && (cmdOwner == 1 || cmdOwner == 2);
    if (checkStateOwner && TwoStates_GetBuildingOwnerSlot((const BYTE*)curBld) != cmdOwner) {
        Logf("republicmp  GAME CALL: %s skipped (foreign launch pad owner)", s.name);
        return;
    }
    if (flightState != 0 || orbitIdx != -1) {
        Logf("republicmp  GAME CALL: %s skipped (rocket already launching/in orbit: state=%d, orbit=%d)",
             s.name, flightState, orbitIdx);
        return;
    }
    if (targetOrbitIdx != -1) {
        size_t orbitCount = 0;
        if (targetOrbitIdx < 0 || !ReadWorldOrbitCount(orbitCount) || (size_t)targetOrbitIdx >= orbitCount) {
            Logf("republicmp  GAME CALL: %s skipped (invalid orbit index %d)", s.name, targetOrbitIdx);
            return;
        }
        if (checkStateOwner && TwoStates_GetOrbitOwner(targetOrbitIdx) != cmdOwner) {
            Logf("republicmp  GAME CALL: %s skipped (foreign target orbit %d)", s.name, targetOrbitIdx);
            return;
        }
    }
    if ((a[2] >> 32) == 1u) {
        const uint32_t orbitType = (uint32_t)a[2];
        const uint32_t orbitParams[4] = { (uint32_t)a[3], (uint32_t)a[4], (uint32_t)a[5], (uint32_t)a[6] };
        SafeWritePod((uint32_t*)(curBld + BLD_LAUNCH_PAD_ORBIT_TYPE_OFF), orbitType);
        SafeMemcpyPod((void*)(curBld + BLD_LAUNCH_PAD_ORBIT_PARAMS_BEGIN_OFF), orbitParams, sizeof(orbitParams));
    }
    if (!g_exeBase || g_exeBase[s.target] == 0) return;

    const int pinOwner = checkStateOwner
        ? cmdOwner
        : (TwoStates_IsActive() ? TwoStates_GetBuildingOwnerSlot((const BYTE*)curBld) : TwoStates_LocalState());
    int32_t vehId = 0;
    if (TwoStates_IsActive() && SafeReadPod((const int32_t*)(veh + VEH_ID_OFFSET), &vehId) && vehId >= 0) {
        TwoStates_RegisterVehicleOwner(vehId, pinOwner);
    }
    size_t orbitCountBefore = 0;
    ReadWorldOrbitCount(orbitCountBefore);

    const bool preserveCamera = Commands_IsApplyingRemote();
    U64 callArgs[MAX_ARGS] = { veh, (U64)(unsigned)targetOrbitIdx, 0, 0, 0, 0, 0 };
    CallSpaceLaunchWithOptionalCamRestore(s, callArgs, preserveCamera);

    size_t orbitCountAfter = 0;
    if (TwoStates_IsActive() && ReadWorldOrbitCount(orbitCountAfter) && orbitCountAfter > orbitCountBefore) {
        TwoStates_OnOrbitsCreated(orbitCountBefore, orbitCountAfter, pinOwner);
    }
}

static void ExecuteSpaceOrbitAttachNow(const GameCallSite& s, const U64* a)
{
    const U64 craft = a[0];
    const U64 station = a[1];
    const int dockSlot = (int)(unsigned)a[2];
    if (!IsPointerLikeX64(craft) || !IsPointerLikeX64(station) || craft == station || dockSlot < 0) return;
    if (!CheckReplaySpaceVehicleOwner(craft) || !CheckReplaySpaceVehicleOwner(station)) {
        Logf("republicmp  GAME CALL: %s skipped (foreign spacecraft or station owner)", s.name);
        return;
    }
    int32_t craftOrbit = -1, stationOrbit = -2, flightState = 0;
    U64 craftLink = 0, dockPartner = 0;
    if (!SafeReadPod((const int32_t*)(craft + VEH_ORBIT_INDEX_OFFSET), &craftOrbit) ||
        !SafeReadPod((const int32_t*)(station + VEH_ORBIT_INDEX_OFFSET), &stationOrbit) ||
        !SafeReadPod((const int32_t*)(craft + VEH_ROCKET_FLIGHT_STATE_OFFSET), &flightState) ||
        !SafeReadPod((const U64*)(craft + VEH_LINK_PTR_OFFSET), &craftLink) ||
        !SafeReadPod((const U64*)(craft + VEH_SPACE_DOCK_PARTNER_OFFSET), &dockPartner)) {
        return;
    }
    if (craftOrbit < 0 || craftOrbit != stationOrbit || craftLink != 0 || dockPartner != 0 || flightState != 1) {
        Logf("republicmp  GAME CALL: %s skipped (orbit/flight mismatch or already docking/docked)", s.name);
        return;
    }
    if (g_exeBase && g_exeBase[s.target] != 0) {
        CallSite(s, a);
    }
}

static void ExecuteSpaceOrbitDetachNow(const GameCallSite& s, const U64* a)
{
    const U64 craft = a[0];
    if (!IsPointerLikeX64(craft)) return;
    if (!CheckReplaySpaceVehicleOwner(craft)) {
        Logf("republicmp  GAME CALL: %s skipped (foreign spacecraft owner)", s.name);
        return;
    }
    U64 linkPtr = 0;
    if (!SafeReadPod((const U64*)(craft + VEH_LINK_PTR_OFFSET), &linkPtr) || linkPtr == 0) {
        Logf("republicmp  GAME CALL: %s skipped (spacecraft not linked/docked)", s.name);
        return;
    }
    if (g_exeBase && g_exeBase[s.target] != 0) {
        CallSite(s, a);
    }
}

static void ExecuteSpecialSiteNow(const GameCallSite& s, const U64* a, U64& r, U64*& drag, U64& dragged)
{
    U64 recoveryVeh = ExtractCarrierRecoveryVehicle(s, a);
    if (recoveryVeh) RecoverOrphanedCarrierMechanisms(recoveryVeh);
    switch (s.special) {
    case CALL_INVITE_CITIZENS:
        InviteCitizensNow(a[0], a[3], s.worldPointer);
        return;
    case CALL_ADD_BORDER_STOP:
        AddBorderStopNow((U64)World(), a[0], a[1], (int)a[2]);
        return;
    case CALL_DELETE_STOP:
        DeleteStopNow((U64)World(), a[0], (int)a[1]);
        return;
    case CALL_CHANGE_STOP:
        ChangeCurrentStopNow(a[0], (int)a[1]);
        return;
    case CALL_RELEASE_VEHICLE:
        ReleaseVehicleNow(a[0]);
        return;
    case CALL_DENOMINATION:
        ExecuteDenominationNow(s, a);
        return;
    case CALL_DETACH_PERSONAL_CAR:
        DetachPersonalCarNow(a[0], a[1]);
        return;
    case CALL_WASTE_CONTAINER:
        ExecuteWasteContainerNow(s, a, r);
        return;
    case CALL_SET_FOR_BIO:
        ExecuteSetForBioNow(s, a, r);
        return;
    case CALL_FIRE_DISPATCH:
        ExecuteFireDispatchNow(s, a);
        return;
    case CALL_DISCARD_VEH_CARGO:
        ExecuteDiscardVehCargoNow(s, a);
        return;
    case CALL_EMPTY_STORAGE:
        ExecuteEmptyStorageNow(a);
        return;
    case CALL_CANCEL_CRIME_ASSIGN:
        ExecuteCancelCrimeAssignNow(a);
        return;
    case CALL_DO_FIND_CONNECTIONS:
        ExecuteDoFindConnectionsNow(a);
        return;
    case CALL_SPACE_LAUNCH:
        ExecuteSpaceLaunchNow(s, a);
        return;
    case CALL_SPACE_ORBIT_ATTACH:
        ExecuteSpaceOrbitAttachNow(s, a);
        return;
    case CALL_SPACE_ORBIT_DETACH:
        ExecuteSpaceOrbitDetachNow(s, a);
        return;
    default:
        break;
    }
    if (s.special == CALL_DELETE_LINE) *(BYTE*)(a[1] + 1) = 0;
    if (s.special == CALL_DRAG) {
        drag = (U64*)(g_exeBase + DRAG_RVA);
        dragged = *drag;
        *drag = a[0];
    }
    r = CallSite(s, a);
    if (drag) *drag = dragged;
    if (s.special == CALL_DELETE_LINE) {
        typedef void (*CleanupFn)(U64, U64);
        ((CleanupFn)(g_exeBase + DELETE_CLEANUP))(Q((U64)World() + LINES_OFFSET), 1);
        Commands_NotifyLineDestroyed((uintptr_t)a[1]);
    }
    if (s.orDepot && !(r & 0xff) && a[1]) {
        typedef void (*DepotFn)(U64, U64, U64, U64, U64, U64);
        ((DepotFn)(g_exeBase + SEND_TO_DEPOT))((U64)World(), a[1], 0, 0, 1, 1);
    }
}

static bool CheckTwoStatesOfficeCallAllowed(unsigned targetRva, const BYTE* officeBld,
                                            const BYTE* targetBld, unsigned char triggerImmediateScan)
{
    (void)triggerImmediateScan; // 0x161CB0 arg6 only triggers RCO reachability scan, never identifies demolition.
    if (!TwoStates_IsActive()) return true;
    if (targetRva == RVA_ASSIGN_CONSTRUCTION_OFFICE) {
        if (!officeBld || !TwoStates_CheckBuildingControlAllowed(officeBld,
                Tr("назначение чужой стройконторы", "assigning a foreign construction office"))) {
            return false;
        }
        if (TwoStates_IsDemolitionOfficeOrSite(officeBld, targetBld) && targetBld &&
            !TwoStates_CheckBuildingControlAllowed(targetBld,
                Tr("снос чужого здания", "demolishing a foreign building"))) {
            return false;
        }
        return true;
    }
    if (targetRva == RVA_UNASSIGN_CONSTRUCTION_OFFICE) {
        int localSt = TwoStates_LocalState();
        if ((officeBld && TwoStates_GetBuildingOwnerSlot(officeBld) == localSt) ||
            (targetBld && TwoStates_GetBuildingOwnerSlot(targetBld) == localSt)) {
            return true;
        }
        return TwoStates_CheckBuildingControlAllowed(officeBld ? officeBld : targetBld,
            Tr("управление чужим зданием", "controlling a foreign building"));
    }
    if (targetRva == RVA_START_PLANNED_CONSTRUCTION) {
        const BYTE* checkBld = officeBld ? officeBld : targetBld;
        return checkBld && TwoStates_CheckBuildingControlAllowed(checkBld,
            Tr("назначение чужой стройконторы", "assigning a foreign construction office"));
    }
    return false;
}

bool GameCalls_CheckOfficeCallAllowedForTest(unsigned targetRva, const BYTE* officeBld,
                                             const BYTE* targetBld, unsigned char triggerImmediateScan)
{
    return CheckTwoStatesOfficeCallAllowed(targetRva, officeBld, targetBld, triggerImmediateScan);
}

static bool IsAssignCoStartPlanSite(unsigned siteRva)
{
    return siteRva == SITE_ASSIGN_CO_SINGLE_START_RVA ||
           siteRva == SITE_ASSIGN_CO_SINGLE_RAIL_START_RVA ||
           siteRva == SITE_ASSIGN_CO_RECT_START_RVA ||
           siteRva == SITE_ASSIGN_CO_RECT_RAIL_START_RVA;
}

static const BYTE* ResolveAssignCoStartOffice()
{
    if (!g_exeBase) return nullptr;
    U64 toolPtr = 0;
    if (!SafeReadPod((const U64*)(World() + WORLD_ASSIGN_CO_TOOL_OFFSET), &toolPtr) || !IsPointerLikeX64(toolPtr)) {
        return nullptr;
    }
    U64 vec[2] = {};
    if (!SafeMemcpyPod(vec, (const void*)(toolPtr + ASSIGN_CO_TOOL_OFFICES_OFF), sizeof(vec)) ||
        !IsPointerLikeX64(vec[0]) || vec[1] <= vec[0] || ((vec[1] - vec[0]) & 7u) != 0) {
        return nullptr;
    }
    const U64 count = (vec[1] - vec[0]) / sizeof(U64);
    const U64 limit = count < 256u ? count : 256u;
    const int localSt = TwoStates_LocalState();
    const BYTE* firstValidCo = nullptr;
    for (U64 i = 0; i < limit; ++i) {
        U64 coPtr = 0;
        if (!SafeReadPod((const U64*)(vec[0] + i * sizeof(U64)), &coPtr) || !IsPointerLikeX64(coPtr)) continue;
        const BYTE* co = (const BYTE*)coPtr;
        if (!firstValidCo) firstValidCo = co;
        if (TwoStates_GetBuildingOwnerSlot(co) == localSt) return co;
    }
    return firstValidCo;
}

static bool CheckTwoStatesArgsAllowed(const GameCallMsg& m, const U64* args)
{
    if (!TwoStates_IsActive()) return true;
    if (m.target == RVA_ASSIGN_CONSTRUCTION_OFFICE || m.target == RVA_UNASSIGN_CONSTRUCTION_OFFICE) {
        return CheckTwoStatesOfficeCallAllowed(m.target, (const BYTE*)args[1], (const BYTE*)args[2],
                                               (unsigned char)(m.values[5] & 0xFF));
    }
    if (m.index < SITE_COUNT) {
        const unsigned siteRva = kSites[m.index].site;
        if (siteRva == SITE_CONSTRUCT_TOOL_START_PLAN_RVA) {
            const BYTE* activeOffice = nullptr;
            SafeReadPod((const BYTE* const*)(World() + WORLD_ACTIVE_WINDOW_BLD_OFF), &activeOffice);
            return CheckTwoStatesOfficeCallAllowed(m.target, activeOffice, (const BYTE*)args[1], 0);
        }
        if (IsAssignCoStartPlanSite(siteRva)) {
            const BYTE* office = ResolveAssignCoStartOffice();
            return CheckTwoStatesOfficeCallAllowed(m.target, office, (const BYTE*)args[1], 0);
        }
        if (kSites[m.index].special == CALL_SPACE_LAUNCH && args[0]) {
            U64 curBld = 0;
            if (SafeReadPod((const U64*)(args[0] + VEH_CUR_BLD_OFFSET), &curBld) && IsPointerLikeX64(curBld)) {
                if (!TwoStates_CheckBuildingControlAllowed((const BYTE*)curBld,
                        Tr("запуск ракеты с чужой стартовой площадки", "launching a rocket from a foreign launch pad"))) {
                    return false;
                }
            }
            const int targetOrbitIdx = (int)(unsigned)args[1];
            if (targetOrbitIdx >= 0 && TwoStates_GetOrbitOwner(targetOrbitIdx) != TwoStates_LocalState()) {
                TwoStates_AddToast(Tr("⛔ Нельзя запускать ракету на чужую орбиту!",
                                      "⛔ Cannot launch a rocket into a foreign orbit!"), 3);
                return false;
            }
        }
    }
    for (int j = 0; j < MAX_ARGS; j++) {
        if (m.kinds[j] == OBJ_VEHICLE && args[j]) {
            if (!TwoStates_CheckVehicleControlAllowed((const BYTE*)args[j],
                Tr("управление/продажа чужого транспорта", "controlling/selling a foreign vehicle")))
                return false;
        } else if (m.kinds[j] == OBJ_BUILDING && args[j]) {
            const BYTE* b = (const BYTE*)args[j];
            int bldId = 0;
            float bx = 0.0f, bz = 0.0f;
            if (SafeReadPod((const int*)b, &bldId) &&
                SafeReadPod((const float*)(b + 0x350), &bx) &&
                SafeReadPod((const float*)(b + 0x358), &bz) &&
                !TwoStates_CheckBuildingControlAllowed(bldId, bx, bz,
                    Tr("управление чужим зданием", "controlling a foreign building")))
                return false;
        }
    }
    return true;
}

static void PrepareUiSpecialCapture(const GameCallSite& s, const U64* a)
{
    if (s.special == CALL_DELETE_LINE && IsPointerLikeX64(a[1])) {
        const BYTE one = 1;
        SafeWritePod((BYTE*)(a[1] + 1), one);
    } else if (s.special == CALL_ADD_BORDER_STOP && IsPointerLikeX64(a[0])) {
        if (IsPointerLikeX64(a[3])) {
            BYTE customLine = 1;
            if (SafeReadPod((const BYTE*)(a[0] + VEH_CUSTOM_LINE_FLAG_OFF), &customLine) && customLine == 0) {
                const int negOne = -1;
                SafeWritePod((int*)(a[3] + 0x264), negOne);
            }
        } else if (a[3] != 0) {
            if (InterlockedIncrement(&g_borderStopBadWinLogs) <= 8) {
                DiagLog_Printf("WARN", "[GAME_CALL] border_stop_bad_win site=0x%X veh=%llX a3=%llX",
                               s.site, (unsigned long long)a[0], (unsigned long long)a[3]);
            }
        }
    } else if (s.special == CALL_RELEASE_VEHICLE && IsPointerLikeX64(a[0])) {
        U64 vType = 0;
        int cat = 0;
        if (SafeReadPod((const U64*)(a[0] + VEH_TYPE_PTR_OFFSET), &vType) && IsPointerLikeX64(vType) &&
            SafeReadPod((const int*)(vType + VEH_TYPE_CATEGORY_OFFSET), &cat) && cat == 6) {
            const BYTE zero = 0;
            SafeWritePod((BYTE*)(a[0] + VEH_CABLEWAY_START_FLAG_OFF), zero);
        }
    }
}

static void SkipIfAtReturnRva(uintptr_t* retAddr, unsigned afterRva, unsigned skipRva)
{
    if (retAddr && g_exeBase && *retAddr == (uintptr_t)(g_exeBase + afterRva)) {
        *retAddr = (uintptr_t)(g_exeBase + skipRva);
    }
}

static void SkipCallSitePostMutation(int special, uintptr_t* retAddr)
{
    if (special == CALL_RENAME) {
        SkipIfAtReturnRva(retAddr, SITE_RENAME_AFTER_CALL_RVA, SITE_RENAME_SKIP_MUTATION_RVA);
    } else if (special == CALL_MANUAL_BUY_RES) {
        SkipIfAtReturnRva(retAddr, SITE_MANUAL_BUY_AFTER_RVA, SITE_MANUAL_BUY_SKIP_RVA);
    } else if (special == CALL_AUTO_BUY_RES) {
        SkipIfAtReturnRva(retAddr, SITE_AUTO_BUY_DISABLE_AFTER_RVA, SITE_AUTO_BUY_DISABLE_SKIP_RVA);
        SkipIfAtReturnRva(retAddr, SITE_AUTO_BUY_APPLY_AFTER_RVA, SITE_AUTO_BUY_APPLY_SKIP_RVA);
    } else if (special == CALL_FIRE_DISPATCH) {
        SkipIfAtReturnRva(retAddr, SITE_FIRESTATION_DISPATCH_HELI_AFTER_RVA, SITE_FIRESTATION_DISPATCH_HELI_SKIP_RVA);
    } else if (special == CALL_DISCARD_VEH_CARGO) {
        SkipIfAtReturnRva(retAddr, SITE_DISCARD_VEH_CARGO_AFTER_RVA, SITE_DISCARD_VEH_CARGO_SKIP_RVA);
    } else if (special == CALL_CANCEL_CRIME_ASSIGN) {
        SkipIfAtReturnRva(retAddr, SITE_CANCEL_CRIME_ASSIGN_AFTER_RVA, SITE_CANCEL_CRIME_ASSIGN_SKIP_RVA);
    } else if (special == CALL_DO_FIND_CONNECTIONS) {
        SkipIfAtReturnRva(retAddr, SITE_DO_FIND_CONNECTIONS_AFTER_RVA, SITE_DO_FIND_CONNECTIONS_SKIP_RVA);
    }
}

static U64 HandleBuildingResBuyCapture(const GameCallSite& s, const U64* a, uintptr_t* retAddr)
{
    SkipCallSitePostMutation(s.special, retAddr);
    if (TwoStates_IsActive() && a[1]) {
        const BYTE* b = (const BYTE*)a[1];
        int bldId = 0;
        float bx = 0.0f, bz = 0.0f;
        if (SafeReadPod((const int*)b, &bldId) &&
            SafeReadPod((const float*)(b + 0x350), &bx) &&
            SafeReadPod((const float*)(b + 0x358), &bz)) {
            const char* msg = (s.special == CALL_AUTO_BUY_RES)
                ? Tr("настройка автозакупки ресурсов в чужом здании", "configuring resource auto-buy in foreign building")
                : Tr("закупка ресурсов в чужом здании", "purchasing resources in foreign building");
            if (!TwoStates_CheckBuildingControlAllowed(bldId, bx, bz, msg))
                return 0;
        }
    }
    if (s.special == CALL_AUTO_BUY_RES) {
        BuildingSwitches_CaptureAutoBuy(a[0], a[1], (int)a[2], s.worldPointer != 0);
    } else {
        BuildingSwitches_CaptureManualBuy(a[0], a[1], (int)a[2]);
    }
    return 0;
}

static bool HandleWaitingLobbyBlock(const GameCallSite& s, const U64* a, uintptr_t* retAddr, U64* outRet)
{
    if (s.special == CALL_LOCAL) return false;
    bool lobbyActive = SaveSync_IsWaitingLobbyActive() ||
                       (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE && SaveSync_IsWorldLoaded());
    if (!lobbyActive) return false;
    g_skipDepotRowCouple = false;
    if (s.special == CALL_DELETE_LINE && IsPointerLikeX64(a[1])) {
        const BYTE one = 1;
        SafeWritePod((BYTE*)(a[1] + 1), one);
    }
    SkipCallSitePostMutation(s.special, retAddr);
    SaveSync_NotifyWaitingLobbyActionBlocked();
    *outRet = s.result;
    return true;
}

static bool HandleDepotRowDrop(const GameCallSite& s, const U64* a, U64* outRet)
{
    if (s.special == CALL_DEPOT_ROW_UNCOUPLE && Commands_TakeUi()) {
        g_skipDepotRowCouple = GameCalls_IsDepotRowSelfDrop(a[1], a[2], a[3], 0);
        if (g_skipDepotRowCouple) {
            DiagLog_Printf("INFO", "[GAME_CALL] depot_self_drop_skip special=%d dragged=%llX hovRes=%llX hovRaw=%llX head=0",
                           s.special, (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
            *outRet = s.result;
            return true;
        }
    } else if (s.special == CALL_DEPOT_ROW_COUPLE && Commands_TakeUi()) {
        bool skip = g_skipDepotRowCouple || GameCalls_IsDepotRowSelfDrop(a[2], 0, 0, a[1]);
        g_skipDepotRowCouple = false;
        if (skip) {
            DiagLog_Printf("INFO", "[GAME_CALL] depot_self_drop_skip special=%d dragged=%llX hovRes=0 hovRaw=0 head=%llX",
                           s.special, (unsigned long long)a[2], (unsigned long long)a[1]);
            *outRet = s.result;
            return true;
        }
    }
    return false;
}

static void SafeInviteCitizensNow(const GameCallSite& s, U64 world, U64 building, unsigned mode)
{
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        InviteCitizensNow(world, building, mode);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[GAME_CALL] noncap_seh_fault site=0x%X name=%s SEH fault 0x%08lX",
                       s.site, s.name, (unsigned long)faultCode);
    }
}

static U64 SafeExecuteSpecialSiteNow(const GameCallSite& s, const U64* a)
{
    U64 r = 0;
    U64* drag = nullptr;
    U64 dragged = 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        ExecuteSpecialSiteNow(s, a, r, drag, dragged);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        if (drag) *drag = dragged;
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[GAME_CALL] noncap_seh_fault site=0x%X name=%s SEH fault 0x%08lX",
                       s.site, s.name, (unsigned long)faultCode);
    }
    return r;
}

static bool HandleInviteCitizensUi(const GameCallSite& s, const U64* a, U64* outRet)
{
    if (s.special != CALL_INVITE_CITIZENS) return false;
    if (TwoStates_IsActive() && a[3]) {
        const BYTE* b = (const BYTE*)a[3];
        int bldId = 0;
        float bx = 0.0f, bz = 0.0f;
        if (SafeReadPod((const int*)b, &bldId) &&
            SafeReadPod((const float*)(b + 0x350), &bx) &&
            SafeReadPod((const float*)(b + 0x358), &bz) &&
            !TwoStates_CheckBuildingControlAllowed(bldId, bx, bz,
                Tr("приглашение жителей в чужое здание", "inviting citizens to a foreign building"))) {
            *outRet = 0;
            return true;
        }
    }
    CallSite(s, a); // play click sound locally
    if (!Commands_TakeUi()) {
        SafeInviteCitizensNow(s, a[0], a[3], s.worldPointer);
        *outRet = 0;
        return true;
    }
    return false;
}

static U64 ExecuteNonCaptureCall(const GameCallSite& s, const U64* a)
{
    static int s_logged = 0;
    if ((s.special == CALL_JUNCTION_ACCEPT || s.special == CALL_GAME_RULES) && Commands_Capturing() && s_logged < 16) {
        ++s_logged;
        Logf("republicmp  GAME CALL: %s made on this PC only (while a command was being made)", s.name);
    }
    if (s.special == CALL_CHANGE_STOP && !SessionPatches_IsApplied()) {
        return CallSite(s, a);
    }
    if (s.special == CALL_ADD_BORDER_STOP || s.special == CALL_DELETE_STOP ||
        s.special == CALL_CHANGE_STOP || s.special == CALL_RELEASE_VEHICLE) {
        return SafeExecuteSpecialSiteNow(s, a);
    }
    if (s.special == CALL_SET_FOR_BIO) {
        if (!g_exeBase || g_exeBase[s.target] == 0) return 0;
        typedef float (*CallF4FloatRetFn)(U64, U64, U64, float, U64, U64, U64);
        const float rf = ((CallF4FloatRetFn)(g_exeBase + s.target))(
            a[0], a[1], a[2], AsFloat(a[3]), a[4], a[5], a[6]);
        unsigned bits = 0;
        memcpy(&bits, &rf, 4);
        return (U64)bits;
    }
    if (s.special == CALL_CANCEL_CRIME_ASSIGN) {
        if (!g_exeBase || g_exeBase[s.target] == 0) return 0;
        const U64 soundArgs[MAX_ARGS] = { a[0], a[1], 1, 0, 0, 0, 0 };
        return CallSite(s, soundArgs);
    }
    return CallSite(s, a);
}

static U64 HandleRenameCapture(const GameCallSite& s, const U64* a, uintptr_t* retAddr)
{
    if (Rename_Capture(a[0], a[1], a[2])) {
        SkipCallSitePostMutation(s.special, retAddr);
        return 0;
    }
    return CallSite(s, a);
}

static U64 HandleAutoReplaceClearCapture(const U64* a)
{
    Purchase_SubmitAutoReplaceClear((BYTE*)a[1]);
    return 0;
}

static const char* PrepareCancelCrimeAssignArgs(U64* args)
{
    const U64 world = (U64)World();
    if (args[0] != world || !IsPointerLikeX64(args[2]) || !IsPointerLikeX64(args[3])) {
        return "invalid crime case or building";
    }
    U64 casesVec[2] = {};
    U64 count = 0;
    if (!ReadPtrVectorRange(world + WORLD_CRIME_CASES_BEGIN_OFF, casesVec, count)) {
        return "crime cases vector invalid";
    }
    const U64 limit = count < 65536u ? count : 65536u;
    U64 caseIdx = limit;
    for (U64 i = 0; i < limit; ++i) {
        U64 curCase = 0;
        if (SafeReadPod((const U64*)(casesVec[0] + i * sizeof(U64)), &curCase) && curCase == args[2]) {
            caseIdx = i;
            break;
        }
    }
    if (caseIdx >= limit) return "crime case not found in world";
    unsigned check = 0;
    if (!ComputeCrimeCaseCheck(args[2], check)) return "invalid crime case data";
    args[1] = 0;
    args[2] = caseIdx;
    args[4] = check;
    return nullptr;
}

static const char* PrepareSpecialCaptureArgs(const GameCallSite& s, U64* args)
{
    if (s.special == CALL_DRAG) {
        if (!(args[0] = *(U64*)(g_exeBase + DRAG_RVA))) return "no vehicle is dragged";
    } else if (s.special == CALL_DETACH_PERSONAL_CAR) {
        U64 citizen = args[1];
        U64 veh = 0;
        if (!IsPointerLikeX64(citizen) ||
            !SafeReadPod((const U64*)(citizen + CIT_PERSONAL_CAR_OFFSET), &veh) ||
            !IsPointerLikeX64(veh)) {
            return "citizen has no personal car";
        }
        args[1] = veh;
    } else if (s.special == CALL_WASTE_CONTAINER) {
        unsigned slotIdx = 0;
        if (!FindSlotIndexInBuilding(args[1], args[2], slotIdx)) return "waste slot is not in the building";
        args[2] = slotIdx;
    } else if (s.special == CALL_SET_FOR_BIO) {
        const float maxReq = AsFloat(args[3]);
        if (!isfinite(maxReq) || maxReq <= 0.0f || maxReq >= 1.0e7f) return "invalid bio-waste transfer amount";
        U64 bld = 0;
        unsigned srcIdx = 0, dstIdx = 0;
        if (!FindBuildingOwningSlots(args[1], args[2], bld, srcIdx, dstIdx)) {
            return "bio-waste slots do not belong to a world building";
        }
        args[0] = bld;
        args[1] = srcIdx;
        args[2] = dstIdx;
    } else if (s.special == CALL_FIRE_DISPATCH) {
        if (!IsPointerLikeX64(args[1]) || !IsPointerLikeX64(args[2])) {
            return "invalid fire dispatch target or vehicle";
        }
        const U64 bld = FindBuildingByFireObj(args[1]);
        if (!bld) return "fire target building not found";
        args[0] = 0;
        args[1] = bld;
    } else if (s.special == CALL_EMPTY_STORAGE) {
        if (!IsPointerLikeX64(args[0])) return "invalid storage slot";
        if (!CanDiscardStorageSlot(args[0])) return "storage cannot be emptied";
        U64 bld = 0;
        unsigned slotIdx = 0;
        if (!FindBuildingOwningSingleSlot(args[0], bld, slotIdx)) {
            return "storage slot does not belong to a world building";
        }
        args[0] = bld;
        args[1] = slotIdx;
    } else if (s.special == CALL_CANCEL_CRIME_ASSIGN) {
        return PrepareCancelCrimeAssignArgs(args);
    } else if (s.special == CALL_DO_FIND_CONNECTIONS) {
        if (!IsPointerLikeX64(args[2])) return "invalid distribution office building";
    }
    return nullptr;
}

static const char* CaptureSiteArgs(unsigned index, const U64* inArgs, U64* outArgs, GameCallMsg& m)
{
    memcpy(outArgs, inArgs, MAX_ARGS * sizeof(U64));
    const char* why = PrepareSpecialCaptureArgs(kSites[index], outArgs);
    if (!why) why = Capture(index, outArgs, m);
    return why;
}

static U64 CaptureAndSubmitPlainCall(unsigned index, const GameCallSite& s, const U64* a, uintptr_t* retAddr)
{
    U64 args[MAX_ARGS] = {};
    GameCallMsg m;
    const char* why = nullptr;
    bool refusedByTwoStates = false;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        why = CaptureSiteArgs(index, a, args, m);
        if (!why && !CheckTwoStatesArgsAllowed(m, args)) refusedByTwoStates = true;
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        why = "a fault while reading the arguments";
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[GAME_CALL] %s capture SEH fault 0x%08lX", s.name, (unsigned long)faultCode);
    }
    SkipCallSitePostMutation(s.special, retAddr);
    if (refusedByTwoStates) return s.result;
    if (why)
        Logf("republicmp  GAME CALL: %s not shared - %s; nothing is done", s.name, why);
    else {
        PrepareUiSpecialCapture(s, a);
        Commands_Submit(LS_CMD_GAME_CALL, &m, sizeof(m));
    }
    return s.result;
}

static U64 Run(unsigned index, const U64* a, uintptr_t* retAddr = nullptr)
{
    const GameCallSite& s = kSites[index];
    U64 outRet = s.result;
    if (HandleWaitingLobbyBlock(s, a, retAddr, &outRet)) return outRet;
    if (HandleDepotRowDrop(s, a, &outRet)) return outRet;
    if (HandleInviteCitizensUi(s, a, &outRet)) return outRet;
    if (!Commands_TakeUi()) return ExecuteNonCaptureCall(s, a);

    switch (s.special) {
    case CALL_PRESENTATION:
        return s.result;
    case CALL_LOCAL:
        return CallSite(s, a);
    case CALL_RENAME:
        return HandleRenameCapture(s, a, retAddr);
    case CALL_ACCEPT_MEASURES:
        LineAccept_RestoreMeasures();
        return s.result;
    case CALL_LINE_ACCEPT:
        LineAccept_Capture(a[1], a[2]);
        return s.result;
    case CALL_JUNCTION_ACCEPT:
        JunctionAccept_Capture(a[0], a[1]);
        return s.result;
    case CALL_GAME_RULES:
        Commands_CaptureGameRules();
        return s.result;
    case CALL_MANUAL_BUY_RES:
    case CALL_AUTO_BUY_RES:
        return HandleBuildingResBuyCapture(s, a, retAddr);
    case CALL_AUTO_REPLACE_CLEAR:
        return HandleAutoReplaceClearCapture(a);
    case CALL_GAME_RULES_REBUILD_STORAGES:
        return s.result;
    default:
        return CaptureAndSubmitPlainCall(index, s, a, retAddr);
    }
}

template <unsigned I>
static U64 Thunk(U64 a1, U64 a2, U64 a3, U64 a4, U64 a5, U64 a6, U64 a7)
{
    U64 a[MAX_ARGS] = { a1, a2, a3, a4, a5, a6, a7 };
    if (IsReturnSkipSite(kSites[I].special) &&
        SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        *(uintptr_t*)_AddressOfReturnAddress() -= kSites[I].result;
        if (kSites[I].special == CALL_ADD_BORDER_STOP) a[3] = 0;
        return CallSite(kSites[I], a);
    }
    return Run(I, a, (uintptr_t*)_AddressOfReturnAddress());
}

// The same for a site whose fourth argument is a float (xmm3): its bits go in a[3].
template <unsigned I>
static U64 ThunkF4(U64 a1, U64 a2, U64 a3, float a4, U64 a5, U64 a6, U64 a7)
{
    unsigned bits;
    memcpy(&bits, &a4, 4);
    U64 a[MAX_ARGS] = { a1, a2, a3, bits, a5, a6, a7 };
    return Run(I, a);
}

template <unsigned I>
static float ThunkFloatRet(U64 a1, U64 a2, U64 a3, float a4, U64 a5, U64 a6, U64 a7)
{
    unsigned bits = 0;
    memcpy(&bits, &a4, 4);
    U64 a[MAX_ARGS] = { a1, a2, a3, bits, a5, a6, a7 };
    return AsFloat(Run(I, a));
}

template <size_t... I>
static constexpr std::array<void*, sizeof...(I)> MakeThunks(std::index_sequence<I...>)
{
    return { { (void*)&Thunk<(unsigned)I>... } };
}

template <size_t... I>
static constexpr std::array<void*, sizeof...(I)> MakeThunksF4(std::index_sequence<I...>)
{
    return { { (void*)&ThunkF4<(unsigned)I>... } };
}

template <size_t... I>
static constexpr std::array<void*, sizeof...(I)> MakeThunksFloatRet(std::index_sequence<I...>)
{
    return { { (void*)&ThunkFloatRet<(unsigned)I>... } };
}

bool GameCalls_ApplyCommand(const void* data, size_t size)
{
    if (size != sizeof(GameCallMsg)) return false;
    GameCallMsg m;
    memcpy(&m, data, sizeof(m));
    if (m.index >= SITE_COUNT || kSites[m.index].target != m.target) {
        Logf("republicmp  GAME CALL: unknown site %u - not made", m.index);
        return false;
    }
    const GameCallSite& s = kSites[m.index];
    U64 a[MAX_ARGS];
    const char* why = nullptr;
    U64 r = 0;
    U64* drag = nullptr;
    U64 dragged = 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        why = Rebuild(m, a);
        if (!why && !IsCommandSpecialSite(s.special))
            why = "not a command site";
        if (!why && s.target == 0x6EB6C0u && !IsVehicleToggleStateSafe(a[0]))
            why = "vehicle has no active action queue";
        if (!why) {
            ExecuteSpecialSiteNow(s, a, r, drag, dragged);
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        why = "the call faulted";
        if (drag) *drag = dragged;
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[GAME_CALL] %s replay SEH fault 0x%08lX (target=0x%X)",
                       s.name, (unsigned long)faultCode, s.target);
    }
    Logf("republicmp  GAME CALL: %s: %s", s.name, why ? why : "made");
    return why == nullptr;
}

static const size_t kMaxOfficeReorderCount = 256;

#pragma pack(push, 1)
struct OfficeReorderHeader {
    RouteRef office;
    unsigned short count;
};
#pragma pack(pop)

typedef void (__fastcall* OfficeReorderFn)(BYTE* itemsVec, BYTE* office);
static OfficeReorderFn g_origOfficeQueueReorder = nullptr;

static const unsigned char kOfficeReorderExpect[14] = { 0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x4B, 0x08, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55 };

bool GameCalls_ApplyOfficeQueuePermutation(unsigned long long* sites, float* dists, size_t count,
                                           const unsigned short* newOrder, size_t orderCount)
{
    if (!sites || !dists || !newOrder || count == 0 || count != orderCount || count > kMaxOfficeReorderCount) {
        return false;
    }
    unsigned long long tmpSites[kMaxOfficeReorderCount] = {};
    float tmpDists[kMaxOfficeReorderCount] = {};
    bool used[kMaxOfficeReorderCount] = {};
    for (size_t i = 0; i < count; ++i) {
        tmpSites[i] = sites[i];
        tmpDists[i] = dists[i];
    }

    size_t out = 0;
    for (size_t i = 0; i < count && out < count; ++i) {
        const size_t idx = (size_t)newOrder[i];
        if (idx < count && !used[idx]) {
            sites[out] = tmpSites[idx];
            dists[out] = tmpDists[idx];
            used[idx] = true;
            ++out;
        }
    }
    for (size_t i = 0; i < count && out < count; ++i) {
        if (!used[i]) {
            sites[out] = tmpSites[i];
            dists[out] = tmpDists[i];
            ++out;
        }
    }
    return out == count;
}

static bool ReadOfficeAssignedVectors(const BYTE* office, U64 outSiteVec[2], U64 outDistVec[2], U64& outCount)
{
    outCount = 0;
    if (!office || !IsPointerLikeX64((uintptr_t)office)) return false;
    U64 siteCount = 0;
    U64 distCount = 0;
    const U64 base = (U64)(uintptr_t)office;
    if (!ReadVectorByteRange(base + BLD_ASSIGNED_SITES_BEGIN_OFF, sizeof(U64), outSiteVec, siteCount) ||
        !ReadVectorByteRange(base + BLD_ASSIGNED_DISTS_BEGIN_OFF, sizeof(float), outDistVec, distCount)) {
        return false;
    }
    if (siteCount == 0 || siteCount > kMaxOfficeReorderCount || siteCount != distCount) {
        return false;
    }
    outCount = siteCount;
    return true;
}

static bool ParseOfficeReorderItems(const BYTE* itemsVec, U64 expectedCount, unsigned short* outOrder, bool& outChanged)
{
    outChanged = false;
    if (!itemsVec || !IsPointerLikeX64((uintptr_t)itemsVec) || !outOrder) return false;
    U64 vec[2] = {};
    U64 itemCount = 0;
    if (!ReadVectorByteRange((U64)(uintptr_t)itemsVec, OFFICE_REORDER_ITEM_STRIDE, vec, itemCount) ||
        itemCount != expectedCount) {
        return false;
    }
    for (U64 i = 0; i < itemCount; ++i) {
        float rawIdx = -1.0f;
        if (!SafeReadPod((const void*)(vec[0] + i * OFFICE_REORDER_ITEM_STRIDE + OFFICE_REORDER_ITEM_IDX_OFF), &rawIdx) ||
            !isfinite(rawIdx)) {
            return false;
        }
        const int idx = (int)rawIdx;
        if (idx < 0 || (U64)idx >= itemCount) return false;
        outOrder[i] = (unsigned short)idx;
        if ((U64)idx != i) outChanged = true;
    }
    return true;
}

static bool BuildOfficeReorderPayload(const BYTE* itemsVec, const BYTE* office,
                                      BYTE* outBuf, size_t maxBytes, size_t* outBytes, bool* outChanged)
{
    if (outBytes) *outBytes = 0;
    if (outChanged) *outChanged = false;
    if (!outBuf || maxBytes < sizeof(OfficeReorderHeader)) return false;

    U64 siteVec[2] = {};
    U64 distVec[2] = {};
    U64 count = 0;
    if (!ReadOfficeAssignedVectors(office, siteVec, distVec, count)) return false;

    const size_t needBytes = sizeof(OfficeReorderHeader) + (size_t)count * sizeof(unsigned short);
    if (maxBytes < needBytes) return false;

    unsigned short order[kMaxOfficeReorderCount] = {};
    bool changed = false;
    if (!ParseOfficeReorderItems(itemsVec, count, order, changed)) return false;

    OfficeReorderHeader hdr = {};
    hdr.count = (unsigned short)count;
    if (!Ref_Building((U64)(uintptr_t)office, hdr.office)) return false;

    memcpy(outBuf, &hdr, sizeof(hdr));
    memcpy(outBuf + sizeof(hdr), order, (size_t)count * sizeof(unsigned short));
    if (outBytes) *outBytes = needBytes;
    if (outChanged) *outChanged = changed;
    return true;
}

bool GameCalls_BuildOfficeReorderPayloadForTest(const BYTE* itemsVec, const BYTE* office,
                                                void* outBuf, size_t maxBytes, size_t* outBytes)
{
    bool changed = false;
    return BuildOfficeReorderPayload(itemsVec, office, (BYTE*)outBuf, maxBytes, outBytes, &changed) && changed;
}

static void FreeOfficeReorderList(BYTE* itemsVec)
{
    if (!g_exeBase || g_exeBase[RVA_OFFICE_REORDER_FREE_LIST] == 0 || !IsPointerLikeX64((uintptr_t)itemsVec)) {
        return;
    }
    DiagLog_BeginSafeSeh();
    __try {
        ((void (__fastcall*)(BYTE*))(g_exeBase + RVA_OFFICE_REORDER_FREE_LIST))(itemsVec);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static void __fastcall H_OfficeQueueReorder(BYTE* itemsVec, BYTE* office)
{
    if (!Commands_TakeUi()) {
        if (g_origOfficeQueueReorder) {
            g_origOfficeQueueReorder(itemsVec, office);
        } else {
            FreeOfficeReorderList(itemsVec);
        }
        return;
    }
    const bool allowed = IsPointerLikeX64((uintptr_t)office) &&
        (!TwoStates_IsActive() || TwoStates_CheckBuildingControlAllowed(
            office, Tr("изменение очереди чужой стройконторы", "reordering a foreign construction office queue")));
    if (allowed) {
        BYTE buf[sizeof(OfficeReorderHeader) + kMaxOfficeReorderCount * sizeof(unsigned short)] = {};
        size_t payloadBytes = 0;
        bool changed = false;
        if (BuildOfficeReorderPayload(itemsVec, office, buf, sizeof(buf), &payloadBytes, &changed) && changed) {
            Commands_Submit(LS_CMD_OFFICE_REORDER, buf, payloadBytes);
        }
    }
    FreeOfficeReorderList(itemsVec);
}

bool GameCalls_ApplyOfficeReorderCommand(const void* data, size_t size)
{
    if (!data || size < sizeof(OfficeReorderHeader)) return false;
    OfficeReorderHeader hdr = {};
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.count == 0 || hdr.count > kMaxOfficeReorderCount) return false;
    if (size != sizeof(OfficeReorderHeader) + (size_t)hdr.count * sizeof(unsigned short)) return false;

    const U64 officeAddr = Ref_BuildingAt(hdr.office);
    if (!officeAddr) {
        Logf("republicmp  GAME CALL: office queue reorder - office is gone");
        return true;
    }
    if (TwoStates_IsActive()) {
        const int cmdOwner = TwoStates_GetCommandOwner();
        if ((cmdOwner == 1 || cmdOwner == 2) &&
            TwoStates_GetBuildingOwnerSlot((const BYTE*)officeAddr) != cmdOwner) {
            return true;
        }
    }

    U64 siteVec[2] = {};
    U64 distVec[2] = {};
    U64 vecCount = 0;
    if (!ReadOfficeAssignedVectors((const BYTE*)officeAddr, siteVec, distVec, vecCount) ||
        vecCount != hdr.count) {
        Logf("republicmp  GAME CALL: office queue reorder (%u sites) - queue size mismatch, skipped",
             (unsigned)hdr.count);
        return true;
    }

    U64 sites[kMaxOfficeReorderCount] = {};
    float dists[kMaxOfficeReorderCount] = {};
    unsigned short order[kMaxOfficeReorderCount] = {};
    memcpy(order, (const BYTE*)data + sizeof(hdr), (size_t)hdr.count * sizeof(unsigned short));
    if (!SafeMemcpyPod(sites, (const void*)siteVec[0], (size_t)hdr.count * sizeof(U64)) ||
        !SafeMemcpyPod(dists, (const void*)distVec[0], (size_t)hdr.count * sizeof(float))) {
        return true;
    }
    if (!GameCalls_ApplyOfficeQueuePermutation(sites, dists, hdr.count, order, hdr.count)) {
        return true;
    }
    SafeMemcpyPod((void*)siteVec[0], sites, (size_t)hdr.count * sizeof(U64));
    SafeMemcpyPod((void*)distVec[0], dists, (size_t)hdr.count * sizeof(float));
    Logf("republicmp  GAME CALL: office queue reorder (%u sites): applied", (unsigned)hdr.count);
    return true;
}

static void EmitRelay20(BYTE* r, const BYTE prefix[6], void* to)
{
    memcpy(r, prefix, 6);
    r[6] = 0xFF;
    r[7] = 0x25;
    memset(r + 8, 0, 4);
    memcpy(r + 12, &to, 8);
}

static void EmitAbsJump14(BYTE* r, void* to)
{
    r[0] = 0xFF;
    r[1] = 0x25;
    memset(r + 2, 0, 4);
    memcpy(r + 6, &to, 8);
}

#pragma pack(push, 1)
struct LsSpaceActionCmd {
    RouteRef vehicle;
    uint8_t  actionKind;
    uint8_t  variant;
    uint16_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(LsSpaceActionCmd) == sizeof(RouteRef) + 4u, "LsSpaceActionCmd size mismatch");

static const BYTE kSpaceReentryExpect[22] = {
    0x41, 0xC7, 0x87, 0x68, 0x1A, 0x00, 0x00, 0x77, 0xBE, 0x7F, 0x3F,
    0x41, 0xC7, 0x87, 0x60, 0x17, 0x00, 0x00, 0xFE, 0xFF, 0xFF, 0xFF
};

static const BYTE kSpaceDeorbitAbortExpect[22] = {
    0x41, 0x83, 0xBF, 0x6C, 0x1A, 0x00, 0x00, 0x01, 0x75, 0x1B,
    0x41, 0xC7, 0x87, 0x68, 0x1A, 0x00, 0x00, 0x77, 0xBE, 0x7F, 0x3F, 0x41
};

static const BYTE kVehReverseTurnExpect[23] = {
    0x49, 0x39, 0xB7, 0x48, 0x17, 0x00, 0x00, 0x74, 0x49,
    0x49, 0x8B, 0x87, 0x48, 0x17, 0x00, 0x00,
    0x83, 0xB8, 0xB8, 0x02, 0x00, 0x00, 0x06
};

static const BYTE kTrainManualStopExpect[19] = {
    0x41, 0x38, 0xB7, 0xDF, 0x05, 0x00, 0x00, 0x0F, 0x94, 0xC0,
    0x41, 0x88, 0x87, 0xDF, 0x05, 0x00, 0x00, 0xEB, 0x67
};

static const BYTE kTrainIgnoreRedExpect[19] = {
    0x41, 0x38, 0xB7, 0xE0, 0x05, 0x00, 0x00, 0x0F, 0x94, 0xC0,
    0x41, 0x88, 0x87, 0xE0, 0x05, 0x00, 0x00, 0xEB, 0x37
};

static bool IsVehicleTrajectoryEmpty(U64 veh)
{
    U64 v[2] = {};
    if (!SafeMemcpyPod(v, (const void*)(veh + VEH_WAYPOINTS_BEGIN_OFFSET), sizeof(v))) return false;
    return v[0] == v[1];
}

static bool HasDockedChildren(U64 veh)
{
    U64 carried[2] = {};
    if (!SafeMemcpyPod(carried, (const void*)(veh + VEH_CARRIED_BEGIN_OFFSET), sizeof(carried))) return true;
    return carried[1] >= carried[0] && (carried[1] - carried[0]) >= 8u;
}

static bool HasSpaceReentryCapability(U64 veh)
{
    U64 vt = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_TYPE_PTR_OFFSET), &vt) || !IsPointerLikeX64(vt)) return false;
    uint8_t reentryFlag = 0;
    if (SafeReadPod((const uint8_t*)(vt + VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET), &reentryFlag) && reentryFlag != 0) {
        return true;
    }
    // Multi-stage rockets store orbital spacecraft stages in [vt+0x9F60..0x9F68] (stride 0x2A8, stage vt at +0x100; 0x692C10).
    U64 stages[2] = {};
    if (!SafeMemcpyPod(stages, (const void*)(vt + VEH_TYPE_SPACE_STAGES_BEGIN_OFFSET), sizeof(stages)) ||
        !IsPointerLikeX64(stages[0]) || stages[1] <= stages[0] ||
        ((stages[1] - stages[0]) % VEH_TYPE_SPACE_STAGE_STRIDE) != 0) {
        return false;
    }
    U64 count = (stages[1] - stages[0]) / VEH_TYPE_SPACE_STAGE_STRIDE;
    if (count > 32u) count = 32u;
    for (U64 i = 0; i < count; ++i) {
        U64 stageVt = 0;
        if (!SafeReadPod((const U64*)(stages[0] + i * VEH_TYPE_SPACE_STAGE_STRIDE + VEH_TYPE_SPACE_STAGE_VT_OFF), &stageVt) ||
            !IsPointerLikeX64(stageVt)) {
            continue;
        }
        uint8_t isShip = 0, isBigShip = 0, isStageReentry = 0;
        SafeReadPod((const uint8_t*)(stageVt + VEH_TYPE_SPACECRAFT_FLAG_OFFSET), &isShip);
        SafeReadPod((const uint8_t*)(stageVt + VEH_TYPE_SPACECRAFT_FLAG_OFFSET + 1u), &isBigShip);
        if ((isShip || isBigShip) &&
            SafeReadPod((const uint8_t*)(stageVt + VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET), &isStageReentry) &&
            isStageReentry != 0) {
            return true;
        }
    }
    return false;
}

static bool ExecuteSpaceDeorbitNow(U64 veh, uint8_t actionKind, int32_t flightState)
{
    if (flightState != 1) return false;
    const uint32_t kDeorbitProgressBits = 0x3F7FBE77u; // 0.999f bit-exact
    const int32_t targetOrbit = (actionKind == SPACE_ACT_REENTRY_TARGETED) ? -2 : -1;
    if (!SafeWritePod((uint32_t*)(veh + VEH_ROCKET_PROGRESS_OFFSET), kDeorbitProgressBits) ||
        !SafeWritePod((int32_t*)(veh + VEH_TARGET_ORBIT_INDEX_OFFSET), targetOrbit)) {
        return false;
    }
    const SpaceHasReentryFn hasReentry = g_testSpaceHasReentryFn
        ? g_testSpaceHasReentryFn
        : ((g_exeBase && g_exeBase[FN_SPACE_HAS_REENTRY_RVA] != 0)
               ? (SpaceHasReentryFn)(g_exeBase + FN_SPACE_HAS_REENTRY_RVA)
               : nullptr);
    const SpaceVehMutatorFn setupReentry = g_testSpaceSetupReentryFn
        ? g_testSpaceSetupReentryFn
        : ((g_exeBase && g_exeBase[FN_SPACE_SETUP_REENTRY_RVA] != 0)
               ? (SpaceVehMutatorFn)(g_exeBase + FN_SPACE_SETUP_REENTRY_RVA)
               : nullptr);
    const SpaceVehMutatorFn setupDeorbit = g_testSpaceSetupDeorbitFn
        ? g_testSpaceSetupDeorbitFn
        : ((g_exeBase && g_exeBase[FN_SPACE_SETUP_DEORBIT_RVA] != 0)
               ? (SpaceVehMutatorFn)(g_exeBase + FN_SPACE_SETUP_DEORBIT_RVA)
               : nullptr);
    if (hasReentry && hasReentry(veh) != 0 && setupReentry) setupReentry(veh);
    if (setupDeorbit) setupDeorbit(veh);
    return true;
}

static bool IsVehicleAtCoWorkplace(U64 veh)
{
    U64 wp = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_STOPPED_BLD_OFFSET), &wp) || wp == 0) return false;
    if (!IsPointerLikeX64(wp)) return false;
    U64 bt = 0;
    if (!SafeReadPod((const U64*)(wp + BLD_TYPE_OFFSET), &bt) || !IsPointerLikeX64(bt)) return false;
    int32_t bldCat = 0;
    if (!SafeReadPod((const int32_t*)(bt + BLD_TYPE_CAT_OFF), &bldCat)) return false;
    return bldCat == (int32_t)BLD_CAT_ROAD_CO || bldCat == (int32_t)BLD_CAT_RAIL_CO;
}

static bool ExecuteSpaceFlightActionNow(U64 veh, uint8_t actionKind, uint8_t variant)
{
    U64 vt = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_TYPE_PTR_OFFSET), &vt) || !Ref_IsSpaceVehicleType(vt)) return false;
    U64 curBld = 0;
    U64 parentPtr = 0;
    U64 linkPtr = 0;
    int32_t flightState = 0;
    int32_t targetOrbitIdx = 0;
    float progress = 0.0f;
    // Match 0x813BB6..0x813BE0 + 0x81924F/0x819500: must be airborne/in-orbit (not on pad or carried),
    // with no docked children (+0x488..+0x490), not docked (+0x4A0), and empty trajectory (+0x738).
    if (!SafeReadPod((const U64*)(veh + VEH_CUR_BLD_OFFSET), &curBld) || curBld != 0) return false;
    if (!SafeReadPod((const U64*)(veh + VEH_PARENT_PTR_OFFSET), &parentPtr) || parentPtr != 0) return false;
    if (HasDockedChildren(veh)) return false;
    if (!SafeReadPod((const U64*)(veh + VEH_LINK_PTR_OFFSET), &linkPtr) || linkPtr != 0) return false;
    if (!IsVehicleTrajectoryEmpty(veh)) return false;
    if (!SafeReadPod((const int32_t*)(veh + VEH_ROCKET_FLIGHT_STATE_OFFSET), &flightState) ||
        !SafeReadPod((const int32_t*)(veh + VEH_TARGET_ORBIT_INDEX_OFFSET), &targetOrbitIdx) ||
        !SafeReadPod((const float*)(veh + VEH_ROCKET_PROGRESS_OFFSET), &progress)) {
        return false;
    }
    const bool activeTransferOrReentry = (!isfinite(progress) || progress < 1.0f || flightState == 2);
    if (actionKind == SPACE_ACT_REENTRY_TARGETED) {
        if (flightState != 1) return false;
        // Match 0x816C40 & 0x819289: reject when already reentering (-2) OR already deorbiting (-1).
        if (activeTransferOrReentry && (targetOrbitIdx == -2 || targetOrbitIdx == -1)) return false;
        if (!HasSpaceReentryCapability(veh)) return false;
        return ExecuteSpaceDeorbitNow(veh, actionKind, flightState);
    }
    if (actionKind == SPACE_ACT_DEORBIT) {
        if (flightState != 1) return false;
        if (activeTransferOrReentry && targetOrbitIdx == -1) return false;
        return ExecuteSpaceDeorbitNow(veh, actionKind, flightState);
    }
    if (actionKind == SPACE_ACT_ABORT) {
        if (flightState == 1 || flightState == 10 || flightState == 11) return false;
        if (activeTransferOrReentry && targetOrbitIdx == -1) return false;
        const int32_t abortState = 10 + (int32_t)(variant & 1u);
        return SafeWritePod((int32_t*)(veh + VEH_ROCKET_FLIGHT_STATE_OFFSET), abortState);
    }
    return false;
}

static bool ExecuteVehicleReverseOrTurnNow(U64 veh, uint8_t actionKind)
{
    U64 vt = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_TYPE_PTR_OFFSET), &vt)) return false;
    if (vt != 0 && (!IsPointerLikeX64(vt) || Ref_IsSpaceVehicleType(vt))) return false;
    int32_t cat = 0;
    if (vt != 0 && !SafeReadPod((const int32_t*)(vt + VEH_TYPE_CATEGORY_OFFSET), &cat)) return false;
    U64 bayTarget = 0;
    U64 curBld = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_BAY_TARGET_BLD_OFFSET), &bayTarget) ||
        !SafeReadPod((const U64*)(veh + VEH_CUR_BLD_OFFSET), &curBld) ||
        bayTarget != 0 || curBld != 0) {
        return false;
    }
    if (actionKind == SPACE_ACT_VEH_CABLEWAY_REVERSE) {
        if (vt == 0 || cat != 6) return false;
        const uint32_t kCablewayReverseTimerBits = 0x41A00000u; // 20.0f
        return SafeWritePod((uint32_t*)(veh + VEH_CABLEWAY_REVERSE_TIMER_OFF), kCablewayReverseTimerBits);
    }
    if (vt != 0 && cat == 6) return false;
    uint8_t turnReq = 0;
    if (!SafeReadPod((const uint8_t*)(veh + VEH_TURN_AROUND_REQ_OFFSET), &turnReq) || turnReq != 0) return false;
    if (IsVehicleAtCoWorkplace(veh)) return false;
    const uint8_t one = 1u;
    return SafeWritePod((uint8_t*)(veh + VEH_TURN_AROUND_REQ_OFFSET), one);
}

static bool IsRailOrTramVehicle(U64 veh)
{
    U64 vt = 0;
    int32_t cat = 0;
    return SafeReadPod((const U64*)(veh + VEH_TYPE_PTR_OFFSET), &vt) && IsPointerLikeX64(vt) &&
           SafeReadPod((const int32_t*)(vt + VEH_TYPE_CATEGORY_OFFSET), &cat) && (cat == 4 || cat == 5);
}

static bool ExecuteTrainFlagActionNow(U64 veh, uint8_t actionKind, uint8_t variant)
{
    if (!IsRailOrTramVehicle(veh)) return false;
    const unsigned off = (actionKind == SPACE_ACT_TRAIN_MANUAL_STOP)
        ? VEH_RAIL_MANUAL_STOP_OFF
        : VEH_RAIL_IGNORE_RED_SIGNAL_OFF;
    const uint8_t val = (uint8_t)(variant & 1u);
    return SafeWritePod((uint8_t*)(veh + off), val);
}

static bool ExecuteSpaceActionNow(U64 veh, uint8_t actionKind, uint8_t variant)
{
    if (!IsPointerLikeX64(veh)) return false;
    if (actionKind >= SPACE_ACT_REENTRY_TARGETED && actionKind <= SPACE_ACT_ABORT) {
        return ExecuteSpaceFlightActionNow(veh, actionKind, variant);
    }
    if (actionKind == SPACE_ACT_VEH_CABLEWAY_REVERSE || actionKind == SPACE_ACT_VEH_TURN_AROUND) {
        return ExecuteVehicleReverseOrTurnNow(veh, actionKind);
    }
    if (actionKind == SPACE_ACT_TRAIN_MANUAL_STOP || actionKind == SPACE_ACT_TRAIN_IGNORE_RED) {
        return ExecuteTrainFlagActionNow(veh, actionKind, variant);
    }
    return false;
}

static bool SafeExecuteSpaceActionNow(U64 veh, uint8_t actionKind, uint8_t variant)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ok = ExecuteSpaceActionNow(veh, actionKind, variant);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool SafeRefVehicle(U64 veh, RouteRef& outRef)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ok = Ref_Vehicle(veh, outRef);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static U64 SafeRefVehicleAt(const RouteRef& ref)
{
    U64 veh = 0;
    DiagLog_BeginSafeSeh();
    __try {
        veh = Ref_VehicleAt(ref);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        veh = 0;
    }
    DiagLog_EndSafeSeh();
    return veh;
}

static bool ResolveReverseOrTurnSiteAction(U64 veh, uint8_t& outActionKind, bool& outStationErr)
{
    outStationErr = false;
    U64 vt = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_TYPE_PTR_OFFSET), &vt)) return false;
    if (vt != 0 && (!IsPointerLikeX64(vt) || Ref_IsSpaceVehicleType(vt))) return false;
    int32_t cat = 0;
    if (vt != 0 && !SafeReadPod((const int32_t*)(vt + VEH_TYPE_CATEGORY_OFFSET), &cat)) return false;
    U64 bayTarget = 0;
    U64 curBld = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_BAY_TARGET_BLD_OFFSET), &bayTarget) ||
        !SafeReadPod((const U64*)(veh + VEH_CUR_BLD_OFFSET), &curBld)) {
        return false;
    }
    if (vt != 0 && cat == 6) {
        if (bayTarget != 0 || curBld != 0) {
            outStationErr = true;
            return false;
        }
        outActionKind = SPACE_ACT_VEH_CABLEWAY_REVERSE;
        return true;
    }
    uint8_t turnReq = 0;
    if (!SafeReadPod((const uint8_t*)(veh + VEH_TURN_AROUND_REQ_OFFSET), &turnReq) || turnReq != 0) {
        return false;
    }
    if (bayTarget != 0 || curBld != 0 || IsVehicleAtCoWorkplace(veh)) {
        outStationErr = true;
        return false;
    }
    outActionKind = SPACE_ACT_VEH_TURN_AROUND;
    return true;
}

static bool ResolveSpaceSiteAction(U64 veh, int siteKind, bool hasExplicitVariant, uint8_t explicitVariant,
                                   uint8_t& outActionKind, uint8_t& outVariant, bool& outStationErr)
{
    outActionKind = 0;
    outVariant = 0;
    outStationErr = false;
    if (siteKind == SPACE_SITE_REENTRY_TARGETED) {
        outActionKind = SPACE_ACT_REENTRY_TARGETED;
        return true;
    }
    if (siteKind == SPACE_SITE_DEORBIT_OR_ABORT) {
        int32_t flightState = 0;
        if (!SafeReadPod((const int32_t*)(veh + VEH_ROCKET_FLIGHT_STATE_OFFSET), &flightState)) return false;
        outActionKind = (flightState == 1) ? (uint8_t)SPACE_ACT_DEORBIT : (uint8_t)SPACE_ACT_ABORT;
        if (outActionKind == SPACE_ACT_ABORT) {
            uint32_t vehId = 0;
            SafeReadPod((const uint32_t*)(veh + VEH_ID_OFFSET), &vehId);
            outVariant = hasExplicitVariant ? (uint8_t)(explicitVariant & 1u)
                                            : (uint8_t)(((unsigned)GetTickCount() ^ vehId) & 1u);
        }
        return true;
    }
    if (siteKind == SPACE_SITE_VEH_REVERSE_OR_TURN) {
        return ResolveReverseOrTurnSiteAction(veh, outActionKind, outStationErr);
    }
    if (siteKind == SPACE_SITE_TRAIN_MANUAL_STOP || siteKind == SPACE_SITE_TRAIN_IGNORE_RED) {
        if (!IsRailOrTramVehicle(veh)) return false;
        const unsigned off = (siteKind == SPACE_SITE_TRAIN_MANUAL_STOP)
            ? VEH_RAIL_MANUAL_STOP_OFF
            : VEH_RAIL_IGNORE_RED_SIGNAL_OFF;
        uint8_t curVal = 0;
        if (!SafeReadPod((const uint8_t*)(veh + off), &curVal)) return false;
        outActionKind = (siteKind == SPACE_SITE_TRAIN_MANUAL_STOP)
            ? (uint8_t)SPACE_ACT_TRAIN_MANUAL_STOP
            : (uint8_t)SPACE_ACT_TRAIN_IGNORE_RED;
        outVariant = (curVal == 0u) ? 1u : 0u;
        return true;
    }
    return false;
}

static bool HandleSpaceAction(U64 veh, int siteKind, bool hasExplicitVariant, uint8_t explicitVariant,
                              bool* outStationErr)
{
    g_lastSpaceActionStationError = false;
    if (outStationErr) *outStationErr = false;
    const bool lobbyActive = SaveSync_IsWaitingLobbyActive() ||
                             (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE && SaveSync_IsWorldLoaded());
    if (lobbyActive) {
        SaveSync_NotifyWaitingLobbyActionBlocked();
        return false;
    }
    if (!IsPointerLikeX64(veh)) return false;
    if (siteKind < SPACE_SITE_REENTRY_TARGETED || siteKind > SPACE_SITE_TRAIN_IGNORE_RED) return false;
    if (TwoStates_IsActive()) {
        const bool isSpaceSite = (siteKind == SPACE_SITE_REENTRY_TARGETED || siteKind == SPACE_SITE_DEORBIT_OR_ABORT);
        const char* reason = isSpaceSite
            ? Tr("управление чужой ракетой / космическим аппаратом", "controlling a foreign rocket / spacecraft")
            : Tr("управление чужим транспортом", "controlling a foreign vehicle");
        if (!TwoStates_CheckVehicleControlAllowed((const BYTE*)veh, reason)) {
            return false;
        }
    }
    uint8_t actionKind = 0;
    uint8_t variant = 0;
    bool stationErr = false;
    if (!ResolveSpaceSiteAction(veh, siteKind, hasExplicitVariant, explicitVariant, actionKind, variant, stationErr)) {
        g_lastSpaceActionStationError = stationErr;
        if (outStationErr) *outStationErr = stationErr;
        return false;
    }
    if (!Commands_TakeUi()) {
        return SafeExecuteSpaceActionNow(veh, actionKind, variant);
    }
    LsSpaceActionCmd cmd = {};
    if (!SafeRefVehicle(veh, cmd.vehicle)) return false;
    cmd.actionKind = actionKind;
    cmd.variant = variant;
    Commands_Submit(LS_CMD_SPACE_ACTION, &cmd, sizeof(cmd));
    return true;
}

static uint8_t __fastcall H_SpaceAction(U64 veh, int siteKind)
{
    bool stationErr = false;
    HandleSpaceAction(veh, siteKind, false, 0, &stationErr);
    return stationErr ? 1u : 0u;
}

bool GameCalls_ApplySpaceActionCommand(const void* data, size_t size)
{
    if (!data || size != sizeof(LsSpaceActionCmd)) return false;
    LsSpaceActionCmd cmd = {};
    memcpy(&cmd, data, sizeof(cmd));
    if (cmd.actionKind < SPACE_ACT_REENTRY_TARGETED || cmd.actionKind > SPACE_ACT_TRAIN_IGNORE_RED) return false;
    const U64 veh = SafeRefVehicleAt(cmd.vehicle);
    if (!veh) {
        Logf("republicmp  GAME CALL: space action (%u) - vehicle is gone", (unsigned)cmd.actionKind);
        return true;
    }
    if (!CheckReplaySpaceVehicleOwner(veh)) {
        Logf("republicmp  GAME CALL: space action (%u) refused (foreign vehicle owner)", (unsigned)cmd.actionKind);
        return true;
    }
    const bool ok = SafeExecuteSpaceActionNow(veh, cmd.actionKind, cmd.variant);
    Logf("republicmp  GAME CALL: space action (%u): %s", (unsigned)cmd.actionKind, ok ? "made" : "skipped");
    return true;
}

bool GameCalls_CaptureSpaceActionForTest(unsigned long long veh, int siteKind, unsigned char abortVariant)
{
    return HandleSpaceAction(veh, siteKind, true, abortVariant, nullptr);
}

bool GameCalls_GetLastSpaceActionStationErrorForTest()
{
    return g_lastSpaceActionStationError;
}

void GameCalls_SetSpaceActionFnsForTest(unsigned char (*hasReentry)(unsigned long long),
                                        void (*setupReentry)(unsigned long long),
                                        void (*setupDeorbit)(unsigned long long))
{
    g_testSpaceHasReentryFn = hasReentry;
    g_testSpaceSetupReentryFn = setupReentry;
    g_testSpaceSetupDeorbitFn = setupDeorbit;
}

static bool ValidateSpaceActionSite(unsigned siteRva, const BYTE* expect,
                                    const BYTE* spaceRelay, const char* name, size_t len = 22u)
{
    if (!g_exeBase || !spaceRelay || (len != 19u && len != 22u && len != 23u)) return false;
    BYTE* at = g_exeBase + siteRva;
    if (!SafeBytesMatch(at, expect, len)) {
        Logf("republicmp  GAME CALL: space site 0x%X (%s) differs - left alone", siteRva, name);
        return false;
    }
    const size_t jmpEndOff = (len == 23u) ? 22u : 18u;
    const long long callRel = (long long)spaceRelay - (long long)(at + 13);
    const long long jmpRel = (long long)(g_exeBase + SITE_SPACE_VEH_WIN_EXIT_RVA) - (long long)(at + jmpEndOff);
    if (callRel < INT_MIN || callRel > INT_MAX || jmpRel < INT_MIN || jmpRel > INT_MAX) {
        Logf("republicmp  GAME CALL: space site 0x%X (%s) relay out of range", siteRva, name);
        return false;
    }
    if (len == 23u) {
        const long long popupRel = (long long)SITE_VEH_WIN_STATION_ERR_POPUP_RVA - (long long)(siteRva + 17u);
        if (popupRel < -128 || popupRel > 127) {
            Logf("republicmp  GAME CALL: space site 0x%X (%s) popup rel8 out of range", siteRva, name);
            return false;
        }
    }
    return true;
}

static bool WriteSpaceActionPatch(unsigned siteRva, uint32_t siteKind, const BYTE* spaceRelay, size_t len)
{
    if (!g_exeBase || !spaceRelay || (len != 19u && len != 22u && len != 23u)) return false;
    BYTE* at = g_exeBase + siteRva;
    BYTE patch[23];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0x49;
    patch[1] = 0x8B;
    patch[2] = 0xCF;
    patch[3] = 0xBA; // mov rcx, r15 ; mov edx, siteKind
    memcpy(patch + 4, &siteKind, 4);
    patch[8] = 0xE8; // call spaceRelay
    const int callRel32 = (int)((long long)spaceRelay - (long long)(at + 13));
    memcpy(patch + 9, &callRel32, 4);

    size_t jmpOff = 13u;
    if (len == 23u) {
        const long long popupRel = (long long)SITE_VEH_WIN_STATION_ERR_POPUP_RVA - (long long)(siteRva + 17u);
        patch[13] = 0x84; // test al, al
        patch[14] = 0xC0;
        patch[15] = 0x75; // jnz SITE_VEH_WIN_STATION_ERR_POPUP_RVA
        patch[16] = (BYTE)(int8_t)popupRel;
        jmpOff = 17u;
    }
    patch[jmpOff] = 0xE9; // jmp SITE_SPACE_VEH_WIN_EXIT_RVA
    const int jmpRel32 = (int)((long long)(g_exeBase + SITE_SPACE_VEH_WIN_EXIT_RVA) - (long long)(at + jmpOff + 5u));
    memcpy(patch + jmpOff + 1u, &jmpRel32, 4);

    DWORD prot = 0;
    if (!VirtualProtect(at, len, PAGE_EXECUTE_READWRITE, &prot)) return false;
    memcpy(at, patch, len);
    VirtualProtect(at, len, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), at, len);
    return true;
}

struct InlineSpaceActionSpec {
    unsigned siteRva;
    uint32_t siteKind;
    size_t   patchLen;
};

static const InlineSpaceActionSpec kSpaceFlightPatchSpecs[2] = {
    { SITE_SPACE_REENTRY_PATCH_RVA,       SPACE_SITE_REENTRY_TARGETED, sizeof(kSpaceReentryExpect) },
    { SITE_SPACE_DEORBIT_ABORT_PATCH_RVA, SPACE_SITE_DEORBIT_OR_ABORT, sizeof(kSpaceDeorbitAbortExpect) },
};

static const InlineSpaceActionSpec kVehicleInlinePatchSpecs[3] = {
    { SITE_VEH_WIN_REVERSE_TURN_PATCH_RVA, SPACE_SITE_VEH_REVERSE_OR_TURN, sizeof(kVehReverseTurnExpect) },
    { SITE_VEH_WIN_TRAIN_STOP_PATCH_RVA,   SPACE_SITE_TRAIN_MANUAL_STOP,   sizeof(kTrainManualStopExpect) },
    { SITE_VEH_WIN_IGNORE_RED_PATCH_RVA,   SPACE_SITE_TRAIN_IGNORE_RED,    sizeof(kTrainIgnoreRedExpect) },
};

static bool ValidateInlineActionGroup(const BYTE* spaceRelay, bool vehicleGroup)
{
    if (!vehicleGroup) {
        return ValidateSpaceActionSite(SITE_SPACE_REENTRY_PATCH_RVA, kSpaceReentryExpect,
                                       spaceRelay, "reentry", sizeof(kSpaceReentryExpect)) &&
               ValidateSpaceActionSite(SITE_SPACE_DEORBIT_ABORT_PATCH_RVA, kSpaceDeorbitAbortExpect,
                                       spaceRelay, "deorbit/abort", sizeof(kSpaceDeorbitAbortExpect));
    }
    return ValidateSpaceActionSite(SITE_VEH_WIN_REVERSE_TURN_PATCH_RVA, kVehReverseTurnExpect,
                                   spaceRelay, "veh_reverse_or_turn", sizeof(kVehReverseTurnExpect)) &&
           ValidateSpaceActionSite(SITE_VEH_WIN_TRAIN_STOP_PATCH_RVA, kTrainManualStopExpect,
                                   spaceRelay, "train_manual_stop", sizeof(kTrainManualStopExpect)) &&
           ValidateSpaceActionSite(SITE_VEH_WIN_IGNORE_RED_PATCH_RVA, kTrainIgnoreRedExpect,
                                   spaceRelay, "train_ignore_red", sizeof(kTrainIgnoreRedExpect));
}

static int InstallInlineActionGroup(const BYTE* spaceRelay, bool vehicleGroup)
{
    if (!ValidateInlineActionGroup(spaceRelay, vehicleGroup)) return 0;
    const InlineSpaceActionSpec* specs = vehicleGroup ? kVehicleInlinePatchSpecs : kSpaceFlightPatchSpecs;
    const size_t count = vehicleGroup ? 3u : 2u;
    int patched = 0;
    for (size_t i = 0; i < count; ++i) {
        if (WriteSpaceActionPatch(specs[i].siteRva, specs[i].siteKind, spaceRelay, specs[i].patchLen)) {
            ++patched;
        }
    }
    return patched;
}

static int InstallSpaceActionPatches(const BYTE* spaceRelay)
{
    return InstallInlineActionGroup(spaceRelay, false) + InstallInlineActionGroup(spaceRelay, true);
}

static bool InstallInlinePatchGroupForTest(BYTE* testSpaceRelay, bool vehicleGroup)
{
    if (!g_exeBase || !testSpaceRelay) return false;
    EmitAbsJump14(testSpaceRelay, (void*)&H_SpaceAction);
    const int expected = vehicleGroup ? 3 : 2;
    return InstallInlineActionGroup(testSpaceRelay, vehicleGroup) == expected;
}

bool GameCalls_InstallSpaceActionPatchesForTest(BYTE* testSpaceRelay)
{
    return InstallInlinePatchGroupForTest(testSpaceRelay, false);
}

bool GameCalls_InstallVehicleInlinePatchesForTest(BYTE* testSpaceRelay)
{
    return InstallInlinePatchGroupForTest(testSpaceRelay, true);
}

static void EmitSiteRelay(BYTE* r, const GameCallSite& site, void* to)
{
    static const BYTE kDepotUncouplePrefix[6] = { 0x4D, 0x89, 0xF8, 0x4D, 0x89, 0xF1 };
    static const BYTE kCancelCrimePrefix[6]   = { 0x4D, 0x89, 0xE0, 0x4D, 0x89, 0xF1 };
    static const BYTE kDoFindConnPrefix[6]    = { 0x4C, 0x89, 0xF2, 0x4D, 0x89, 0xE8 };
    if (IsReturnSkipSite(site.special)) {
        // CALL_ADD_BORDER_STOP (0x81873A / 0x818A2C) holds the vehicle window pointer in r14
        // (0x818729/0x818A1B: mov r8d, [r14+0x264]); CALL_INVITE_CITIZENS (0x734FDE..0x735C0E)
        // holds the residential building pointer in r12.
        // mov r9, r14 (4D 89 F1) for border-stop sites; mov r9, r12 (4D 89 E1) otherwise.
        // add qword ptr [rsp], skipImm32 (48 81 04 24 <imm32>)
        // jmp qword ptr [rip+0] (FF 25 00 00 00 00 <abs64>)
        r[0] = 0x4D;
        r[1] = 0x89;
        r[2] = (site.special == CALL_ADD_BORDER_STOP) ? 0xF1 : 0xE1;
        r[3] = 0x48; r[4] = 0x81; r[5] = 0x04; r[6] = 0x24;
        const unsigned skip = site.result;
        memcpy(r + 7, &skip, 4);
        r[11] = 0xFF; r[12] = 0x25; r[13] = r[14] = r[15] = r[16] = 0;
        memcpy(r + 17, &to, 8);
    } else if (site.special == CALL_DEPOT_ROW_UNCOUPLE) {
        EmitRelay20(r, kDepotUncouplePrefix, to);
    } else if (site.special == CALL_CANCEL_CRIME_ASSIGN) {
        EmitRelay20(r, kCancelCrimePrefix, to);
    } else if (site.special == CALL_DO_FIND_CONNECTIONS) {
        EmitRelay20(r, kDoFindConnPrefix, to);
    } else {
        EmitAbsJump14(r, to);
    }
}

bool GameCalls_Install()
{
    static const auto thunks = MakeThunks(std::make_index_sequence<SITE_COUNT>());
    static const auto thunksF4 = MakeThunksF4(std::make_index_sequence<SITE_COUNT>());
    static const auto thunksFloatRet = MakeThunksFloatRet(std::make_index_sequence<SITE_COUNT>());
    static_assert((SITE_COUNT + 1) * 32 <= 16384, "kSites relay allocation overflow");
    BYTE* relay = AllocNear(g_exeBase, 16384);
    if (!relay) {
        Logf("republicmp  GAME CALL: no relay page near the executable - window buttons are not shared");
        return false;
    }
    DWORD old;
    VirtualProtect(relay, (SITE_COUNT + 1) * 32, PAGE_EXECUTE_READWRITE, &old);
    for (size_t i = 0; i < SITE_COUNT; i++) {
        BYTE* r = relay + i * 32;
        void* to = (kSites[i].special == CALL_SET_FOR_BIO)
            ? thunksFloatRet[i]
            : (Float4(kSites[i]) ? thunksF4[i] : thunks[i]);
        EmitSiteRelay(r, kSites[i], to);
    }
    BYTE* spaceRelay = relay + SITE_COUNT * 32;
    EmitAbsJump14(spaceRelay, (void*)&H_SpaceAction);
    VirtualProtect(relay, (SITE_COUNT + 1) * 32, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), relay, (SITE_COUNT + 1) * 32);
    int on = 0;
    for (size_t i = 0; i < SITE_COUNT; i++) {
        BYTE* at = g_exeBase + kSites[i].site;
        int rel = 0;
        memcpy(&rel, at + 1, 4);
        if (at[0] != 0xE8 || kSites[i].site + 5 + rel != kSites[i].target) {
            Logf("republicmp  GAME CALL: site 0x%X (%s) differs - left alone", kSites[i].site, kSites[i].name);
            continue;
        }
        long long to = (long long)(relay + i * 32) - (long long)(at + 5);
        if (to < INT_MIN || to > INT_MAX) continue;
        unsigned char call[5] = { 0xE8 };
        int rel32 = (int)to;
        memcpy(call + 1, &rel32, 4);
        DWORD prot;
        VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &prot);
        memcpy(at, call, 5);
        VirtualProtect(at, 5, prot, &prot);
        FlushInstructionCache(GetCurrentProcess(), at, 5);
        on++;
    }
    const int spacePatched = InstallSpaceActionPatches(spaceRelay);
    if (g_exeBase && !InstallInlineHook(g_exeBase + RVA_OFFICE_QUEUE_REORDER, (void*)&H_OfficeQueueReorder,
                                        (void**)&g_origOfficeQueueReorder, kOfficeReorderExpect,
                                        sizeof(kOfficeReorderExpect), "republicmp office_queue_reorder")) {
        Logf("republicmp  GAME CALL: office_queue_reorder hook left uninstalled");
    }
    Logf("republicmp  GAME CALL: %d of %d window call sites relayed (%d of 5 vehicle/space inline action sites)",
         on, (int)SITE_COUNT, spacePatched);
    return on == (int)SITE_COUNT && spacePatched == 5;
}

bool GameCalls_HasCallSiteForTest(unsigned atSiteRva, unsigned targetRoutineRva)
{
    for (size_t i = 0; i < SITE_COUNT; ++i) {
        if (kSites[i].site == atSiteRva && kSites[i].target == targetRoutineRva) return true;
    }
    return false;
}

static int FindSiteIndexByRva(unsigned atSiteRva)
{
    for (size_t i = 0; i < SITE_COUNT; ++i) {
        if (kSites[i].site == atSiteRva) return (int)i;
    }
    return -1;
}

const char* GameCalls_GetSiteSchemaForTest(unsigned atSiteRva)
{
    const int idx = FindSiteIndexByRva(atSiteRva);
    return (idx >= 0) ? kSites[idx].schema : nullptr;
}

bool GameCalls_CheckTwoStatesArgsForTest(unsigned atSiteRva, const unsigned long long* args)
{
    const int idx = FindSiteIndexByRva(atSiteRva);
    if (idx < 0 || !args) return false;
    U64 prepared[MAX_ARGS] = {};
    GameCallMsg m = {};
    if (CaptureSiteArgs((unsigned)idx, args, prepared, m) != nullptr) return false;
    return CheckTwoStatesArgsAllowed(m, prepared);
}

bool GameCalls_CaptureAndRebuildForTest(unsigned atSiteRva, const unsigned long long* inArgs, unsigned long long* outArgs)
{
    const int idx = FindSiteIndexByRva(atSiteRva);
    if (idx < 0 || !inArgs || !outArgs) return false;
    U64 prepared[MAX_ARGS] = {};
    GameCallMsg m = {};
    if (CaptureSiteArgs((unsigned)idx, inArgs, prepared, m) != nullptr) return false;
    return Rebuild(m, outArgs) == nullptr;
}

bool GameCalls_CaptureMsgForTest(unsigned atSiteRva, const unsigned long long* inArgs,
                                 void* outMsg, size_t maxBytes, size_t* outSize)
{
    const int idx = FindSiteIndexByRva(atSiteRva);
    if (idx < 0 || !inArgs || !outMsg || maxBytes < sizeof(GameCallMsg)) return false;
    U64 prepared[MAX_ARGS] = {};
    GameCallMsg m = {};
    if (CaptureSiteArgs((unsigned)idx, inArgs, prepared, m) != nullptr) return false;
    memcpy(outMsg, &m, sizeof(m));
    if (outSize) *outSize = sizeof(m);
    return true;
}

bool GameCalls_RunSiteWithRetAddrForTest(unsigned atSiteRva, const unsigned long long* args,
                                         unsigned long long* outRet, unsigned long long* inOutRetAddr)
{
    const int idx = FindSiteIndexByRva(atSiteRva);
    if (idx < 0 || !args) return false;
    uintptr_t retAddr = inOutRetAddr ? (uintptr_t)*inOutRetAddr : 0;
    const U64 ret = Run((unsigned)idx, args, inOutRetAddr ? &retAddr : nullptr);
    if (outRet) *outRet = ret;
    if (inOutRetAddr) *inOutRetAddr = (unsigned long long)retAddr;
    return true;
}

bool GameCalls_RunSiteForTest(unsigned atSiteRva, const unsigned long long* args, unsigned long long* outRet)
{
    return GameCalls_RunSiteWithRetAddrForTest(atSiteRva, args, outRet, nullptr);
}

bool GameCalls_BuildRelayStubForTest(unsigned atSiteRva, void* targetFn, BYTE outStub[32])
{
    const int idx = FindSiteIndexByRva(atSiteRva);
    if (idx < 0 || !outStub) return false;
    memset(outStub, 0, 32);
    EmitSiteRelay(outStub, kSites[idx], targetFn);
    return true;
}

static int FindSmokeInviteSiteIndex(unsigned mode)
{
    for (size_t i = 0; i < SITE_COUNT; ++i) {
        if (kSites[i].special == CALL_INVITE_CITIZENS && kSites[i].worldPointer == mode) {
            return (int)i;
        }
    }
    return -1;
}

static bool HasSmokeInviteFunds(U64 world, int stateOwner, unsigned mode)
{
    int freeMoney = 0;
    (void)SafeReadPod((const int*)(world + WORLD_UNLIMITED_MONEY_OFFSET), &freeMoney);
    if (freeMoney != 0) return true;
    double balance = 0.0;
    if (mode != 0 && TwoStates_IsActive()) {
        balance = TwoStates_GetRubles(stateOwner);
    } else if (mode == 0 && TwoStates_IsActive()) {
        balance = TwoStates_GetDollars(stateOwner);
    } else {
        const unsigned off = (mode == 0) ? WORLD_USD_OFFSET : WORLD_RUB_OFFSET;
        (void)SafeReadPod((const double*)(world + off), &balance);
    }
    return isfinite(balance) && balance >= 500.0;
}

static bool TryGetSmokeResidentialFreeFlats(U64 bld, int stateOwner, bool twoStatesActive, int* outFreeFlats)
{
    if (!IsPointerLikeX64(bld)) return false;
    float progress = 0.0f;
    if (!SafeReadPod((const float*)(bld + BLD_PROGRESS_OFFSET), &progress) || !(progress >= 1.0f)) return false;
    unsigned char isDemol = 1u;
    if (!SafeReadPod((const unsigned char*)(bld + BLD_IS_DEMOLITION_SITE_OFFSET), &isDemol) || isDemol != 0u) return false;

    U64 bldType = 0;
    U64 resSpec = 0;
    int cat = -1;
    if (!SafeReadPod((const U64*)(bld + BLD_TYPE_OFFSET), &bldType) || !IsPointerLikeX64(bldType)) return false;
    if (!SafeReadPod((const int*)(bldType + BLD_TYPE_CAT_OFF), &cat) || cat != BLD_CAT_RESIDENTIAL) return false;
    if (!SafeReadPod((const U64*)(bldType + BLD_TYPE_RES_SPEC_PTR_OFF), &resSpec) || !IsPointerLikeX64(resSpec)) return false;

    float maxFlatsF = 0.0f;
    if (!SafeReadPod((const float*)(resSpec + RES_SPEC_MAX_FLATS_FLOAT_OFF), &maxFlatsF) ||
        !isfinite(maxFlatsF) || maxFlatsF < 2.0f || maxFlatsF >= 10000.0f) {
        return false;
    }
    const int maxFlats = static_cast<int>(maxFlatsF);

    if (twoStatesActive) {
        float bx = 0.0f;
        float bz = 0.0f;
        if (!SafeReadPod((const float*)(bld + OBJ_POS_OFFSET), &bx) ||
            !SafeReadPod((const float*)(bld + OBJ_POS_OFFSET + 8), &bz)) {
            return false;
        }
        if (TwoStates_GetBuildingOwner(TwoStates_BuildingPosKey(bx, bz), bx, bz) != stateOwner) {
            return false;
        }
    }

    U64 cVec[2] = {};
    if (!SafeMemcpyPod(cVec, (const void*)(bld + BLD_CITIZENS_BEGIN_OFF), sizeof(cVec))) return false;
    int currentIndependent = 0;
    if (cVec[0] != 0 || cVec[1] != 0) {
        if (!IsPointerLikeX64(cVec[0]) || cVec[1] < cVec[0] ||
            ((cVec[1] - cVec[0]) % sizeof(U64)) != 0 ||
            ((cVec[1] - cVec[0]) / sizeof(U64)) > 4096u) {
            return false;
        }
        const U64 citCount = (cVec[1] - cVec[0]) / sizeof(U64);
        for (U64 ci = 0; ci < citCount; ++ci) {
            U64 cit = 0;
            U64 parent = 0;
            if (SafeReadPod((const U64*)(cVec[0] + ci * sizeof(U64)), &cit) &&
                IsPointerLikeX64(cit) &&
                SafeReadPod((const U64*)(cit + CIT_PARENT_PTR_OFF), &parent) &&
                parent == 0) {
                ++currentIndependent;
            }
        }
    }
    const int freeFlats = maxFlats - currentIndependent;
    if (freeFlats < 2) return false;
    if (outFreeFlats) *outFreeFlats = freeFlats;
    return true;
}

static bool SafeCaptureSmokeCall(unsigned siteIdx, const U64* args, GameCallMsg* outMsg)
{
    if (!args || !outMsg) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ok = (Capture(siteIdx, args, *outMsg) == nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

bool GameCalls_SubmitSmokeInviteCitizens(int stateOwner, unsigned mode, int* outFreeFlats)
{
    if (outFreeFlats) *outFreeFlats = 0;
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || mode > 3u) return false;
    if (stateOwner != 1 && stateOwner != 2) return false;
    const int siteIdx = FindSmokeInviteSiteIndex(mode);
    if (siteIdx < 0) return false;

    const U64 world = (U64)World();
    if (!HasSmokeInviteFunds(world, stateOwner, mode)) return false;

    U64 bVec[2] = {};
    U64 bCount = 0;
    if (!ReadPtrVectorRange((U64)(g_exeBase + VEC_BUILDINGS_BEGIN_RVA), bVec, bCount)) return false;
    const U64 limit = (bCount < 16384u) ? bCount : 16384u;
    const bool twoStatesActive = TwoStates_IsActive();

    U64 chosenBld = 0;
    int chosenFreeFlats = 0;
    for (U64 i = 0; i < limit; ++i) {
        U64 b = 0;
        if (!SafeReadPod((const U64*)(bVec[0] + i * sizeof(U64)), &b)) continue;
        int freeFlats = 0;
        if (TryGetSmokeResidentialFreeFlats(b, stateOwner, twoStatesActive, &freeFlats)) {
            chosenBld = b;
            chosenFreeFlats = freeFlats;
            break;
        }
    }
    if (!chosenBld) return false;

    const U64 args[MAX_ARGS] = { world, 0, 0, chosenBld, 0, 0, 0 };
    GameCallMsg msg = {};
    if (!SafeCaptureSmokeCall(static_cast<unsigned>(siteIdx), args, &msg)) return false;
    if (!Commands_Capturing()) return false;

    Commands_Submit(LS_CMD_GAME_CALL, &msg, sizeof(msg));
    if (outFreeFlats) *outFreeFlats = chosenFreeFlats;
    return true;
}

bool GameCalls_SubmitSmokeInviteCitizensToBuilding(unsigned long long bldPtr, unsigned mode)
{
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !Commands_Capturing() ||
        !IsPointerLikeX64(bldPtr) || mode > 3u) {
        return false;
    }
    const int siteIdx = FindSmokeInviteSiteIndex(mode);
    if (siteIdx < 0) return false;
    const U64 args[MAX_ARGS] = { (U64)World(), 0, 0, bldPtr, 0, 0, 0 };
    GameCallMsg msg = {};
    if (!SafeCaptureSmokeCall(static_cast<unsigned>(siteIdx), args, &msg)) return false;
    if (!Commands_Capturing()) return false;
    Commands_Submit(LS_CMD_GAME_CALL, &msg, sizeof(msg));
    return true;
}

static bool IsOwnedSmokeRoadVehicle(U64 veh, int stateOwner, bool twoStatesActive)
{
    if (!IsPointerLikeX64(veh)) return false;
    U64 vtype = 0;
    unsigned cat = 0;
    if (!SafeReadPod((const U64*)(veh + VEH_TYPE_PTR_OFFSET), &vtype) || !IsPointerLikeX64(vtype) ||
        !SafeReadPod((const unsigned*)(vtype + VEH_TYPE_CATEGORY_OFFSET), &cat) ||
        (cat != 1u && cat != 2u)) {
        return false;
    }
    if (twoStatesActive) {
        int vId = 0;
        if (!SafeReadPod((const int*)(veh + 4), &vId)) return false;
        if (TwoStates_GetVehicleOwner(vId, reinterpret_cast<const BYTE*>(veh)) != stateOwner) return false;
    }
    return true;
}

bool GameCalls_SubmitSmokeVehicleAction(int stateOwner, int preferVehIndex, SmokeVehActionKind kind, int* outVehIndex)
{
    if (outVehIndex) *outVehIndex = -1;
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !Commands_Capturing()) return false;
    if (stateOwner != 1 && stateOwner != 2) return false;

    unsigned siteRva = 0;
    bool useToggleRefreshFallback = false;
    if (kind == SMOKE_VEH_NEXT_SKIN) siteRva = 0x81964Bu;
    else if (kind == SMOKE_VEH_TOGGLE_STATE) siteRva = 0x818F8Fu;
    else if (kind == SMOKE_VEH_SEND_DEPOT) siteRva = 0x818F2Bu;
    else if (kind == SMOKE_VEH_SELL) siteRva = 0x833130u;
    else return false;

    U64 vVec[2] = {};
    U64 vCount = 0;
    if (!ReadPtrVectorRange((U64)(g_exeBase + VEC_VEHICLES_BEGIN_RVA), vVec, vCount) || vCount == 0) return false;
    const U64 limit = (vCount < 16384u) ? vCount : 16384u;
    const bool twoStatesActive = TwoStates_IsActive();

    U64 chosenVeh = 0;
    int chosenIdx = -1;
    if (preferVehIndex >= 0 && static_cast<U64>(preferVehIndex) < limit) {
        U64 v = 0;
        if (SafeReadPod((const U64*)(vVec[0] + static_cast<U64>(preferVehIndex) * sizeof(U64)), &v) &&
            IsOwnedSmokeRoadVehicle(v, stateOwner, twoStatesActive)) {
            chosenVeh = v;
            chosenIdx = preferVehIndex;
        }
    }
    for (U64 i = limit; i > 0 && !chosenVeh; --i) {
        U64 v = 0;
        if (!SafeReadPod((const U64*)(vVec[0] + (i - 1u) * sizeof(U64)), &v)) continue;
        if (IsOwnedSmokeRoadVehicle(v, stateOwner, twoStatesActive)) {
            chosenVeh = v;
            chosenIdx = static_cast<int>(i - 1u);
        }
    }
    if (!chosenVeh) return false;

    if (kind == SMOKE_VEH_TOGGLE_STATE && !IsVehicleToggleStateSafe(chosenVeh)) {
        siteRva = 0x8190F9u; // safe vehicle window refresh when vehicle has no active task queue
        useToggleRefreshFallback = true;
    }

    const int siteIdx = FindSiteIndexByRva(siteRva);
    if (siteIdx < 0) return false;

    const U64 world = (U64)World();
    U64 args[MAX_ARGS] = {};
    if (kind == SMOKE_VEH_NEXT_SKIN) {
        args[0] = chosenVeh;
        args[1] = 1u;
    } else if (kind == SMOKE_VEH_TOGGLE_STATE) {
        if (useToggleRefreshFallback) {
            args[0] = world;
            args[1] = chosenVeh;
        } else {
            args[0] = chosenVeh;
        }
    } else if (kind == SMOKE_VEH_SEND_DEPOT) {
        args[0] = world;
        args[1] = chosenVeh;
    } else {
        args[0] = world;
        args[1] = chosenVeh;
        args[2] = 1u;
    }

    GameCallMsg msg = {};
    if (!SafeCaptureSmokeCall(static_cast<unsigned>(siteIdx), args, &msg)) return false;
    Commands_Submit(LS_CMD_GAME_CALL, &msg, sizeof(msg));
    if (outVehIndex) *outVehIndex = chosenIdx;
    return true;
}

static bool SubmitLineDeleteByPtr(U64 targetLine)
{
    if (!IsPointerLikeX64(targetLine)) return false;
    const int siteIdx = FindSiteIndexByRva(0x377FD1u);
    if (siteIdx < 0) return false;
    U64 args[MAX_ARGS] = {};
    args[0] = 0u;
    args[1] = targetLine;
    GameCallMsg msg = {};
    if (!SafeCaptureSmokeCall(static_cast<unsigned>(siteIdx), args, &msg)) return false;
    Commands_Submit(LS_CMD_GAME_CALL, &msg, sizeof(msg));
    return true;
}

bool GameCalls_SubmitSmokeLineOp(bool deleteLast, int* outLineCountBefore)
{
    if (outLineCountBefore) *outLineCountBefore = 0;
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !Commands_Capturing()) return false;

    const U64 world = (U64)World();
    U64 linesMgr = 0;
    if (!SafeReadPod((const U64*)(world + LINES_OFFSET), &linesMgr) || !IsPointerLikeX64(linesMgr)) return false;

    U64 k0Vec[2] = {}, k1Vec[2] = {};
    U64 k0Count = 0, k1Count = 0;
    (void)ReadPtrVectorRange(linesMgr, k0Vec, k0Count);
    (void)ReadPtrVectorRange(linesMgr + 0x18u, k1Vec, k1Count);
    if (outLineCountBefore) *outLineCountBefore = static_cast<int>(k0Count + k1Count);

    if (deleteLast) {
        U64 targetLine = 0;
        if (k0Count > 0) {
            (void)SafeReadPod((const U64*)(k0Vec[0] + (k0Count - 1u) * sizeof(U64)), &targetLine);
        } else if (k1Count > 0) {
            (void)SafeReadPod((const U64*)(k1Vec[0] + (k1Count - 1u) * sizeof(U64)), &targetLine);
        }
        return SubmitLineDeleteByPtr(targetLine);
    }

    const int siteIdx = FindSiteIndexByRva(0x377D57u);
    if (siteIdx < 0) return false;
    U64 args[MAX_ARGS] = {};
    args[0] = linesMgr;
    args[1] = 1u; // bitmask 0x552 in 0x4BD260 accepts {1, 4, 6, 8, 10}; 0x377D4B uses 1 (road line)

    GameCallMsg msg = {};
    if (!SafeCaptureSmokeCall(static_cast<unsigned>(siteIdx), args, &msg)) return false;
    Commands_Submit(LS_CMD_GAME_CALL, &msg, sizeof(msg));
    return true;
}

bool GameCalls_SubmitSmokeDeleteLinePtr(unsigned long long linePtr)
{
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !Commands_Capturing()) return false;
    return SubmitLineDeleteByPtr(linePtr);
}

bool GameCalls_SubmitSmokeAssignCo(unsigned long long officeBld, unsigned long long siteBld, bool unassign)
{
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !Commands_Capturing() ||
        !IsPointerLikeX64(officeBld) || !IsPointerLikeX64(siteBld)) {
        return false;
    }
    const unsigned siteRva = unassign ? 0x74AA1Fu : 0x74A99Au;
    const int siteIdx = FindSiteIndexByRva(siteRva);
    if (siteIdx < 0) return false;
    U64 args[MAX_ARGS] = {};
    args[0] = (U64)World();
    args[1] = officeBld;
    args[2] = siteBld;
    GameCallMsg msg = {};
    if (!SafeCaptureSmokeCall(static_cast<unsigned>(siteIdx), args, &msg)) return false;
    Commands_Submit(LS_CMD_GAME_CALL, &msg, sizeof(msg));
    return true;
}

bool GameCalls_ReadOfficeSites(unsigned long long officeBld, unsigned long long* outSites,
                               size_t maxSites, size_t* outCount)
{
    if (outCount) *outCount = 0;
    if (!officeBld || !IsPointerLikeX64(officeBld)) return false;
    U64 siteVec[2] = {};
    U64 distVec[2] = {};
    U64 count = 0;
    if (!ReadOfficeAssignedVectors(reinterpret_cast<const BYTE*>(officeBld), siteVec, distVec, count)) {
        return false;
    }
    const size_t n = static_cast<size_t>(count);
    if (outSites && maxSites > 0) {
        const size_t copyN = (n < maxSites) ? n : maxSites;
        for (size_t i = 0; i < copyN; ++i) {
            U64 p = 0;
            if (!SafeReadPod(reinterpret_cast<const U64*>(siteVec[0] + i * sizeof(U64)), &p)) return false;
            outSites[i] = p;
        }
    }
    if (outCount) *outCount = n;
    return true;
}

bool GameCalls_SubmitSmokeOfficeReorder(unsigned long long officeBld)
{
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !Commands_Capturing() || !IsPointerLikeX64(officeBld)) {
        return false;
    }
    const BYTE* office = reinterpret_cast<const BYTE*>(officeBld);
    U64 siteVec[2] = {};
    U64 distVec[2] = {};
    U64 count = 0;
    if (!ReadOfficeAssignedVectors(office, siteVec, distVec, count) || count < 2u || count > kMaxOfficeReorderCount) {
        return false;
    }
    BYTE buf[sizeof(OfficeReorderHeader) + kMaxOfficeReorderCount * sizeof(unsigned short)] = {};
    OfficeReorderHeader hdr = {};
    hdr.count = static_cast<unsigned short>(count);
    if (!Ref_Building(officeBld, hdr.office)) return false;
    memcpy(buf, &hdr, sizeof(hdr));
    unsigned short* order = reinterpret_cast<unsigned short*>(buf + sizeof(hdr));
    for (U64 i = 0; i < count; ++i) {
        order[i] = static_cast<unsigned short>(count - 1u - i);
    }
    Commands_Submit(LS_CMD_OFFICE_REORDER, buf, sizeof(OfficeReorderHeader) + static_cast<size_t>(count) * sizeof(unsigned short));
    return true;
}

static bool ReadLinesMgrVectors(U64& outLinesMgr, U64 k0Vec[2], U64& k0Count, U64 k1Vec[2], U64& k1Count)
{
    outLinesMgr = 0;
    k0Vec[0] = k0Vec[1] = 0;
    k1Vec[0] = k1Vec[1] = 0;
    k0Count = k1Count = 0;
    if (!g_exeBase) return false;
    if (!SafeReadPod(reinterpret_cast<const U64*>(World() + LINES_OFFSET), &outLinesMgr) || !IsPointerLikeX64(outLinesMgr)) {
        return false;
    }
    (void)ReadPtrVectorRange(outLinesMgr, k0Vec, k0Count);
    (void)ReadPtrVectorRange(outLinesMgr + 0x18u, k1Vec, k1Count);
    return true;
}

static bool VectorContainsLinePtr(const U64 vec[2], U64 count, U64 linePtr)
{
    for (U64 i = 0; i < count; ++i) {
        U64 elem = 0;
        if (SafeReadPod(reinterpret_cast<const U64*>(vec[0] + i * sizeof(U64)), &elem) && elem == linePtr) {
            return true;
        }
    }
    return false;
}

bool GameCalls_ReadLineManagerCounts(int* outK0Count, int* outK1Count)
{
    if (outK0Count) *outK0Count = 0;
    if (outK1Count) *outK1Count = 0;
    U64 linesMgr = 0, k0Vec[2] = {}, k1Vec[2] = {}, k0Count = 0, k1Count = 0;
    if (!ReadLinesMgrVectors(linesMgr, k0Vec, k0Count, k1Vec, k1Count)) return false;
    if (outK0Count) *outK0Count = static_cast<int>(k0Count);
    if (outK1Count) *outK1Count = static_cast<int>(k1Count);
    return true;
}

bool GameCalls_ReadNewestLinePtrEx(int k0Before, int k1Before, unsigned long long* outLinePtr, int* outTotalLines)
{
    if (outLinePtr) *outLinePtr = 0ULL;
    if (outTotalLines) *outTotalLines = 0;
    U64 linesMgr = 0, k0Vec[2] = {}, k1Vec[2] = {}, k0Count = 0, k1Count = 0;
    if (!ReadLinesMgrVectors(linesMgr, k0Vec, k0Count, k1Vec, k1Count)) return false;
    if (outTotalLines) *outTotalLines = static_cast<int>(k0Count + k1Count);
    U64 target = 0;
    if (k0Before >= 0 && static_cast<int>(k0Count) > k0Before) {
        (void)SafeReadPod(reinterpret_cast<const U64*>(k0Vec[0] + (k0Count - 1u) * sizeof(U64)), &target);
    } else if (k1Before >= 0 && static_cast<int>(k1Count) > k1Before) {
        (void)SafeReadPod(reinterpret_cast<const U64*>(k1Vec[0] + (k1Count - 1u) * sizeof(U64)), &target);
    } else if (k0Before >= 0 && k1Before >= 0) {
        return false;
    } else if (k0Count > 0) {
        (void)SafeReadPod(reinterpret_cast<const U64*>(k0Vec[0] + (k0Count - 1u) * sizeof(U64)), &target);
    } else if (k1Count > 0) {
        (void)SafeReadPod(reinterpret_cast<const U64*>(k1Vec[0] + (k1Count - 1u) * sizeof(U64)), &target);
    }
    if (!IsPointerLikeX64(target)) return false;
    if (outLinePtr) *outLinePtr = target;
    return true;
}

bool GameCalls_ReadNewestLinePtr(unsigned long long* outLinePtr, int* outTotalLines)
{
    return GameCalls_ReadNewestLinePtrEx(-1, -1, outLinePtr, outTotalLines);
}

bool GameCalls_IsLinePtrInManager(unsigned long long linePtr)
{
    if (!IsPointerLikeX64(linePtr)) return false;
    U64 linesMgr = 0, k0Vec[2] = {}, k1Vec[2] = {}, k0Count = 0, k1Count = 0;
    if (!ReadLinesMgrVectors(linesMgr, k0Vec, k0Count, k1Vec, k1Count)) return false;
    return VectorContainsLinePtr(k0Vec, k0Count, linePtr) || VectorContainsLinePtr(k1Vec, k1Count, linePtr);
}

bool GameCalls_SubmitSmokeAssignVehicleToLine(unsigned long long linePtr, unsigned long long vehPtr)
{
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !Commands_Capturing() ||
        !IsPointerLikeX64(linePtr) || !IsPointerLikeX64(vehPtr)) {
        return false;
    }
    const int siteIdx = FindSiteIndexByRva(SITE_LINES_LIST_ASSIGN_VEHICLE_RVA);
    if (siteIdx < 0) return false;
    U64 linesMgr = 0;
    if (!SafeReadPod(reinterpret_cast<const U64*>(World() + LINES_OFFSET), &linesMgr) || !IsPointerLikeX64(linesMgr)) {
        return false;
    }
    U64 args[MAX_ARGS] = {};
    args[0] = linesMgr;
    args[1] = linePtr;
    args[2] = vehPtr;
    GameCallMsg msg = {};
    if (!SafeCaptureSmokeCall(static_cast<unsigned>(siteIdx), args, &msg)) return false;
    Commands_Submit(LS_CMD_GAME_CALL, &msg, sizeof(msg));
    return true;
}

#pragma once

#include <cstdint>
#include <string>
#include <vector>

/*
 * CycleConfig  –  per-gateway HES cycle activity configuration
 *
 * One instance lives inside every Client object.
 * Loaded at gateway registration time via load_cycle_config_for_gateway().
 * Priority:  DB table "gateway_cycle_config"  >  config.json HES_config block.
 *
 * This replaces the global Utility::readConfig<> calls that were made on
 * every poll-timeout, so each gateway thread now owns its own independent
 * cycle behaviour.
 */
struct CycleConfig
{
    /* ── master switch ───────────────────────────────────────────────── */
    uint8_t hes_cycle_activity_enable = 1; // 1 = run cycle, 0 = skip

    /* ── configurable pull order ─────────────────────────────────────── */
    // Raw comma-separated string loaded from DB column "pull_order".
    // e.g. "BHP,DLP,IP,TAMPER"
    std::string pull_order_str;

    // Parsed version of pull_order_str; populated by
    // load_cycle_config_for_gateway().  Falls back to DEFAULT_PULL_ORDER
    // when pull_order_str is empty.
    std::vector<std::string> pull_sequence;

    /* ── every-N-cycles frequency ────────────────────────────────────── */
    // Pull the profile once every N HES cycles (N == 1 -> every cycle).
    uint8_t ip_pull_every_n_cycles = 1;
    uint8_t bhl_pull_every_n_cycles = 1;
    uint8_t dlp_pull_every_n_cycles = 1;
    uint8_t blp_pull_every_n_cycles = 1;
    uint8_t tamper_pull_every_n_cycles = 1;
    uint8_t scaler_pull_every_n_cycles = 1;
    uint8_t ifv_pull_every_n_cycles = 1;
    uint8_t nameplate_pull_every_n_cycles = 1;

    /* ── in-memory cycle counters (NOT persisted; reset on restart) ───── */
    // Semantics:
    //   counter == 0  -> pull happens this cycle
    //   after each cycle (pull or skip):
    //       counter = (counter + 1) % max(every_n_cycles, 1)
    // Example: every_n = 4 -> pull on cycles 0, 4, 8, ...
    uint8_t ip_cycle_counter = 0;
    uint8_t bhl_cycle_counter = 0;
    uint8_t dlp_cycle_counter = 0;
    uint8_t blp_cycle_counter = 0;
    uint8_t tamper_cycle_counter = 0;
    uint8_t scaler_cycle_counter = 0;
    uint8_t ifv_cycle_counter = 0;
    uint8_t nameplate_cycle_counter = 0;

    /* ── metadata ────────────────────────────────────────────────────── */
    bool loaded_from_db = false; // true  → values came from gateway_cycle_config table
                                 // false → values came from config.json (fallback)
};
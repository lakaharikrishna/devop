#ifndef __SESSION_CHECKPOINT_H__
#define __SESSION_CHECKPOINT_H__

#include <cstdint>
#include <string>
#include <vector>

namespace sc
{

// Schema version – increment when the checkpoint format changes.
static constexpr int SCHEMA_VERSION = 1;

// Snapshot of a single activation timer entry that was pending when the
// gateway disconnected. The value is stored as a relative delay in ms from
// the moment the checkpoint is restored so it can be re-armed safely.
struct ActivationItemSnapshot
{
    int request_id = -1;
    int64_t scheduled_epoch_ms = 0;
};

// Snapshot of a single not-yet-started request still sitting in
// Client::Meter_FUOTA at disconnect time. cmd_hex preserves the exact raw
// bytes (colon-delimited command string) so it can be requeued unchanged.
struct QueuedRequestSnapshot
{
    int request_id;
    std::string cmd_hex;
};

// Snapshot of the Meter FUOTA state machine.
struct FuotaCheckpoint
{
    bool meter_active = false;
    int meter_request_id = -1;
    int meter_state = 0;
    int meter_hop_count = 0;
    std::string meter_target_mac;
    std::string pan_source_addr;
    std::string route_string;
    std::string firmware_path;
    std::string key_command_hex; // hex string of key_command[]
    int key_command_len = 0;
    int64_t firmware_size = 0;
    int sector_value = 0;
    int base_hdr_len = 0;
    int max_sub_page_count = 0;

    // Current progress
    int current_page = 0;
    int current_subpage = 0;
    int total_pages = 0;
    int total_subpages = 0;

    // Unscheduled activations (not yet handed to the timer thread)
    std::vector<ActivationItemSnapshot> pending_activations;
};

struct SessionCheckpoint
{
    int schema_version = SCHEMA_VERSION;
    char gateway_id[17] = {0};
    int64_t saved_epoch_ms = 0;
    bool fuota_active = false;
    FuotaCheckpoint fuota;
    std::vector<ActivationItemSnapshot> activation_queue;
    std::vector<QueuedRequestSnapshot> queued_requests; // not-yet-started Meter_FUOTA entries
    int64_t stale_window_ms = 30LL * 60 * 1000;
};

} // namespace sc

#endif // __SESSION_CHECKPOINT_H__
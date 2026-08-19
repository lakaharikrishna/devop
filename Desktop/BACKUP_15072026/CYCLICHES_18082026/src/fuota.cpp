#ifndef __FUOTA_CPP__
#define __FUOTA_CPP__

#include "../inc/fuota.h"
#include "../inc/client.h"
#include "../inc/mqtt.h"
#include "../inc/nlohmann/json.hpp"
#include "../inc/session_checkpoint.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <errno.h>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <sys/select.h>
#include <time.h>

#define PHY_LAYER_PKT_SIZE 128
#define FUOTA_CMD_LEN 8 // Header (7 Byte) + Checksum (1 Byte)

Fuota::Fuota(Client &c) : client(c), gateway_route_info(nullptr)
{
    client.print_and_log("Fuota constructed called\n");
    gate_node = new gateway_details();
    gate_node->meter_list = nullptr; // explicit

    // make sure route context starts in a well-defined (all-zero) state
    memset(&this->current_target_route, 0, sizeof(this->current_target_route));

    // Allocate persistent buffer for storing the last FUOTA command
    this->current_fuota_command = new unsigned char[CLIENT_TX_BUFFER_SIZE];
    memset(this->current_fuota_command, 0, CLIENT_TX_BUFFER_SIZE);
}

Fuota::~Fuota()
{
    client.print_and_log("Fuota destructed called\n");

    if (gate_node)
    {
        if (gate_node->meter_list)
        {
            for (auto *m : *gate_node->meter_list)
            {
                delete m;
            }
            delete gate_node->meter_list;
        }
        delete gate_node;
    }
    if (this->current_fuota_command)
    {
        delete[] this->current_fuota_command;
        this->current_fuota_command = nullptr;
    }
}

// not using
void Fuota::delete_meter_list(void)
{
    client.print_and_log("Function:%s\n", __FUNCTION__);
    if (this->gate_node->meter_list != NULL)
    {
        for (vector<struct meter_vital_info *>::iterator pointer1 = this->gate_node->meter_list->begin(); pointer1 != this->gate_node->meter_list->end(); ++pointer1)
        {
            delete (struct meter_vital_info *)(*pointer1);
        }
        this->gate_node->meter_list->clear();

        if (this->gate_node->meter_list)
        {
            delete this->gate_node->meter_list;
            this->gate_node->meter_list = nullptr;
        }
    }
}

// ===== MULTI-GROUP REQUEST CONTEXT MANAGEMENT (12022026) =====
/**
 * @brief Get the current active request context
 * @return Pointer to current request context, or nullptr if no active request
 */
FuotaRequestContext *Fuota::get_current_request_context()
{
    int active_id = this->current_active_request_id.load();
    if (active_id < 0)
        return nullptr;

    std::lock_guard<std::mutex> lock(active_requests_mutex);
    auto it = active_requests.find(active_id);
    if (it != active_requests.end())
        return &it->second;
    return nullptr;
}

int Fuota::increment_disconnect_retry_count(int request_id)
{
    if (request_id < 0)
        return 0;

    std::lock_guard<std::mutex> lock(active_requests_mutex);
    auto it = active_requests.find(request_id);
    if (it == active_requests.end())
    {
        // create context if missing so counter persists across operations
        FuotaRequestContext ctx;
        ctx.request_id = request_id;
        ctx.disconnect_retry_count = 1;
        active_requests[request_id] = ctx;
        client.print_and_log("(%s) -> [DISCONNECT-RETRY] Created context and set disconnect_retry_count=1 for request %d\n", client.gateway_id, request_id);
        return 1;
    }
    it->second.disconnect_retry_count++;
    client.print_and_log("(%s) -> [DISCONNECT-RETRY] Incremented disconnect_retry_count=%d for request %d\n", client.gateway_id, it->second.disconnect_retry_count, request_id);
    return it->second.disconnect_retry_count;
}

void Fuota::reset_disconnect_retry_count(int request_id)
{
    if (request_id < 0)
        return;
    std::lock_guard<std::mutex> lock(active_requests_mutex);
    auto it = active_requests.find(request_id);
    if (it != active_requests.end())
    {
        it->second.disconnect_retry_count = 0;
        client.print_and_log("(%s) -> [DISCONNECT-RETRY] Reset disconnect_retry_count for request %d\n", client.gateway_id, request_id);
    }
}

int Fuota::get_disconnect_retry_count(int request_id)
{
    if (request_id < 0)
        return 0;
    std::lock_guard<std::mutex> lock(active_requests_mutex);
    auto it = active_requests.find(request_id);
    if (it != active_requests.end())
        return it->second.disconnect_retry_count;
    return 0;
}

/**
 * @brief Create a new request context for a given request_id
 * Prevents multiple contexts for same request_id
 * @param request_id The request identifier
 * @return Pointer to created or existing context
 */
FuotaRequestContext *Fuota::create_request_context(int request_id)
{
    if (request_id < 0)
    {
        client.print_and_log("(%s) -> [ERROR] Invalid request_id: %d\n", client.gateway_id, request_id);
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(active_requests_mutex);

    // Check if context already exists
    auto it = active_requests.find(request_id);
    if (it != active_requests.end())
    {
        client.print_and_log("(%s) -> [MULTI-GROUP] Request context already exists for request_id=%d\n", client.gateway_id, request_id);
        return &it->second;
    }

    // Check for unbounded growth
    if (active_requests.size() >= MAX_ACTIVE_REQUESTS)
    {
        client.print_and_log("(%s) -> [WARNING] Active requests limit reached (%zu/%d), cleaning old contexts\n", client.gateway_id, active_requests.size(), MAX_ACTIVE_REQUESTS);
        // Clean oldest contexts if needed (future enhancement)
    }

    // Create new context
    FuotaRequestContext ctx;
    ctx.request_id = request_id;
    // Initialize requeue_count from persisted history if present so that
    // contexts recreated after cleanup retain the previous requeue attempts.
    {
        std::lock_guard<std::mutex> rlock(requeue_history_mutex);
        auto it = requeue_history.find(request_id);
        if (it != requeue_history.end())
        {
            ctx.requeue_count = it->second;
            client.print_and_log("(%s) -> [REQUEUE] Restored requeue_count=%d for request_id=%d from history\n", client.gateway_id, ctx.requeue_count, request_id);
        }
    }
    active_requests[request_id] = ctx;

    client.print_and_log("(%s) -> [MULTI-GROUP] Created new request context for request_id=%d (total active=%zu)\n", client.gateway_id, request_id, active_requests.size());

    return &active_requests[request_id];
}
/* For global cyclic order to maintain the attempt count*/
void Fuota::begin_retry_cycle()
{
    current_cycle_id++;
    if (current_cycle_id > MAX_RETRY_CYCLES)
        current_cycle_id = 1;

    client.print_and_log("(%s) -> [RETRY CYCLE] Starting retry cycle %d\n", client.gateway_id, current_cycle_id);
    populate_cycle_pending_requests();
}

void Fuota::populate_cycle_pending_requests()
{
    cycle_pending_request_ids.clear();

    // Snapshot request IDs currently in the FUOTA queues.
    auto snapshot_queue = [&](const std::queue<std::vector<uint8_t>> &queue, const char *name)
    {
        std::queue<std::vector<uint8_t>> temp = queue;
        while (!temp.empty())
        {
            const auto &cmd_bytes = temp.front();
            std::string cmd(cmd_bytes.begin(), cmd_bytes.end());
            auto parts = client.split(cmd, ':');
            if (!parts.empty())
            {
                try
                {
                    int request_id = std::stoi(parts[0]);
                    cycle_pending_request_ids.insert(request_id);
                }
                catch (...)
                {
                    // ignore malformed entries
                }
            }
            temp.pop();
        }
    };

    {
        std::lock_guard<std::mutex> qlock(client.queue_mutex);
        snapshot_queue(client.RF_ONDEMANDQUEUE, "RF_ONDEMANDQUEUE");
        snapshot_queue(client.RF_RESUMEQUEUE, "RF_RESUMEQUEUE");
    }

    // Mark active requests as seen in this cycle and remove them from pending set
    {
        std::lock_guard<std::mutex> lock(active_requests_mutex);
        for (auto &pair : active_requests)
        {
            int rid = pair.first;
            FuotaRequestContext &ctx = pair.second;
            if (ctx.last_seen_cycle != current_cycle_id)
            {
                ctx.last_seen_cycle = current_cycle_id;
                ctx.cycle_attempts++;
                client.print_and_log("(%s) -> [RETRY CYCLE] Request %d now seen in cycle %d (cycle_attempts=%d)\n",
                                     client.gateway_id, rid, current_cycle_id, ctx.cycle_attempts);

                size_t removed = cycle_pending_request_ids.erase(rid);
                if (removed > 0)
                {
                    client.print_and_log("(%s) -> [RETRY CYCLE] Request %d removed from pending set; remaining=%zu\n",
                                         client.gateway_id, rid, cycle_pending_request_ids.size());
                }
            }
            else
            {
                client.print_and_log("(%s) -> [RETRY CYCLE] Request %d already seen in cycle %d\n",
                                     client.gateway_id, rid, current_cycle_id);
            }
        }
    }

    if (cycle_pending_request_ids.empty())
    {
        client.print_and_log("(%s) -> [RETRY CYCLE] Retry cycle %d completed\n", client.gateway_id, current_cycle_id);
    }
}

void Fuota::mark_request_seen_in_cycle(int request_id)
{
    client.print_and_log("(%s) -> [RETRY CYCLE] Marking request %d as seen in cycle %d\n", client.gateway_id, request_id, current_cycle_id);

    if (request_id < 0)
        return;

    // If there is an active context, mark it seen in the current cycle and
    // increment the per-request cycle attempt counter. Also remove the
    // request from the pending set if present.
    {
        std::lock_guard<std::mutex> lock(active_requests_mutex);
        auto it = active_requests.find(request_id);
        if (it != active_requests.end())
        {
            FuotaRequestContext &ctx = it->second;
            if (ctx.last_seen_cycle != current_cycle_id)
            {
                ctx.last_seen_cycle = current_cycle_id;
                ctx.cycle_attempts++;
                client.print_and_log("(%s) -> [RETRY CYCLE] Request %d now seen in cycle %d (cycle_attempts=%d)\n",
                                     client.gateway_id, request_id, current_cycle_id, ctx.cycle_attempts);
            }
            else
            {
                client.print_and_log("(%s) -> [RETRY CYCLE] Request %d already seen in cycle %d\n",
                                     client.gateway_id, request_id, current_cycle_id);
            }
        }
        else
        {
            client.print_and_log("(%s) -> [RETRY CYCLE] No active context for request %d; marking as seen for this cycle\n",
                                 client.gateway_id, request_id);
        }
    }

    // Remove from pending set if present
    size_t removed = cycle_pending_request_ids.erase(request_id);
    if (removed > 0)
    {
        client.print_and_log("(%s) -> [RETRY CYCLE] Request %d removed from pending set; remaining=%zu\n",
                             client.gateway_id, request_id, cycle_pending_request_ids.size());
    }
}

// Centralized retry counter advancement implementation
void Fuota::advance_retry_counter(bool primaryPath)
{
    if (primaryPath)
        cntx.retry_count++;
    else
        cntx.alternate_retry++;

    client.print_and_log("(%s) -> [RETRY COUNTER] primary = %d alternate = %d\n", client.gateway_id, cntx.retry_count, cntx.alternate_retry);
}

bool Fuota::is_poll_or_no_response_exhausted() const
{
    const auto &rft = cntx.response_failure_tracking;
    return rft.poll_timeout_count >= ResponseTypeFailureTracking::MAX_RETRIES_PER_TYPE ||
           rft.no_response_count >= ResponseTypeFailureTracking::MAX_RETRIES_PER_TYPE;
}

// Track per-response-type failures: increment appropriate counter based on failure type
void Fuota::track_response_failure(const std::string &failureType)
{
    auto &rft = cntx.response_failure_tracking;

    if (failureType == "POLL_TIMEOUT")
    {
        rft.poll_timeout_count++;
        client.print_and_log("(%s) -> [RESPONSE FAILURE] POLL_TIMEOUT count = %d/%d\n", client.gateway_id, rft.poll_timeout_count, rft.MAX_RETRIES_PER_TYPE);
    }
    else if (failureType == "DEVICE_TIMEOUT")
    {
        rft.device_timeout_count++;
        client.print_and_log("(%s) -> [RESPONSE FAILURE] DEVICE_TIMEOUT count = %d/%d\n", client.gateway_id, rft.device_timeout_count, rft.MAX_RETRIES_PER_TYPE);
    }
    else if (failureType == "IN_PROGRESS")
    {
        this->wait_after_flash(12, this->thread_run); // Wait for 12 seconds
        rft.in_progress_count++;
        client.print_and_log("(%s) -> [RESPONSE FAILURE] IN_PROGRESS count = %d/%d\n", client.gateway_id, rft.in_progress_count, rft.MAX_RETRIES_PER_TYPE);
    }
    else if (failureType == "INVALID_RESPONSE")
    {
        rft.invalid_response_count++;
        client.print_and_log("(%s) -> [RESPONSE FAILURE] INVALID_RESPONSE count = %d/%d\n", client.gateway_id, rft.invalid_response_count, rft.MAX_RETRIES_PER_TYPE);
    }
    else if (failureType == "DELAYED_RESPONSE")
    {
        rft.delayed_response_count++;
        client.print_and_log("(%s) -> [RESPONSE FAILURE] DELAYED_RESPONSE count = %d/%d\n", client.gateway_id, rft.delayed_response_count, rft.MAX_RETRIES_PER_TYPE);
    }
    else if (failureType == "NO_RESPONSE")
    {
        rft.no_response_count++;
        client.print_and_log("(%s) -> [RESPONSE FAILURE] NO_RESPONSE count = %d/%d\n", client.gateway_id, rft.no_response_count, rft.MAX_RETRIES_PER_TYPE);
    }
}

// Check if any response type has exhausted its retries
bool Fuota::has_response_type_exhausted()
{
    return cntx.response_failure_tracking.is_any_type_exhausted();
}

// Reset response-type failure tracking when transitioning to new state
void Fuota::reset_response_failure_tracking()
{
    client.print_and_log("(%s) -> [RESET] Clearing response-type failure counters for new state\n", client.gateway_id);
    cntx.response_failure_tracking.reset();
}

/**
 * @brief Switch the active request being processed
 * Only allows switching when current request is in IDLE or terminal state
 * @param new_request_id The new request_id to process
 * @return true if switch successful, false otherwise
 */
bool Fuota::switch_to_request(int new_request_id)
{
    client.print_and_log("(%s) -> Attempting to switch active request to request_id=%d\n", client.gateway_id, new_request_id);
    int current_id = this->current_active_request_id.load();

    // If already processing this request, nothing to do
    if (current_id == new_request_id)
    {
        return true;
    }

    // If there's a current request, verify it's in a safe state to switch
    if (current_id >= 0)
    {
        std::lock_guard<std::mutex> lock(active_requests_mutex);
        auto it = active_requests.find(current_id);
        if (it != active_requests.end())
        {
            uint32_t current_state = it->second.fuota_state;

            // Allow switching from IDLE, terminal states, or OPEN_FILE (file I/O only, not wireless)
            // OPEN_FILE is safe because it doesn't involve wireless communication yet
            if (current_state != FUOTA_STATE::IDLE &&
                current_state != FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE &&
                current_state != FUOTA_STATE::OPEN_FILE)
            {
                client.print_and_log("(%s) -> [MULTI-GROUP] Cannot switch from request_id=%d (state=%d). Must reach IDLE or complete file open first.\n", client.gateway_id, current_id, current_state);
                return false;
            }
        }
    }

    // Switch to new request
    this->current_active_request_id.store(new_request_id);
    client.print_and_log("(%s) -> [MULTI-GROUP] Switched active request: %d → %d\n", client.gateway_id, current_id, new_request_id);
    return true;
}

void Fuota::reset_request_runtime_state()
{
    client.print_and_log("(%s) -> [RESET] Clearing per-request FUOTA runtime state\n", client.gateway_id);

    this->waiting_for_response = false;
    this->saved_position = -1;
    this->cmd_bytes.clear();

    memset(&this->current_target_route, 0, sizeof(this->current_target_route));
    memset(this->requested_target_mac, 0, sizeof(this->requested_target_mac));
    memset(this->requested_target_device, 0, sizeof(this->requested_target_device));
    memset(this->ondemand_mac_addr, 0, sizeof(this->ondemand_mac_addr));
    memset(this->addr_check_buffer, 0, sizeof(this->addr_check_buffer));
    memset(this->current_fuota_target_mac, 0, sizeof(this->current_fuota_target_mac));
    memset(this->current_fuota_route, 0, sizeof(this->current_fuota_route));
    memset(this->image_tf_command, 0, sizeof(this->image_tf_command));
    memset(this->rf_fuota_expected_resp_header, 0, sizeof(this->rf_fuota_expected_resp_header));
    memset(this->router_path.paths, 0, sizeof(this->router_path.paths));
    this->router_path.hop_count = 0;

    memset(this->client_tx_buffer, 0, sizeof(this->client_tx_buffer));
    this->client_tx_len = 0;

    this->cntx = Fuota_retry_contex{};
    this->fuota_retry_count = 0;
    this->fuota_imagetf_retry_count = 4;
    this->fuotaimagetf_alternate_count = 0;
    this->using_alternate_path = false;
    this->lastsector_read_failure_count = 0;
    this->lastsector_page_mismatch_count = 0;
    this->alternate_hop_count = -1;
    memset(this->alternate_path, 0, sizeof(this->alternate_path));
    this->alternatepaths.reset();

    if (this->fouta_read_fd != nullptr)
    {
        fclose(this->fouta_read_fd);
        this->fouta_read_fd = nullptr;
    }
}
/**
 * @brief Cleanup a completed request context
 * @param request_id The request to clean up
 */
void Fuota::cleanup_request_context(int request_id, bool preserve_requeue_history)
{
    client.print_and_log("(%s) -> Cleaning up request context for request_id=%d\n", client.gateway_id, request_id);
    std::lock_guard<std::mutex> lock(active_requests_mutex);

    auto it = active_requests.find(request_id);
    if (it != active_requests.end())
    {
        client.print_and_log("(%s) -> [MULTI-GROUP] Cleaning up request context for request_id=%d\n", client.gateway_id, request_id);
        active_requests.erase(it);
    }

    // If this was the active request, clear it
    if (this->current_active_request_id.load() == request_id)
    {
        this->current_active_request_id.store(-1);
    }

    // Preserve persisted requeue history by default so requests requeued during
    // context switching retain their retry count when they are processed later.
    if (!preserve_requeue_history)
    {
        std::lock_guard<std::mutex> rlock(requeue_history_mutex);
        auto it = requeue_history.find(request_id);
        if (it != requeue_history.end())
        {
            requeue_history.erase(it);
            client.print_and_log("(%s) -> [REQUEUE] Cleared persisted requeue history for request_id=%d\n", client.gateway_id, request_id);
        }
    }
    else
    {
        client.print_and_log("(%s) -> [REQUEUE] Preserving persisted requeue history for request_id=%d\n", client.gateway_id, request_id);
    }
}

bool Fuota::requeue_current_fuota_request_for_retry(int fallback_request_id)
{
    client.print_and_log("(%s) -> [REQUEUE] %s\n", client.gateway_id, __func__);

    FuotaRequestContext *ctx = this->get_current_request_context();
    int req_id = -1;
    if (ctx)
    {
        req_id = ctx->request_id;
    }

    if (req_id < 0 && !this->cmd_bytes.empty())
    {
        // Try to extract request id from cmd_bytes as fallback
        try
        {
            std::string cmd_str(this->cmd_bytes.begin(), this->cmd_bytes.end());
            auto parts = client.split(cmd_str, ':');
            if (!parts.empty())
                req_id = std::stoi(parts[0]);
        }
        catch (...)
        {
            req_id = -1;
        }
    }

    // requset id can't be zero or negative, so fallback_request_id is used if current request id is invalid
    if (req_id < 0 && fallback_request_id >= 0)
    {
        req_id = fallback_request_id;
        client.print_and_log("(%s) -> [REQUEUE] Using fallback request_id=%d\n", client.gateway_id, req_id);
    }

    if (req_id < 0)
    {
        client.print_and_log("(%s) -> [REQUEUE] Unable to determine request_id for requeue; aborting requeue\n", client.gateway_id);
        return false;
    }

    if (!ctx)
    {
        ctx = this->create_request_context(req_id);
        if (ctx)
        {
            client.print_and_log("(%s) -> [REQUEUE] Created request context for fallback request_id=%d\n", client.gateway_id, req_id);
        }
    }

    if (req_id < 0)
    {
        client.print_and_log("(%s) -> [REQUEUE] Unable to determine request_id for requeue; aborting requeue\n", client.gateway_id);
        return false;
    }

    if (ctx && ctx->cycle_attempts >= MAX_RETRY_CYCLES)
    {
        client.print_and_log("(%s) -> [REQUEUE] Request %d has reached internal retry cycle budget (%d/%d), but gateway disconnect requeue is allowed to preserve resume state and let DB retry limits decide final failure.\n",
                             client.gateway_id, req_id, ctx->cycle_attempts, MAX_RETRY_CYCLES);
        // Do not treat this as an immediate hard failure here. The DB-level no_of_attempts retry limit
        // already prevents infinite retry loops, and this helper is being invoked during gateway disconnect
        // recovery where a persisted resume state should be preserved.
    }

    // If the current request has reached the gateway reconnect budget,
    // we still want to requeue it to the end of the queue so later requests can
    // be processed first. The global retry count is preserved in DB.

    int hist_count = 0;
    {
        std::lock_guard<std::mutex> rlock(requeue_history_mutex);
        auto it = requeue_history.find(req_id);
        if (it != requeue_history.end())
            hist_count = it->second;
    }

    // If the request has already been requeued the maximum number of times, do not requeue again
    if (hist_count >= MAX_REQUEUE_ATTEMPTS)
    {
        client.print_and_log("(%s) -> [REQUEUE] Request %d has reached max requeue attempts (%d) and will not be requeued again\n", client.gateway_id, req_id, MAX_REQUEUE_ATTEMPTS);
        if (ctx)
        {
            ctx->requeue_count = hist_count;
            client.print_and_log("(%s) -> [REQUEUE] Preserved request context requeue_count=%d for request_id=%d\n", client.gateway_id, ctx->requeue_count, req_id);
        }
        this->ondemand_fuota_update_status(FuotaProgStatus::RE_ENQUEUE_REQUEST, 0 /*failure*/, req_id);
        return false;
    }

    // Keep a persisted requeue counter for diagnostics, but do not block
    // future requeues unless the configured cap is reached.
    {
        std::lock_guard<std::mutex> rlock(requeue_history_mutex);
        auto it = requeue_history.find(req_id);
        if (it != requeue_history.end())
            hist_count = it->second;
    }

    {
        std::lock_guard<std::mutex> rlock(requeue_history_mutex);
        requeue_history[req_id] = hist_count + 1;
        client.print_and_log("(%s) -> [REQUEUE] Re-enqueueing request %d (requeue count=%d)\n", client.gateway_id, req_id, requeue_history[req_id]);
    }

    if (ctx)
    {
        ctx->requeue_count = requeue_history[req_id];
        client.print_and_log("(%s) -> [REQUEUE] Updated request context requeue_count=%d for request_id=%d\n", client.gateway_id, ctx->requeue_count, req_id);
    }

    /*
     * NOTE: The requeue logic is split based on whether the FUOTA request is being resumed after a gateway reconnection or if it's a standard retry. This ensures that the command is placed back into the correct queue for processing.
     * - If resuming after a gateway reconnection, the command is placed back into the RF_RESUMEQUEUE queue.
     * - If it's a standard retry, the command is placed back into the RF_ONDEMANDQUEUE queue.
     * Enqueue operations are protected by a mutex to ensure thread safety, and the queue size is checked to prevent overflow. If the queue is full, the oldest entry is dropped to make room for the new command.
     * This design allows for robust handling of FUOTA requests, ensuring that commands are not lost and can be retried appropriately based on the context of the failure.
     * The requeue_on_failure flag can be used to control whether failed requests should be requeued for retry, providing flexibility in how the system handles failures.
     * The function returns true if the requeue operation was successful, and false if it failed (e.g., due to an empty command or exceeding requeue limits). This allows the calling code to take appropriate action based on the success or failure of the requeue attempt.
     * Resume retries must stay on the resume lane so an older MQTT request cannot overtake the in-flight reconnect resume.
     */

    const bool has_normal_pending = !client.RF_ONDEMANDQUEUE.empty();
    const bool has_resume_pending = !client.RF_RESUMEQUEUE.empty();

    const bool use_resume_queue = (this->resume_fuota_flag || this->resume_post_initiation) && !has_normal_pending;

    size_t pending_queue_size = 0;
    {
        std::lock_guard<std::mutex> qlock(client.queue_mutex);
        pending_queue_size = client.RF_ONDEMANDQUEUE.size() + client.RF_RESUMEQUEUE.size();
    }

    // Helper to extract request id from queued command bytes (format: "<reqid>:...")
    auto extract_reqid = [&](const std::vector<uint8_t> &b) -> int
    {
        if (b.empty())
            return -1;
        try
        {
            std::string s(b.begin(), b.end());
            auto parts = client.split(s, ':');
            if (!parts.empty())
                return std::stoi(parts[0]);
        }
        catch (...)
        {
        }
        return -1;
    };

    auto queue_contains_req = [&](const std::queue<std::vector<uint8_t>> &q) -> bool
    {
        std::queue<std::vector<uint8_t>> tmp = q;
        while (!tmp.empty())
        {
            if (extract_reqid(tmp.front()) == req_id)
                return true;
            tmp.pop();
        }
        return false;
    };

    if (this->cmd_bytes.empty())
    {
        client.print_and_log("(%s) -> [REQUEUE] Current FUOTA command bytes empty for request %d; attempting DB fallback\n", client.gateway_id, req_id);

        // Try to fetch original request_command from DB as a fallback
        std::string db_cmd;
        if (client.get_request_command_by_id(req_id, db_cmd) && !db_cmd.empty())
        {
            client.print_and_log("(%s) -> [REQUEUE] Reconstructed command from DB for request %d (len=%zu)\n", client.gateway_id, req_id, db_cmd.size());
            std::vector<uint8_t> cmd_copy(db_cmd.begin(), db_cmd.end());
            const bool use_resume_queue_fallback = (this->resume_fuota_flag || this->resume_post_initiation) && !has_normal_pending;
            {
                std::lock_guard<std::mutex> qlock(client.queue_mutex);
                bool duplicate = queue_contains_req(client.RF_RESUMEQUEUE) || queue_contains_req(client.RF_ONDEMANDQUEUE);
                if (duplicate)
                {
                    client.print_and_log("(%s) -> [REQUEUE] Duplicate request %d already queued; skipping requeue\n", client.gateway_id, req_id);
                }
                else
                {
                    if (use_resume_queue_fallback)
                    {
                        if (client.RF_RESUMEQUEUE.size() >= MQTTClient::MAX_QUEUE_SIZE)
                        {
                            client.print_and_log("(%s) -> [REQUEUE] FUOTA resume queue full; dropping oldest entry before requeue\n", client.gateway_id);
                            client.RF_RESUMEQUEUE.pop();
                        }
                        client.RF_RESUMEQUEUE.emplace(std::move(cmd_copy));
                        client.print_and_log("(%s) -> [REQUEUE-GATEWAY-RECONNECTION] Deferred request %d to the tail of the resume queue for later retry\n", client.gateway_id, req_id);
                    }
                    else
                    {
                        if (client.RF_ONDEMANDQUEUE.size() >= MQTTClient::MAX_QUEUE_SIZE)
                        {
                            client.print_and_log("(%s) -> [REQUEUE] FUOTA queue full; dropping oldest entry before requeue\n", client.gateway_id);
                            client.RF_ONDEMANDQUEUE.pop();
                        }
                        client.RF_ONDEMANDQUEUE.emplace(std::move(cmd_copy));
                        client.print_and_log("(%s) -> [REQUEUE-MQTT] Deferred request %d to the tail of the normal queue for later retry\n", client.gateway_id, req_id);
                    }
                }
            }

            client.print_and_log("(%s) -> [REQUEUE] Request %d successfully queued for later retry (queue=%s, pending_queue_size=%zu)\n", client.gateway_id, req_id, use_resume_queue_fallback ? "resume" : "normal", pending_queue_size);

            if (ctx)
            {
                this->ondemand_fuota_update_status(FuotaProgStatus::RE_ENQUEUE_REQUEST, 6 /*Re-Queue Request*/, ctx->request_id);
                ctx->disconnect_retry_count = 0;
                client.print_and_log("(%s) -> [DISCONNECT-RETRY] Reset disconnect_retry_count after requeue for request %d\n", client.gateway_id, req_id);
            }
            return true;
        }

        client.print_and_log("(%s) -> [REQUEUE] Current FUOTA command bytes empty for request %d; preserving resume state only and not queueing an empty command. pending_queue_size = %zu\n", client.gateway_id, req_id, pending_queue_size);
        return true;
    }

    // rf timeout or delayed responses, we need to persist the resume state so that tail of queue, it can resume from where it left off.
    if (!this->cmd_bytes.empty())
    {
        client.print_and_log("(%s) -> [PERSIST-REQUEUE] Saving resume JSON before requeue for request %d (state = %u)\n", client.gateway_id, req_id, this->ondemand_fuota_state);
        // Persist the resume state only if not in a terminal state that doesn't require resumption
        if (this->ondemand_fuota_state != FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER &&
            this->ondemand_fuota_state != FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE)
        {
            client.print_and_log("(%s) -> [PERSIST-REQUEUE] Persisting FUOTA resume state for request %d, resume_status_flag = %s\n", client.gateway_id, req_id, this->resume_fuota_flag == 0 ? "Pending" : "resume");
            this->persist_fuota_resume_state(req_id);
        }
    }

    if (use_resume_queue)
    {
        // requeue to the tail of the resume queue for later retry after gateway reconnection
        std::vector<uint8_t> cmd_copy = this->cmd_bytes;
        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            bool duplicate = queue_contains_req(client.RF_RESUMEQUEUE) || queue_contains_req(client.RF_ONDEMANDQUEUE);
            if (duplicate)
            {
                client.print_and_log("(%s) -> [REQUEUE] Duplicate request %d already queued; skipping requeue\n", client.gateway_id, req_id);
            }
            else
            {
                if (client.RF_RESUMEQUEUE.size() >= MQTTClient::MAX_QUEUE_SIZE)
                {
                    client.print_and_log("(%s) -> [REQUEUE] FUOTA queue full; dropping oldest entry before requeue\n", client.gateway_id);
                    client.RF_RESUMEQUEUE.pop();
                }

                client.RF_RESUMEQUEUE.emplace(std::move(cmd_copy));
                client.print_and_log("(%s) -> [REQUEUE-GATEWAY-RECONNECTION] Deferred request %d to the tail of the resume queue for later retry\n", client.gateway_id, req_id);
            }
        }
    }
    else
    {
        // normal requeue to the tail of the queue for later retry
        std::vector<uint8_t> cmd_copy = this->cmd_bytes;
        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            bool duplicate = queue_contains_req(client.RF_RESUMEQUEUE) || queue_contains_req(client.RF_ONDEMANDQUEUE);
            if (duplicate)
            {
                client.print_and_log("(%s) -> [REQUEUE] Duplicate request %d already queued; skipping requeue\n", client.gateway_id, req_id);
            }
            else
            {
                if (client.RF_ONDEMANDQUEUE.size() >= MQTTClient::MAX_QUEUE_SIZE)
                {
                    client.print_and_log("(%s) -> [REQUEUE] FUOTA queue full; dropping oldest entry before requeue\n", client.gateway_id);
                    client.RF_ONDEMANDQUEUE.pop();
                }

                client.RF_ONDEMANDQUEUE.emplace(std::move(cmd_copy));
                client.print_and_log("(%s) -> [REQUEUE-MQTT] Deferred request %d to the tail of the normal queue for later retry\n", client.gateway_id, req_id);
            }
        }
    }

    client.print_and_log("(%s) -> [REQUEUE] Request %d successfully queued for later retry (queue=%s, pending_queue_size=%zu)\n", client.gateway_id, req_id, use_resume_queue ? "resume" : "normal", pending_queue_size);

    // Reset the immediate disconnect retry counter for this request
    if (ctx)
    {
        ctx->disconnect_retry_count = 0;
        client.print_and_log("(%s) -> [DISCONNECT-RETRY] Reset disconnect_retry_count after requeue for request %d\n", client.gateway_id, req_id);
    }
    return true;
}

bool Fuota::has_other_pending_requests(int current_request_id)
{
    client.print_and_log("(%s) -> Checking for other pending FUOTA requests besides request_id=%d\n", client.gateway_id, current_request_id);
    auto extract_request_id = [&](const std::vector<uint8_t> &cmd_bytes) -> int
    {
        if (cmd_bytes.empty())
            return -1;
        try
        {
            std::string cmd_str(cmd_bytes.begin(), cmd_bytes.end());
            auto parts = client.split(cmd_str, ':');
            if (!parts.empty())
                return std::stoi(parts[0]);
        }
        catch (...)
        {
        }
        return -1;
    };

    {
        std::lock_guard<std::mutex> qlock(client.queue_mutex);
        std::queue<std::vector<uint8_t>> temp = client.RF_ONDEMANDQUEUE;
        while (!temp.empty())
        {
            int req_id = extract_request_id(temp.front());
            if (req_id >= 0 && req_id != current_request_id)
                return true;
            temp.pop();
        }
        temp = client.RF_RESUMEQUEUE;
        while (!temp.empty())
        {
            int req_id = extract_request_id(temp.front());
            if (req_id >= 0 && req_id != current_request_id)
                return true;
            temp.pop();
        }
    }

    {
        std::lock_guard<std::mutex> lock(active_requests_mutex);
        for (const auto &pair : active_requests)
        {
            if (pair.first != current_request_id)
                return true;
        }
    }
    return false;
}
// ================================================================

void Fuota::process_fuota_queue()
{
    client.print_and_log("(%s) -> Processing FUOTA queue...\n", client.gateway_id);

    // **FIRST PRIORITY: Check for pending Resume FUOTA**
    if (this->resume_fuota_flag == true)
    {
        client.print_and_log("(%s) -> [RESUME FUOTA] 🔄 Processing RESUME FUOTA (from RF_RESUMEQUEUE queue after gateway reconnection)\n", client.gateway_id);

        // **IMPORTANT: Check if still waiting for response - don't resend**
        if (this->waiting_for_response == true)
        {
            client.print_and_log("(%s) -> [RESUME FUOTA] Waiting for meter response (state=%d), skipping resend\n", client.gateway_id, (int)this->ondemand_fuota_state);
        }

        if (this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
        {
            client.print_and_log("(%s) -> [RESUME FUOTA] Starting FSM from GATEWAY_PATH_SILENCE state\n", client.gateway_id);
            this->cansend_fuota_next_command();
        }
        else if (this->ondemand_fuota_state != FUOTA_STATE::IDLE)
        {
            client.print_and_log("(%s) -> [RESUME FUOTA] FSM in progress (state=%d), will continue\n", client.gateway_id, (int)this->ondemand_fuota_state);
            this->cansend_fuota_next_command();
        }
    }

    // If a previous status update marked a terminal completion, handle dequeuing here
    if (this->pending_terminal_complete.load())
    {
        int pid = this->pending_terminal_request_id.load();
        if (pid >= 0)
        {
            std::vector<uint8_t> front_bytes_copy;
            {
                std::lock_guard<std::mutex> qlock(client.queue_mutex);
                if (!client.RF_ONDEMANDQUEUE.empty())
                {
                    front_bytes_copy = client.RF_ONDEMANDQUEUE.front();
                }
            }

            if (!front_bytes_copy.empty())
            {
                std::string front_cmd(front_bytes_copy.begin(), front_bytes_copy.end());
                auto parts = client.split(front_cmd, ':');
                if (!parts.empty())
                {
                    try
                    {
                        int front_req_id = std::stoi(parts[0]);
                        if (front_req_id == pid)
                        {
                            client.print_and_log("(%s) [FUOTA] Dequeuing completed request %d as instructed by status update.\n", client.gateway_id, pid);
                            std::lock_guard<std::mutex> qlock2(client.queue_mutex);
                            if (!client.RF_ONDEMANDQUEUE.empty())
                                client.RF_ONDEMANDQUEUE.pop();
                        }
                    }
                    catch (...)
                    {
                    }
                }
            }
        }
        this->pending_terminal_complete.store(false);
        this->pending_terminal_request_id.store(-1);
    }

    // **STAGE 1: MAIN LOOP - Process On-Demand FUOTA from RF_ONDEMANDQUEUE queue (from MQTT)**
    // Maintain while loop that processes queue: while(!RF_ONDEMANDQUEUE.empty() && fuota_flag == 1)
    while (true)
    {
        const bool resume_lane_active = this->resume_fuota_flag || this->resume_post_initiation;
        const bool has_resume_pending = !client.RF_RESUMEQUEUE.empty();
        const bool has_normal_pending = !client.RF_ONDEMANDQUEUE.empty();

        // Dequeue ONE command under lock and process it
        std::vector<uint8_t> dequeued_cmd;
        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            if (client.FUOTA_flag != 1)
                break;

            if (has_resume_pending && (resume_lane_active || !has_normal_pending))
            {
                dequeued_cmd = client.RF_RESUMEQUEUE.front();
                client.RF_RESUMEQUEUE.pop();
                client.print_and_log("(%s) -> [RESUME FUOTA] 📥 Processing RESUME FUOTA request from RF_RESUMEQUEUE queue\n", client.gateway_id);
            }
            else
            {
                if (client.RF_ONDEMANDQUEUE.empty())
                    break;
                dequeued_cmd = client.RF_ONDEMANDQUEUE.front();
                client.RF_ONDEMANDQUEUE.pop();
                client.print_and_log("(%s) -> [ON-DEMAND FUOTA] 📥 Processing ON-DEMAND FUOTA request from MQTT (from RF_ONDEMANDQUEUE queue)\n", client.gateway_id);
            }
        }

        if (dequeued_cmd.empty())
            continue;

        this->cmd_bytes = dequeued_cmd;

        std::string cmd(this->cmd_bytes.begin(), this->cmd_bytes.end());
        auto parts = client.split(cmd, ':');

        // Validate parts count
        if (parts.size() < 7)
        {
            client.print_and_log("(%s) -> [ERROR] Invalid command format, expected at least 7 parts, got %zu\n", client.gateway_id, parts.size());
            continue; // Skip to next request in queue
        }

        try
        {
            client.request_id = std::stoi(parts[0]);
        }
        catch (const std::exception &e)
        {
            client.print_and_log("(%s) -> [ERROR] Failed to parse request ID: %s\n", client.gateway_id, e.what());
            continue;
        }

        client.print_and_log("(%s) -> [ON-DEMAND FUOTA] Received request_id=%d, cmd=%s\n\n", client.gateway_id, client.request_id, cmd.c_str());
        /* tracking of multi cyclic order */
        if (this->current_cycle_id == 0)
        {
            begin_retry_cycle();
        }

        mark_request_seen_in_cycle(client.request_id);

        // ===== MULTI-GROUP REQUEST CONTEXT FIX (25022026) =====
        // Create context for this request_id and switch to it
        FuotaRequestContext *req_ctx = create_request_context(client.request_id);
        if (!req_ctx)
        {
            client.print_and_log("(%s) -> [ERROR] Failed to create request context for request_id=%d\n", client.gateway_id, client.request_id);
            continue;
        }

        // Attempt to switch active request
        if (!switch_to_request(client.request_id))
        {
            client.print_and_log("(%s) -> [ERROR] Cannot switch to request_id=%d yet (previous request still processing)\n", client.gateway_id, client.request_id);
            // Keep in queue for next cycle
            continue;
        }

        // Now we have an active context, store request details in it
        req_ctx->request_id = client.request_id;

        // **CRITICAL (13022026)**: Clear waiting_for_response flag when switching to new request
        // The flag is per-request, so a stale flag from the previous request should not block new requests
        this->waiting_for_response = false;
        client.print_and_log("(%s) -> [DEQUEUE] Switched to new request %d, cleared waiting_for_response flag\n", client.gateway_id, client.request_id);
        // ================================================================

        // Parse parts[3] for hop_count and primary path only (initially)
        std::string hop_part = parts[3];
        size_t semicolon_pos = hop_part.find(';');

        // Extract primary path (everything before the first semicolon if it exists)
        std::string primary = (semicolon_pos != std::string::npos) ? hop_part.substr(0, semicolon_pos) : hop_part;

        // Form primary path vector
        std::vector<unsigned char> primary_path_vector;
        std::vector<unsigned char> alternate_path_vector;

        // **Parse primary path for hop_count and path data**
        size_t dot_pos = primary.find('.');
        if (dot_pos == std::string::npos)
        {
            client.print_and_log("(%s) -> [ERROR] Invalid primary path format in parts[3]: %s\n", client.gateway_id, hop_part.c_str());
            continue;
        }

        try
        {
            client.hop_count = std::stoi(primary.substr(0, dot_pos));
        }
        catch (const std::exception &e)
        {
            client.print_and_log("(%s) -> [ERROR] Failed to parse hop count: %s\n", client.gateway_id, e.what());
            continue;
        }

        std::string prim_path_str = primary.substr(dot_pos + 1);

        // client.print_and_log("(%s) -> [DEBUG] Parsed primary path: hop_count=%d, path_str=%s\n", client.gateway_id, client.hop_count, prim_path_str.c_str());

        // convert to bytes
        size_t hex_len = prim_path_str.length();
        if (hex_len % 2 != 0)
        {
            client.print_and_log("(%s) -> [ERROR] Invalid hex string length for primary path: %zu\n", client.gateway_id, hex_len);
            continue;
        }

        size_t byte_len = hex_len / 2;
        primary_path_vector.resize(byte_len);
        Utility::ascii_hex_to_bin(primary_path_vector.data(), prim_path_str.c_str(), hex_len);
        //==============================================================================================
        // Set current_fuota_route to primary path
        Targetrouter_path_t *route = (Targetrouter_path_t *)this->current_fuota_route;
        memset(route, 0, sizeof(Targetrouter_path_t));

        route->route_index = 0x00;
        route->hop_count = client.hop_count;
        this->primary_hop_count = client.hop_count;
        client.print_and_log("(%s) -> [ROUTE] Applying PRIMARY route, hop_count = %d, path_str = %s\n", client.gateway_id, client.hop_count, prim_path_str.c_str());

        for (int i = 0; i < client.hop_count && i < MAX_ROUTE_HOPS; ++i)
        {
            // size_t src_offset = (size_t)i * 8 + 4;
            size_t src_offset = ((size_t)(i + 1) * 8) + 4; // Skip gateway (8 bytes),then for each loop Take last 4 bytes of each 8-byte block

            if (src_offset + 4 <= byte_len)
            {
                memcpy(route->paths[i], &primary_path_vector[src_offset], 4);

                client.print_and_log("(%s) -> [ROUTE] Hop[%d] = %02X %02X %02X %02X\n", client.gateway_id, i, route->paths[i][0], route->paths[i][1], route->paths[i][2], route->paths[i][3]);
            }
            else
            {
                client.print_and_log("(%s) -> [ERROR] Invalid offset for hop %d (offset=%zu)\n", client.gateway_id, i, src_offset);
            }
        }

        if (client.hop_count > 0)
        {
            this->update_primary_route(client.gateway_id, primary_path_vector, client.hop_count);
        }
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE; // 21022026
        //===============================================================================================
        if (semicolon_pos != std::string::npos)
        {
            client.print_and_log("(%s) -> [DEBUG] Primary path processed, alternate path detected\n", client.gateway_id);
        }
        else
        {
            client.print_and_log("(%s) -> [DEBUG] Primary path processed, no alternate path\n", client.gateway_id);
        }

        // **Store alternate paths for later use (if present)**
        this->store_alternate_path(hop_part);

        // **EARLY DB FETCH: If no embedded alternates and multi-hop route, fetch from DB immediately**
        // This ensures alternate_hop_count is populated BEFORE timeout decision logic runs
        // so that the timeout handler can check has_alternate_path correctly
        if (this->alternate_hop_count <= 0 && this->primary_hop_count > 1)
        {
            client.print_and_log("(%s) -> [EARLY FETCH] No embedded alternates; fetching from DB for primary route (hop=%d)\n",
                                 client.gateway_id, this->primary_hop_count);

            char qbuf_local[1024] = {0};
            char target_mac_hex[17] = {0};
            snprintf(target_mac_hex, sizeof(target_mac_hex), "%02X%02X%02X%02X%02X%02X%02X%02X",
                     this->ondemand_mac_addr[0], this->ondemand_mac_addr[1],
                     this->ondemand_mac_addr[2], this->ondemand_mac_addr[3],
                     this->ondemand_mac_addr[4], this->ondemand_mac_addr[5],
                     this->ondemand_mac_addr[6], this->ondemand_mac_addr[7]);

            int rc = client.getalternate_source_route_network_from_db(qbuf_local,
                                                                      (unsigned char *)client.gateway_id,
                                                                      (unsigned char *)target_mac_hex,
                                                                      this);

            if (rc == SUCCESS || rc == e_success_0 || rc == 0)
            {
                client.print_and_log("(%s) -> [EARLY FETCH] DB query succeeded for alternates\n", client.gateway_id);

                if (this->alternatepaths)
                {
                    // Find alternate with matching hop_count as primary route
                    int primary_hop_count = this->primary_hop_count;
                    alternate_path_info *cur = this->alternatepaths.get();

                    while (cur)
                    {
                        if (cur->hop_count == primary_hop_count)
                        {
                            client.print_and_log("(%s) -> [EARLY FETCH] Found matching alternate (hop_count=%d)\n",
                                                 client.gateway_id, primary_hop_count);

                            // Copy selected alternate into alternate_path buffer
                            memset(this->alternate_path, 0, sizeof(this->alternate_path));
                            int bytes = std::min((int)cur->hop_count * 4, (int)sizeof(this->alternate_path));
                            memcpy(this->alternate_path, cur->route_path, bytes);
                            this->alternate_hop_count = cur->hop_count;

                            client.print_and_log("(%s) -> [EARLY FETCH] Populated alternate_path (hop_count=%d) — ready for timeout retry\n",
                                                 client.gateway_id, this->alternate_hop_count);
                            break;
                        }
                        cur = cur->next.get();
                    }

                    if (this->alternate_hop_count <= 1)
                    {
                        client.print_and_log("(%s) -> [EARLY FETCH] No alternate found with matching hop_count=%d\n", client.gateway_id, primary_hop_count);
                    }
                }
                else
                {
                    client.print_and_log("(%s) -> [EARLY FETCH] DB returned success but no alternates populated\n", client.gateway_id);
                }
            }
            else
            {
                client.print_and_log("(%s) -> [EARLY FETCH] DB query failed (rc=%d), will attempt fetch later if needed\n", client.gateway_id, rc);
            }
        }

        this->firmware_path = parts[5];
        this->firmware_file = parts[6];

        client.print_and_log("[FUOTA] Dequeued REQ=%d HOP=%d FW=%s (alternates: hop_count=%d)\n",
                             client.request_id, client.hop_count, this->firmware_file.c_str(), this->alternate_hop_count);

        // --- 17042026 PATCH: Check for empty firmware filename and update status in DB before exit/dequeue ---
        if (this->firmware_file.empty() || this->firmware_file == ".")
        {
            client.print_and_log("(%s) -> [ERROR] Firmware filename is empty or invalid, updating status and skipping request\n", client.gateway_id);
            // Update request status to DB as failed due to file not found
            this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*failure*/, client.request_id);
            // Safely complete this request and process next if any
            this->waiting_for_response = false; // Clear waiting flag to allow next request processing
            this->stop_retry_context();
            this->handle_fuota_completion();
            // Check if queue is empty after this, disable FUOTA flag and exit
            bool queue_empty = false;
            {
                std::lock_guard<std::mutex> qlock(client.queue_mutex);
                queue_empty = client.RF_ONDEMANDQUEUE.empty();
            }
            if (queue_empty)
            {
                client.print_and_log("(%s) -> [FUOTA] Queue empty after invalid firmware, disabling FUOTA flag.\n", client.gateway_id);
                client.FUOTA_flag = 0;
                break;
            }
            else
            {
                client.print_and_log("(%s) -> [FUOTA] Dequeuing next request after invalid firmware.\n", client.gateway_id);
                continue;
            }
        }

        // **Extract target MAC from firmware filename**
        size_t us = this->firmware_file.find_last_of('_');
        size_t dot = this->firmware_file.find_last_of('.');

        if (us != std::string::npos && dot != std::string::npos && dot > us)
        {
            std::string mac_str = this->firmware_file.substr(us + 1, dot - us - 1);

            if (mac_str.length() != 8)
            {
                client.print_and_log("(%s) -> [ERROR] Invalid MAC length in filename: %s (expected 8, got %zu)\n", client.gateway_id, mac_str.c_str(), mac_str.length());
                continue;
            }

            memset(requested_target_device, 0, 4);
            Utility::ascii_hex_to_bin(requested_target_device, mac_str.c_str(), mac_str.length());

            client.print_and_log("(%s) -> stage1 -> RequestedTarget MAC = %02X:%02X:%02X:%02X\n", client.gateway_id, requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
        }
        else
        {
            client.print_and_log("(%s) -> [ERROR] Unable to extract target MAC from firmware filename: %s\n", client.gateway_id, this->firmware_file.c_str());
            continue;
        }

        // **STAGE 1 VALIDATION & OPEN FILE: Set up FSM and file operations**
        ondemand_fuota_state = FUOTA_STATE::OPEN_FILE;

        // **Open firmware file and validate**
        std::string app_base_path = this->get_app_base_path();
        std::string out_filepath;

        // Call fileopen function - open_requested_firmware handles file validation and FSM state transition
        this->open_requested_firmware(app_base_path, this->firmware_file, out_filepath);

        // After file open, firmware state should be GATEWAY_PATH_SILENCE or error state
        if (ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
        {
            client.print_and_log("(%s) -> [ERROR] File open failed or firmware invalid, skipping this request\n", client.gateway_id);
            continue; // Skip to next request in queue
        }

        // **Set receive timeout for TX operations (set_recv_timeout)**
        client.set_recv_timeout_for_client(12); // 12-second receive timeout for FUOTA TX

        // **STAGE 2: TX/RX and FSM state progression**
        // Call cansend_fuota_next_command() to start FSM from GATEWAY_PATH_SILENCE state
        int ret = this->cansend_fuota_next_command(); // 03022026
        if (ret == FAILURE)
        {
            continue; // Skip to next request in queue
        }
        else
        {
            client.print_and_log("(%s) -> cansend_fuota_next_command returned: %d\n", client.gateway_id, ret);
            break; // EXIT after sending first command - FSM driven by response handlers
        }
    }

    // **After loop exits (queue empty or waiting for response)**
    // IMPORTANT: Only transition to cleanup if the current FUOTA FSM is IDLE (completed)
    // Do NOT transition prematurely just because queue is empty - the FSM may still be processing!
    bool pending_fuota_work = !this->cmd_bytes.empty() || this->resume_fuota_flag || resume_post_initiation ||
                              !client.RF_ONDEMANDQUEUE.empty() || !client.RF_RESUMEQUEUE.empty();

    if (client.RF_ONDEMANDQUEUE.empty() && client.RF_RESUMEQUEUE.empty() && client.FUOTA_flag == 1)
    {
        if (ondemand_fuota_state == FUOTA_STATE::IDLE || ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
        {
            if (pending_fuota_work)
            {
                client.print_and_log("(%s) -> [FUOTA] FSM idle/rollback but work still pending, restarting from OPEN_FILE\n", client.gateway_id);
                ondemand_fuota_state = FUOTA_STATE::OPEN_FILE;
                this->cansend_fuota_next_command();
            }
            else
            {
                // FSM is idle AND queue is empty - safe to cleanup
                client.print_and_log("(%s) -> [FUOTA] Queue empty and FSM idle, switching to ROLLBACK_TO_NORMAL_COMM_MODE cleanup mode\n", client.gateway_id);
                ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
                this->cansend_fuota_next_command();
            }
        }
        else
        {
            // FSM is still processing (waiting for response) - do NOT transition yet
            client.print_and_log("(%s) -> [FUOTA] Queue FSM still active (state=%d) - waiting for response before cleanup\n", client.gateway_id, (int)ondemand_fuota_state);
        }
    }

    // **Normal exit: return to normal state**
    if (client.RF_ONDEMANDQUEUE.empty() && client.RF_RESUMEQUEUE.empty() && ondemand_fuota_state == FUOTA_STATE::IDLE)
    {
        if (pending_fuota_work)
        {
            client.print_and_log("(%s) -> [FUOTA] Pending work detected while idle, restarting FUOTA from OPEN_FILE\n", client.gateway_id);
            ondemand_fuota_state = FUOTA_STATE::OPEN_FILE;
        }
        else
        {
            client.print_and_log("[FUOTA] No pending FUOTA requests in queue and FSM idle — switching to ROLLBACK_TO_NORMAL_COMM_MODE (normal communications).\n");
            ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
        }
    }
}

void Fuota::store_alternate_path(const std::string &hop_part)
{
    client.print_and_log("(%s) -> Function: store_alternate_path\n", client.gateway_id);

    size_t semicolon_pos = hop_part.find(';');
    if (semicolon_pos == std::string::npos)
    {
        client.print_and_log("(%s) -> [DEBUG] No alternate path present\n", client.gateway_id);
        return;
    }

    std::string alternates = hop_part.substr(semicolon_pos + 1);

    std::stringstream ss(alternates);
    std::string single_alt;

    while (std::getline(ss, single_alt, ';'))
    {
        if (single_alt.empty())
            continue;

        size_t dot_pos = single_alt.find('.');
        if (dot_pos == std::string::npos)
        {
            client.print_and_log("(%s) -> [ERROR] Invalid alternate format: %s\n",
                                 client.gateway_id, single_alt.c_str());
            continue;
        }

        try
        {
            int alt_hop_count = std::stoi(single_alt.substr(0, dot_pos));
            std::string alt_path_str = single_alt.substr(dot_pos + 1);

            // 🔥 ✅ KEY VALIDATION
            const int expected_hop_count = (this->primary_hop_count > 0) ? this->primary_hop_count : client.hop_count;
            if (expected_hop_count > 0 && alt_hop_count != expected_hop_count)
            {
                client.print_and_log("(%s) -> [SKIP] Alternate hop_count %d != primary %d, alternate path skipped: %s\n", client.gateway_id, alt_hop_count, expected_hop_count, single_alt.c_str());
                continue;
            }

            if (this->primary_hop_count <= 0 && expected_hop_count > 0)
            {
                this->primary_hop_count = expected_hop_count;
            }

            size_t hex_len = alt_path_str.length();
            if (hex_len % 2 != 0)
            {
                client.print_and_log("(%s) -> [ERROR] Invalid hex length: %s\n", client.gateway_id, alt_path_str.c_str());
                continue;
            }

            size_t byte_len = hex_len / 2;
            std::vector<unsigned char> alt_path(byte_len);

            Utility::ascii_hex_to_bin(alt_path.data(), alt_path_str.c_str(), hex_len);

            AlternatePath path;
            path.hop_count = alt_hop_count;
            path.path_bytes = alt_path;

            this->alternate_paths.push_back(path);

            // Also populate the linked `alternatepaths` list used by retry logic
            // insert_alternate_path expects the full route format (8 bytes per hop)
            // If `alt_path` is provided in full-hop (8-byte) format this will
            // correctly compress it and link into `alternatepaths` for later use.
            if (!alt_path.empty())
            {
                // Use the currently parsed ondemand target MAC (8 bytes) as meter_mac
                insert_alternate_path(this->ondemand_mac_addr, alt_path.data(), (unsigned char)alt_hop_count, byte_len);

                // Populate the raw 4-byte-per-hop alternate route buffer used by later validation/build logic.
                // The request string stores full 8-byte blocks, so extract the last 4 bytes of each block
                // to match the format expected by build_alternate_route()/validate_request_alternate_route().
                memset(this->alternate_path, 0, sizeof(this->alternate_path));
                this->alternate_hop_count = alt_hop_count;

                size_t hops_to_copy = std::min<size_t>((size_t)alt_hop_count, sizeof(this->alternate_path) / 4);
                for (size_t hop_idx = 0; hop_idx < hops_to_copy; ++hop_idx)
                {
                    size_t src_offset = (hop_idx * 8) + 4;
                    if (src_offset + 4 <= alt_path.size())
                    {
                        memcpy(&this->alternate_path[hop_idx * 4], &alt_path[src_offset], 4);
                        client.print_and_log("(%s) -> [ALT ROUTE] Hop[%zu] = %02X %02X %02X %02X\n",
                                             client.gateway_id, hop_idx,
                                             this->alternate_path[hop_idx * 4],
                                             this->alternate_path[hop_idx * 4 + 1],
                                             this->alternate_path[hop_idx * 4 + 2],
                                             this->alternate_path[hop_idx * 4 + 3]);
                    }
                    else
                    {
                        client.print_and_log("(%s) -> [WARN] Alternate path data truncated at hop %zu\n", client.gateway_id, hop_idx);
                        break;
                    }
                }
            }

            client.print_and_log("(%s) -> [OK] Alternate path stored (hop_count=%d) and registered for retry\n", client.gateway_id, alt_hop_count);
        }
        catch (const std::exception &e)
        {
            client.print_and_log("(%s) -> [ERROR] Exception parsing alternate path: %s\n", client.gateway_id, e.what());
        }
    }
}

// This returns the directory where the program is running, even when started via systemd, service, script, or terminal.
std::string Fuota::get_app_base_path()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);
    namespace fs = std::experimental::filesystem;
    return fs::current_path().string();
}

void Fuota::open_requested_firmware(const std::string &base_dir, const std::string &requested_filename, std::string &out_filepath)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    client.print_and_log("(%s) -> Base path: %s\n", client.gateway_id, base_dir.c_str());

    if (requested_filename.empty())
    {
        client.print_and_log("[ERROR] Requested firmware filename is empty\n");
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        return;
    }

    // Handle char gateway_id[17] properly - use string_view or c_str()
    std::string gateway_str(client.gateway_id); // Convert char[17] to std::string

    namespace fs = std::experimental::filesystem;

    // Build paths safely with filesystem
    fs::path dcu_folder = fs::path(base_dir) / "FUOTA" / "RF" / gateway_str;
    fs::path firmware_path = dcu_folder / requested_filename;

    client.print_and_log("FUOTA folder: %s\n", dcu_folder.c_str());
    client.print_and_log("Requested firmware path: %s\n", firmware_path.c_str());
    client.print_and_log("(%s) -> Checking firmware existence at: %s\n\n", client.gateway_id, firmware_path.c_str());

    // Validate directory existence
    if (!fs::exists(dcu_folder))
    {
        client.print_and_log("[ERROR] FUOTA directory not found: %s\n", dcu_folder.c_str());
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        return;
    }

    if (!fs::exists(firmware_path))
    {
        client.print_and_log("[ERROR] Firmware not found: %s\n", firmware_path.c_str());
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        return;
    }

    // Close previous file handle if open
    if (this->fouta_read_fd)
    {
        fclose(this->fouta_read_fd);
        this->fouta_read_fd = nullptr;
    }

    // Open firmware file
    client.print_and_log("Opening firmware file: %s\n\n", firmware_path.c_str());
    errno = 0;
    this->fouta_read_fd = fopen(firmware_path.c_str(), "rb");
    if (!this->fouta_read_fd)
    {
        client.print_and_log("(%s) -> [ERROR] fopen failed: %s (errno=%d)\n", client.gateway_id, strerror(errno), errno);
        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_OPEN_FAILED, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        return;
    }

    // Extract filename safely
    fs::path filename_path = firmware_path.filename();
    std::string firmware_filename = filename_path.string();

    if (firmware_filename.empty())
    {
        client.print_and_log("(%s) -> [ERROR] Unable to extract firmware filename from: %s\n", client.gateway_id, firmware_path.c_str());
        fclose(this->fouta_read_fd);
        this->fouta_read_fd = nullptr;
        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_SIZE_NULL, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        return;
    }

    // Store state
    this->dcu_folder = dcu_folder.string();
    this->firmware_path = firmware_path.string();
    out_filepath = this->firmware_path;
    client.firmware_path = this->firmware_path;
    client.firmware_filename = std::move(firmware_filename);

    client.print_and_log("(%s) -> Firmware filename extracted: %s\n", client.gateway_id, client.firmware_filename.c_str());

    this->set_latest_firmware_path(this->firmware_path);
    total_firmwaresize = this->get_fw_size(this->firmware_path);

    client.print_and_log("Firmware ready for FUOTA: %s (%ld bytes)\n", this->firmware_path.c_str(), total_firmwaresize);

    ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
}

void Fuota::set_latest_firmware_path(const std::string &path)
{
    client.print_and_log("%s start\n", __FUNCTION__);
    this->latest_firmware_path = path;
}

int Fuota::dynamic_fuota_calculate()
{
    client.print_and_log("(%s) -> sector divide, state:%d\n", client.gateway_id, this->ondemand_fuota_state);
    client.print_and_log("(%s) -> Firmware Path: %s\n", client.gateway_id, this->dcu_folder.c_str());

    if (this->dcu_folder.empty())
    {
        return e_failure;
    }

    this->ondemand_fuota_update_status(FuotaProgStatus::SEND_FIRMWAREINFO, 1 /*success*/, this->current_active_request_id.load());

    client.print_and_log("(%s) -> Router Path Count: %d\n", client.gateway_id, client.hop_count);

    session.header_len = this->calculate_dynamic_header_len(client.hop_count);
    session.file = client.firmware_path;

    client.print_and_log("(%s) -> Firmware file found: %s\n", client.gateway_id, session.file.c_str());

    if (session.file.empty())
    {
        client.print_and_log("(%s) -> [ERROR] No firmware file available at runtime\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
    }
    else
    {
        // Close old file handle
        if (this->fouta_read_fd != nullptr)
        {
            fclose(this->fouta_read_fd);
            this->fouta_read_fd = nullptr;
        }

        // Open .bin
        client.print_and_log("(%s) -> Attempting to open firmware file: %s\n", client.gateway_id, session.file.c_str());
        session.file_ptr = fopen(session.file.c_str(), "rb");
        if (!session.file_ptr)
        {
            client.print_and_log("(%s) -> [ERROR] Unable to open firmware file: %s, error: %s\n", client.gateway_id, session.file.c_str(), strerror(errno));
            this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*success*/, this->current_active_request_id.load());
            this->waiting_for_response = false;
            this->stop_retry_context();
            this->handle_fuota_completion();
        }

        this->set_latest_firmware_path(session.file);
        this->fouta_read_fd = session.file_ptr;

        // Get firmware size
        session.firmware_size = this->get_fw_size(session.file);
        this->total_firmwaresize = session.firmware_size;

        session.flash_page_count = this->get_max_page_count(session.firmware_size);
        session.flash_subpage_count = this->get_max_sub_page_count(session.header_len);

        flash_page = session.flash_page_count;
        flash_sub_page = session.flash_subpage_count;

        client.print_and_log("(%s) -> Header Len:%d, FW Size:%ld, Pages:%d, SubPages:%d\n", client.gateway_id, session.header_len, session.firmware_size, flash_page, flash_sub_page);
    }
    return e_success_1;
}

int Fuota::resume_dynamicfuotacalculate()
{
    client.print_and_log("(%s) -> %s sector divide, state:%d\n", client.gateway_id, __FUNCTION__, this->ondemand_fuota_state);
    client.print_and_log("(%s) -> Firmware Path: %s\n", client.gateway_id, this->dcu_folder.c_str());

    if (this->dcu_folder.empty())
    {
        return e_failure;
    }

    this->ondemand_fuota_update_status(FuotaProgStatus::SEND_FIRMWAREINFO, 1 /*success*/, this->current_active_request_id.load());
    // int path_count = 0;
    client.print_and_log("(%s) -> Router PathCount: %d\n", client.gateway_id, client.hop_count); // 22012026

    session.header_len = this->calculate_dynamic_header_len(client.hop_count);
    session.file = this->latest_firmware_path; // 27012026

    client.print_and_log("(%s) -> Firmware file found: %s\n", client.gateway_id, session.file.c_str());

    if (session.file.empty())
    {
        client.print_and_log("(%s) -> [ERROR] No firmware file available at runtime\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        // return e_failure;
    }
    else
    {
        // Close old file handle23012026
        if (this->fouta_read_fd)
        {
            fclose(this->fouta_read_fd);
            this->fouta_read_fd = nullptr;
        }

        // Open .bin
        client.print_and_log("(%s) -> Attempting to open resume firmware file: %s\n", client.gateway_id, session.file.c_str());
        session.file_ptr = fopen(session.file.c_str(), "rb");
        if (!session.file_ptr)
        {
            client.print_and_log("(%s) -> [ERROR]  Unable to open firmware:%s\n", client.gateway_id, strerror(errno));
            this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*failure*/, this->current_active_request_id.load());
            this->waiting_for_response = false;
            this->stop_retry_context();
            this->handle_fuota_completion();
        }

        this->set_latest_firmware_path(session.file);
        this->fouta_read_fd = session.file_ptr;

        // Get firmware size
        session.firmware_size = this->get_fw_size(session.file);
        this->total_firmwaresize = session.firmware_size;

        session.flash_page_count = this->get_max_page_count(session.firmware_size);
        session.flash_subpage_count = this->get_max_sub_page_count(session.header_len);

        flash_page = session.flash_page_count;
        flash_sub_page = session.flash_subpage_count;

        client.print_and_log("(%s) -> Header Len:%d, FW Size:%ld, Pages:%d, SubPages:%d\n", client.gateway_id, session.header_len, session.firmware_size, flash_page, flash_sub_page);
    }
    return e_success_1;
}

long Fuota::get_fw_size(const std::string &file_path)
{
    client.print_and_log("%s start\n", __FUNCTION__);
    struct stat st;
    if (stat(file_path.c_str(), &st) == 0)
        return st.st_size;

    perror("stat failed");
    return -1;
}

unsigned int Fuota::get_max_page_count(long fw_size)
{
    client.print_and_log("%s start\n", __FUNCTION__);
    auto pages = static_cast<unsigned int>(fw_size / this->sector_value);
    if ((fw_size % this->sector_value))
        pages += 1;
    client.print_and_log("(%s) -> mxpgcount: %u\n", client.gateway_id, pages);
    return pages;
}

int Fuota::calculate_dynamic_header_len(uint8_t routerpath_count)
{
    int base_len = 13; // Default base header size (no router i.e Gateway node)
    if (routerpath_count == 1 || routerpath_count == 0)
    {
        client.print_and_log("(%s) -> Path_count: %d,  headersize: %d, hop size:%d\n", client.gateway_id, routerpath_count, base_len, (routerpath_count * 4));
        // routerpath_count = 0; // 30092025
        return base_len + 4;
    }
    else
    {
        client.print_and_log("(%s) -> Pathcount: %d,  headersize: %d, hop size:%d\n", client.gateway_id, routerpath_count, base_len, (routerpath_count * 4));

        return base_len + (routerpath_count * 4);
    }
}

int Fuota::get_max_payload_size(int header_len)
{
    int hopdevice_headerlen = (PHY_LAYER_PKT_SIZE - header_len - FUOTA_CMD_LEN);

    client.print_and_log("(%s) -> Header size = %d\n", client.gateway_id, hopdevice_headerlen);
    if (hopdevice_headerlen < 0)
    {
        client.print_and_log("(%s) -> header_len: %d\n", client.gateway_id, header_len);
        return (PHY_LAYER_PKT_SIZE - 25);
    }
    return (PHY_LAYER_PKT_SIZE - header_len - FUOTA_CMD_LEN);
}

int Fuota::get_max_sub_page_count(int header_len)
{
    client.print_and_log("%s start\n", __FUNCTION__);
    int subpgcount = ((this->sector_value / this->get_max_payload_size(header_len)) + 1);
    this->meter_max_sub_page_count = subpgcount;
    client.print_and_log("(%s) -> subpgcount: %d\n", client.gateway_id, subpgcount);
    if (subpgcount < 0)
    {
        client.print_and_log("(%s) -> get_max_payload_size(header_len): %d\n", client.gateway_id, this->get_max_payload_size(header_len));
        return e_failure;
    }
    return ((this->sector_value / this->get_max_payload_size(header_len)) + 1);
}

int Fuota::get_min_payload_size(int header_len)
{
    client.print_and_log("%s start\n", __FUNCTION__);
    int max_payload = this->get_max_payload_size(header_len);
    int subpage_count = this->get_max_sub_page_count(header_len);
    int min_payload = (this->sector_value - ((subpage_count - 1) * max_payload));

    client.print_and_log("(%s) -> minpayloadsize: %d\n", client.gateway_id, min_payload);
    return min_payload;
}

int Fuota::client_get_time(char *time_str)
{
    char rxd_time[26] = {0};
    int millisec;
    struct tm newtime;
    time_t ltime;
    struct timeval tv;
    const char *fmt = "%Y-%m-%d %X";
    gettimeofday(&tv, NULL);

    millisec = lrint(tv.tv_usec / 1000.0); // Round to nearest millisec
    if (millisec >= 1000)
    {
        millisec -= 1000;
        tv.tv_sec++;
    }
    ltime = time(&ltime);
    localtime_r(&ltime, &newtime);

    if (strftime(rxd_time, sizeof(rxd_time), fmt, &newtime) == 0)
    {
        fprintf(stderr, "strftime returned 0");
        return -1;
    }
    sprintf(time_str, "%s", rxd_time);
    return millisec;
}

int Fuota::frame_pmesh_ota_cmd_header(unsigned char packet_type, unsigned char *cmd_data, int cmd_len)
{
    client.print_and_log("(%s) -> %s \n", client.gateway_id, __FUNCTION__);

    client.print_and_log("(%s) -> Requested cmd len (%d) is: ", client.gateway_id, cmd_len);
    for (int i = 0; i < cmd_len; i++)
    {
        client.print_and_log("%02X ", cmd_data[i]);
    }
    client.print_and_log("\n");

    // struct data_query_header *ptr;
    struct common_header *c;
    unsigned char *pkt_buffer, *t;

    this->client_tx_buffer[0] = HES_START_BYTE;

    pkt_buffer = &this->client_tx_buffer[1];
    c = (struct common_header *)pkt_buffer;

    // Defensive: If source and destination are the same (gateway direct node), force hop_count = 0
    // This prevents uninitialized/corrupted hop_count when DB/source table is missing
    bool is_gateway_direct = false;
    Utility::extract_ids((const char *)client.gateway_id, this->panid, this->dcu_short_addr);
    // Defensive: If hop_count is invalid or zero, or first hop matches gateway, force hop_count = 0
    if (this->router_path.hop_count == 0 || this->router_path.hop_count > MAX_ROUTE_HOPS)
    {
        this->router_path.hop_count = 0;
        is_gateway_direct = true;
    }
    else if (memcmp(&this->router_path.paths[0], this->dcu_short_addr, 4) == 0)
    {
        this->router_path.hop_count = 0;
        is_gateway_direct = true;
    }

    client.print_and_log("(%s) -> Hopcount: %d ,Hop array size: %d ", client.gateway_id, this->router_path.hop_count, (this->router_path.hop_count * 4));
    client.print_and_log(" , Cmd length: %d\n", cmd_len);

    client.print_and_log("(%s) -> Packet length: %d", client.gateway_id, c->pkt_length);
    client.print_and_log(", Router Count: %d\n", this->router_path.hop_count);

    // Copy PAN ID
    memcpy(&c->panid[0], this->panid, 4);
    client.print_and_log("(%s) -> Panid: ", client.gateway_id);
    for (int i = 0; i < 4; i++)
        client.print_and_log("%02X ", ((unsigned char *)&c->panid)[i]);
    client.print_and_log("\n");

    c->flags = packet_type;
    t = pkt_buffer + sizeof(struct common_header);
    req_header = (struct data_query_header *)t;

    memcpy(req_header->source_address, this->dcu_short_addr, 4); // Source address is last 4 bytes of DCU ID
    client.print_and_log("(%s) -> Source Address: ", client.gateway_id);
    for (int i = 0; i < 4; i++)
        client.print_and_log("%02X ", ((unsigned char *)&req_header->source_address)[i]);
    client.print_and_log("\n");

    client.print_and_log("(%s) -> Destination Address: ", client.gateway_id);
    for (int i = 0; i < 4; i++)
        client.print_and_log("%02X ", ((unsigned char *)&req_header->addr_array[0])[i]);
    client.print_and_log("\n");

    client.print_and_log("------------------Arranging Pmeshheader------------\n");

    // Fill router data
    req_header->num_routers = this->router_path.hop_count;
    req_header->router_index = 0;

    if (this->router_path.hop_count == 0)
    {
        client.print_and_log("Gateway is direct node\n");
        memcpy(&req_header->addr_array[0], req_header->source_address, 4);
    }
    else
    {
        client.print_and_log("Gateway is under node\n");
        memcpy(&req_header->addr_array[0], &this->router_path.paths[0], this->router_path.hop_count * 4);
    }

    // Calculate packet length
    if (this->router_path.hop_count == 0)
    {
        c->pkt_length = sizeof(struct common_header) + 6 /*source + router Index + num of router*/ + /*dest*/ 4 + cmd_len;
    }
    else
    {
        c->pkt_length = sizeof(struct common_header) + 6 + (this->router_path.hop_count * 4) + cmd_len;
    }

    // Append command data
    if (cmd_len != 0)
    {
        if (this->router_path.hop_count == 0)
        {
            memcpy(&req_header->addr_array[4], &cmd_data[0], cmd_len);
        }
        else
        {
            memcpy(&req_header->addr_array[this->router_path.hop_count * 4], &cmd_data[0], cmd_len);
        }
    }

    return e_success_0;
}

LastSectorStatus Fuota::rffuota_read_lastsector_page_and_subpage_status()
{
    client.print_and_log("(%s)-> %s \n", client.gateway_id, __FUNCTION__);
    LastSectorStatus st;
    this->ondemand_fuota_update_status(FuotaProgStatus::GET_P_SUB_PAGE_COUNT, 1, this->current_active_request_id.load());

    // Reset failure counter on new read attempt
    // Note: Failures are tracked cumulatively across multiple calls

    client.print_and_log("(%s) -> RF FUOTA Target node at lastsector read", client.gateway_id);

    client.print_and_log("\n");

    // Prepare a query command into a local buffer ota for RF FUOTA
    // this->frame_pmesh_ota_cmd_header(FUOTA_DATA_QUERY, this->lastsector_page_read, sizeof(this->lastsector_page_read));

    /* FIX (22Apr2026): Always use requested_target_device as authoritative target, never blind hop_count selection.
       Why: current_fuota_route may have incorrect hop_count or incomplete path.
            The ONLY authoritative target is requested_target_device from the FUOTA request.
            Lookup the correct route from database using the authoritative target MAC.
    */
    unsigned char final_dest_mac[8] = {0};

    // Build 8-byte MAC: Gateway prefix (first 4 bytes) + FUOTA target (last 4 bytes)
    Utility::ascii_hex_to_bin(final_dest_mac, client.gateway_id, 16);

    /* CRITICAL: Always use requested_target_device directly as the authoritative final destination. */
    memcpy(&final_dest_mac[4], this->requested_target_device, 4);

    client.print_and_log("(%s) -> Lastsector read: Using authoritative FUOTA target = %02X%02X%02X%02X (from requested_target_device)\n",
                         client.gateway_id, final_dest_mac[4], final_dest_mac[5], final_dest_mac[6], final_dest_mac[7]);

    /* Look up the correct route from database for this target device */
    router_path_t correct_route;
    memset(&correct_route, 0, sizeof(correct_route));
    this->get_target_node_route(final_dest_mac, &correct_route);

    router_path_t resolved_route;
    memset(&resolved_route, 0, sizeof(resolved_route));

    if (correct_route.hop_count > 0 && correct_route.hop_count <= 32)
    {
        resolved_route = correct_route;
        client.print_and_log("(%s) -> Database route found: %d hop(s)\n", client.gateway_id, resolved_route.hop_count);
        for (int i = 0; i < resolved_route.hop_count; ++i)
        {
            client.print_and_log("(%s) ->   Hop[%d]: %02X %02X %02X %02X\n", client.gateway_id, i,
                                 resolved_route.paths[i][0], resolved_route.paths[i][1],
                                 resolved_route.paths[i][2], resolved_route.paths[i][3]);
        }
    }
    else
    {
        client.print_and_log("(%s) -> WARNING: No database route found, checking current_fuota_route/current resume route, hop count:%d\n", client.gateway_id, correct_route.hop_count);

        router_path_t *current_route = reinterpret_cast<router_path_t *>(this->current_fuota_route);
        if (current_route && current_route->hop_count > 0)
        {
            resolved_route = *current_route;
            client.print_and_log("(%s) -> Using current_fuota_route as fallback (hop_count=%u)\n", client.gateway_id, resolved_route.hop_count);
        }
        else if (this->router_path.hop_count > 0)
        {
            for (int i = 0; i < this->router_path.hop_count && i < MAX_ROUTE_HOPS; ++i)
            {
                memcpy(resolved_route.paths[i], &this->router_path.paths[i * 4], 4);
            }
            resolved_route.hop_count = this->router_path.hop_count;
            client.print_and_log("(%s) -> Using restored router_path as fallback (hop_count=%u)\n", client.gateway_id, resolved_route.hop_count);
        }
    }

    memcpy(this->ondemand_mac_addr, final_dest_mac, 8);

    router_path_t *route_to_use = (resolved_route.hop_count > 0) ? &resolved_route : nullptr;
    this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, this->lastsector_page_read, sizeof(this->lastsector_page_read), this->ondemand_mac_addr, route_to_use);

    int length = this->client_tx_buffer[1] + 1;
    if (length <= 0)
    {
        client.print_and_log("(%s) -> frame headerbuild failed\n", client.gateway_id);
        return st;
    }

    const int MAX_RETRY = 3;
    int error_invalid_response = 0; // Track invalid/delayed responses
    int error_cmd_in_progress = 0;  // Track device command-in-progress (0x07)
    int error_device_busy = 0;      // Track pmeshTimeout (0x06)
    int error_read_failed = 0;      // Track read failures
    const char *exhausted_error_category = nullptr;

    auto try_lastsector_read_for_route = [&](const char *path_label, router_path_t *route_to_use, bool is_alternate_path, LastSectorStatus &path_status) -> bool
    {
        path_status = {};
        client.print_and_log("(%s) -> [LASTSECTOR_READ] Trying %s path (hop_count=%d)\n",
                             client.gateway_id, path_label, route_to_use ? route_to_use->hop_count : 0);

        this->use_alternate_fuota_route = is_alternate_path;
        this->using_alternate_path = is_alternate_path;
        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY,
                                                                  this->lastsector_page_read,
                                                                  sizeof(this->lastsector_page_read),
                                                                  this->ondemand_mac_addr,
                                                                  route_to_use);

        int length = this->client_tx_buffer[1] + 1;
        if (length <= 0)
        {
            client.print_and_log("(%s) -> frame headerbuild failed for %s path\n", client.gateway_id, path_label);
            return false;
        }

        for (int attempt = 1; attempt <= MAX_RETRY; ++attempt)
        {
            client.print_and_log("(%s) -> Attempt %d to read lastsector page via %s path\n", client.gateway_id, attempt, path_label);
            ssize_t sent = write(client.get_client_socket(), this->client_tx_buffer, this->client_tx_buffer[1] + 1);
            if (sent < 0)
            {
                client.print_and_log("(%s) -> Error sending lastSector_page read failed:%d \n", client.gateway_id, strerror(errno));
                continue;
            }

            char txdtime[26] = {0};
            int millisec = this->client_get_time(txdtime);
            client.print_and_log("TX:[%s] -> [%s.%03d] = ", client.gateway_id, txdtime, millisec);
            client.print_Tx_Rx("TX:[%s] -> [%s.%03d] = ", client.gateway_id, txdtime, millisec);
            for (int i = 0; i < sent; ++i)
            {
                client.print_and_log("%02X ", this->client_tx_buffer[i]);
                client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
            }
            client.print_and_log("\n");
            client.print_Tx_Rx("\n");

            uint8_t resp[512] = {0};
            ssize_t rlen = read(client.get_client_socket(), resp, sizeof(resp));

            if (rlen <= 0)
            {
                error_read_failed++;
                client.print_and_log("(%s) -> Read failed or timedout:%d resplen:%d (attempt:%d) [error_count=%d]\n", client.gateway_id, strerror(errno), rlen, attempt, error_read_failed);
                continue;
            }

            char rxdtime[26] = {0};
            millisec = this->client_get_time(rxdtime);
            client.print_and_log("RX [%s] -> [%s.%03d] = ", client.gateway_id, rxdtime, millisec);
            client.print_Tx_Rx("RX [%s] -> [%s.%03d] = ", client.gateway_id, rxdtime, millisec);
            for (ssize_t i = 0; i < rlen; i++)
            {
                client.print_and_log("%02X ", resp[i]);
                client.print_Tx_Rx("%02X ", resp[i]);
            }
            client.print_and_log("\n");
            client.print_Tx_Rx("\n");

            if (rlen > 0 && (resp[2] == 0x09 && (resp[rlen - 1] == 0x07 || resp[rlen - 1] == 0x06 || resp[rlen - 1] == 0x01)))
            {
                if (resp[rlen - 1] == 0x07)
                {
                    error_cmd_in_progress++;
                    client.print_and_log("(%s) -> Command-in-progress (status=0x07) received - waiting before retrying... [error_count=%d]\n", client.gateway_id, error_cmd_in_progress);
                    this->wait_after_flash(12, this->thread_run);
                }
                else
                {
                    error_device_busy++;
                    client.print_and_log("(%s) -> Device busy (status=0x06) received go for retrying... [error_count=%d]\n", client.gateway_id, error_device_busy);
                }
                continue;
            }

            const int MIN_LASTSECTOR_RESP_LEN = 8;
            if (rlen < MIN_LASTSECTOR_RESP_LEN || resp[rlen - 7] != 0x0D)
            {
                error_invalid_response++;
                client.print_and_log("(%s) -> Invalid Packet of response or packet too short (len=%zd) [error_count=%d]\n",
                                     client.gateway_id, rlen, error_invalid_response);
                if (rlen >= 8)
                    client.print_and_log("(%s) -> Treating as invalid/delayed/noresp/timeout and retrying...%02X %02X\n",
                                         client.gateway_id, resp[rlen - 8], resp[rlen - 7]);
                else
                    client.print_and_log("(%s) -> Treating as invalid/delayed/noresp/timeout and retrying... (short response)\n",
                                         client.gateway_id);
                continue;
            }

            if (resp[2] == 0x0A && (resp[rlen - 1] != 0x06 && resp[rlen - 1] != 0x07))
            {
                client.print_and_log("(%s) ->valid response (0x0A)\n", client.gateway_id);
            }
            else if (resp[2] == 0x09 && (resp[rlen - 1] == 0x06))
            {
                client.print_and_log("(%s) -> Retry-type response received - retrying...\n", client.gateway_id);
                continue;
            }
            else if (resp[2] == 0x09 && (resp[rlen - 1] == 0x07))
            {
                client.print_and_log("(%s) -> Device busy response received - waiting longer before retrying...\n", client.gateway_id);
                this->wait_after_flash(12, this->thread_run);
                continue;
            }
            else if (resp[2] != 0x0A)
            {
                client.print_and_log("(%s) -> Received response with status: 0x%02X\n", client.gateway_id, resp[2]);
                continue;
            }

            int expected_hdr_len = this->update_fuota_response_buff();
            ssize_t idx_subpage = expected_hdr_len + 7;
            ssize_t idx_page_hi = expected_hdr_len + 5;
            ssize_t idx_page_lo = expected_hdr_len + 6;

            int max_subpage = this->meter_max_sub_page_count > 0 ? this->meter_max_sub_page_count : this->get_max_sub_page_count(this->FUOTA_Cmd_Header_Len);
            unsigned int max_page = 0;
            if (this->total_firmwaresize > 0 && this->sector_value > 0)
                max_page = this->get_max_page_count(this->total_firmwaresize);

            auto is_invalid_response = [&](int page, int subpage)
            {
                return page == 0xFFFF || subpage == 0xFF || (max_page > 0 && (unsigned int)page >= max_page) || (max_subpage > 0 && subpage >= max_subpage);
            };

            if (rlen > idx_page_lo)
            {
                client.print_and_log("(%s) -> --------------valid responses----------\n", client.gateway_id);
                int page = (resp[idx_page_hi] << 8) | resp[idx_page_lo];
                int subpage = resp[idx_subpage];

                if (is_invalid_response(page, subpage))
                {
                    client.print_and_log("(%s) -> Invalid lastsector response values: page = 0x%04X subpage = 0x%02X; retrying...\n", client.gateway_id, page, subpage);
                    continue;
                }

                path_status.subpage = subpage;
                path_status.page = page;
                client.print_and_log("(%s) -> subPage:%d\n", client.gateway_id, path_status.subpage);
                client.print_and_log("(%s) -> Page:%d\n", client.gateway_id, path_status.page);
                path_status.valid = true;
                return true;
            }
            else
            {
                client.print_and_log("(%s) -> FUOTA page mis-match framing the response\n", client.gateway_id);

                if (rlen >= 6)
                {
                    path_status.subpage = resp[rlen - 2];
                    path_status.page = resp[rlen - 3];
                    client.print_and_log("(%s) -> Fallback parsed page:%d subpage:%d\n", client.gateway_id, path_status.page, path_status.subpage);

                    if (is_invalid_response(path_status.page, path_status.subpage))
                    {
                        client.print_and_log("(%s) -> Invalid fallback lastsector response values: page=0x%04X subpage=0x%02X; retrying...\n", client.gateway_id, path_status.page, path_status.subpage);
                        continue;
                    }
                    path_status.valid = true;
                }
                return path_status.valid;
            }
        }

        client.print_and_log("(%s) -> [LASTSECTOR_READ] %s summary Invalid/Delayed: %d, CmdInProgress(0x07): %d, DeviceBusy(0x06): %d, ReadFailed: %d\n", client.gateway_id, path_label, error_invalid_response, error_cmd_in_progress, error_device_busy, error_read_failed);
        return false;
    };

    LastSectorStatus primary_path_status{};
    bool primary_path_success = try_lastsector_read_for_route("primary", &resolved_route, false, primary_path_status);

    if (!primary_path_success && resolved_route.hop_count > 1)
    {
        client.print_and_log("(%s) -> [LASTSECTOR_READ] Primary path exhausted; trying alternate route for lastsector read\n", client.gateway_id);
        if (this->build_alternate_route(final_dest_mac))
        {
            router_path_t *alternate_route = reinterpret_cast<router_path_t *>(this->current_fuota_route);
            LastSectorStatus alternate_path_status{};
            if (try_lastsector_read_for_route("alternate", alternate_route, true, alternate_path_status))
            {
                st = alternate_path_status;
            }
            else
            {
                st = alternate_path_status;
            }
        }
        else
        {
            client.print_and_log("(%s) -> [LASTSECTOR_READ] No alternate route available for lastsector read\n", client.gateway_id);
        }
    }
    else if (primary_path_success)
    {
        st = primary_path_status;
    }

    // --- Summary of internal retry attempts ---
    client.print_and_log("(%s) -> [LASTSECTOR_READ SUMMARY] Invalid/Delayed: %d, CmdInProgress(0x07): %d, DeviceBusy(0x06): %d, ReadFailed: %d\n", client.gateway_id, error_invalid_response, error_cmd_in_progress, error_device_busy, error_read_failed);

    if (!st.valid)
    {
        if (error_invalid_response >= MAX_RETRY)
        {
            exhausted_error_category = "INVALID/DELAYED";
        }
        else if (error_cmd_in_progress >= MAX_RETRY)
        {
            exhausted_error_category = "CMD_IN_PROGRESS";
        }
        else if (error_device_busy >= MAX_RETRY)
        {
            exhausted_error_category = "DEVICE_BUSY";
        }
        else if (error_read_failed >= MAX_RETRY)
        {
            exhausted_error_category = "READ_FAILED";
        }

        if (exhausted_error_category != nullptr)
        {
            // Failed to read lastsector page after a specific error category exhausted its own retry budget.
            this->lastsector_read_failure_count++;

            client.print_and_log("(%s) -> [LASTSECTOR_READ] Category '%s' hit %d retries. Failure count: %d/%d\n",
                                 client.gateway_id, exhausted_error_category, MAX_RETRY,
                                 this->lastsector_read_failure_count, MAX_LASTSECTOR_READ_FAILURES);

            if (this->lastsector_read_failure_count >= MAX_LASTSECTOR_READ_FAILURES)
            {
                client.print_and_log("(%s) -> [LASTSECTOR_READ] CRITICAL: %s retries exhausted. Exiting FUOTA mode.\n",
                                     client.gateway_id, exhausted_error_category);

                // Update FUOTA status to indicate failure to get page/subpage count
                this->ondemand_fuota_update_status(FuotaProgStatus::GET_P_SUB_PAGE_COUNT, 0 /* error_code */, this->current_active_request_id.load());

                // Exit FUOTA mode by calling completion handler
                this->waiting_for_response = false;
                this->stop_retry_context();
                this->lastsector_read_failure_count = 0; // Reset for next request
                // Mark that this path triggered a terminal FUOTA abort so callers can return FUOTA_ABORT
                this->lastsector_triggered_fuota_abort = true;

                return st; // Return invalid status (will not be used as we already handled completion)
            }
        }
        else
        {
            client.print_and_log("(%s) -> [LASTSECTOR_READ] No single error category reached %d retries; returning soft failure without aborting FUOTA.\n", client.gateway_id, MAX_RETRY);
        }
    }
    else
    {
        // Successful read - reset failure counter
        if (this->lastsector_read_failure_count > 0)
        {
            client.print_and_log("(%s) -> [LASTSECTOR_READ] Success after %d previous failures. Resetting counter.\n", client.gateway_id, this->lastsector_read_failure_count);
            this->lastsector_read_failure_count = 0;
        }
    }
    return st;
}

void Fuota::insert_alternate_path(const unsigned char *mac_address, const unsigned char *route_path_full, unsigned char hop_count, size_t route_path_full_len)
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    if (!mac_address || !route_path_full || hop_count == 0)
    {
        client.print_and_log("(%s) -> ERROR: insert_alternate_path invalid arguments\n", client.gateway_id);
        return;
    }

    auto new_path = std::make_unique<alternate_path_info>();

    // Copy target meter MAC (8 bytes)
    memcpy(new_path->meter_mac_address, mac_address, 8);

    // Clear compressed route buffer first
    memset(new_path->route_path, 0, sizeof(new_path->route_path));

    size_t expected_compressed_len = (size_t)hop_count * 4;
    size_t full_hop_len = (size_t)hop_count * 8;
    size_t route_offset = 0;
    size_t hop_stride = 0;
    bool is_compressed_route = false;

    if (route_path_full_len == expected_compressed_len)
    {
        // Already compressed path: 4 bytes per hop
        route_offset = 0;
        hop_stride = 4;
        is_compressed_route = true;
    }
    else if (route_path_full_len == full_hop_len)
    {
        // Full hops without gateway prefix: each hop is 8 bytes
        route_offset = 0;
        hop_stride = 8;
    }
    else if (route_path_full_len == full_hop_len + 8)
    {
        // Full hops with gateway prefix: skip initial gateway address
        route_offset = 8;
        hop_stride = 8;
    }
    else if (route_path_full_len >= full_hop_len + 8)
    {
        // Extra bytes present; assume gateway prefix + hops
        route_offset = 8;
        hop_stride = 8;
    }
    else
    {
        client.print_and_log("(%s) -> WARNING: Unexpected route_path_full_len=%zu for hop_count=%u. Trying fallback compression\n",
                             client.gateway_id, route_path_full_len, hop_count);
        if (route_path_full_len >= expected_compressed_len)
        {
            route_offset = 0;
            hop_stride = 8;
        }
        else
        {
            route_offset = 0;
            hop_stride = 4;
            is_compressed_route = true;
        }
    }

    for (int i = 0; i < hop_count; ++i)
    {
        size_t src_offset = route_offset + (size_t)i * hop_stride;
        if (!is_compressed_route)
            src_offset += 4; // use the last 4 bytes of each 8-byte hop

        size_t dst_offset = (size_t)i * 4;

        if (src_offset + 4 <= route_path_full_len && dst_offset + 4 <= sizeof(new_path->route_path))
        {
            memcpy(&new_path->route_path[dst_offset], &route_path_full[src_offset], 4);
        }
        else
        {
            client.print_and_log("(%s) -> Warning: invalid hop offset while compressing route! src_offset=%zu route_path_full_len=%zu\n",
                                 client.gateway_id, src_offset, route_path_full_len);
            memset(&new_path->route_path[dst_offset], 0, 4);
        }
    }
    new_path->hop_count = hop_count;

    // Link into list
    if (!this->alternatepaths)
    {
        this->alternatepaths = std::move(new_path);
    }
    else
    {
        alternate_path_info *cur = this->alternatepaths.get();
        while (cur->next)
            cur = cur->next.get();
        cur->next = std::move(new_path);
    }
}

void Fuota::print_alternate_paths()
{
    client.print_and_log("Function:%s \n", __FUNCTION__);
    const alternate_path_info *cur = this->alternatepaths.get();
    int index = 1;

    while (cur)
    {
        client.print_and_log("Alternate Path #%d:\n", index++);

        client.print_and_log("  MAC: ");
        for (int i = 0; i < 8; i++)
            client.print_and_log("%02X", cur->meter_mac_address[i]);
        client.print_and_log("\n");

        client.print_and_log("  Hop Count: %u\n", cur->hop_count);

        client.print_and_log("  ROUTE PATH: ");
        for (int i = 0; i < cur->hop_count * 4; i++)
            client.print_and_log("%02X", cur->route_path[i]);
        client.print_and_log("\n\n");

        cur = cur->next.get();
    }
}

int Fuota::frame_pmesh_fuota_cmd_header_for_target_node(unsigned char packet_type, unsigned char *cmd_data, int cmd_len, unsigned char *target_mac, router_path_t *target_route)
{
    (void)packet_type;
    (void)cmd_len;
    (void)cmd_data;

    client.print_and_log("(%s): ", client.gateway_id, "\n", __FUNCTION__);

    if (!target_route)
    {
        client.print_and_log("(%s) =  target_route is NULL\n", client.gateway_id);
        return e_failure;
    }
    if (!target_mac)
    {
        client.print_and_log("(%s) = target_mac is NULL\n", client.gateway_id);
        return e_failure;
    }
    if (!cmd_data || cmd_len <= 0)
    {
        client.print_and_log("(%s) = Invalid command data or length\n", client.gateway_id);
        return e_failure;
    }

    // basic header init
    this->client_tx_buffer[0] = HES_START_BYTE;
    unsigned char *pkt_buffer = &this->client_tx_buffer[1];

    struct common_header *c = (struct common_header *)pkt_buffer;
    unsigned char *t = pkt_buffer + sizeof(struct common_header);
    struct data_query_header *ptr = (struct data_query_header *)t;

    // Top get the panid and gateway serial number from the gateway id
    Utility::extract_ids((const char *)client.gateway_id, this->panid, this->dcu_short_addr);

    // PAN ID & flags — ensure correct copy (panid is 4 bytes)
    memcpy(&c->panid[0], this->panid, 4);
    client.print_and_log("PANID: ");
    for (int i = 0; i < 4; i++)
    {
        client.print_and_log("%02X ", ((unsigned char *)&c->panid)[i]);
    }

    // Source address — ensure correct copy (source_address is 4 bytes)
    memcpy(&ptr->source_address, this->dcu_short_addr, 4);
    client.print_and_log("\nSource Address: ");
    for (int i = 0; i < 4; i++)
    {
        client.print_and_log("%02X ", ((unsigned char *)&ptr->source_address)[i]);
    }
    c->flags = packet_type;

    // *** DO NOT overwrite target_route->hop_count here ***
    // Use the hop count stored in the route object (do not mutate it).
    client.print_and_log("Target hop count: %d\n", (int)target_route->hop_count);

    int actual_hop_count = (int)target_route->hop_count;
    if (actual_hop_count < 0)
        actual_hop_count = 0;
    if (actual_hop_count > 32)
    {
        client.print_and_log("(%s) -> Invalid hop_count: %d\n", client.gateway_id, actual_hop_count);
        return e_failure;
    }

    // Router Info
    ptr->num_routers = (unsigned char)actual_hop_count;
    ptr->router_index = 0;

    // DEBUG: Print initial parameters
    client.print_and_log("=== STEP 1: DEBUG FRAME_PMESH_FUOTA_CMD_HEADER_FOR_TARGET_NODE ===\n");
    client.print_and_log("Hop Count: %d\n", actual_hop_count);
    client.print_and_log("Target MAC (Final Destination): ");
    for (int i = 4; i < 8; i++)
        client.print_and_log("%02X ", target_mac[i]);
    client.print_and_log("\n");
    client.print_and_log("Source Address (Gateway): ");
    for (int i = 0; i < 4; i++)
        client.print_and_log("%02X ", ((unsigned char *)&ptr->source_address)[i]);
    client.print_and_log("\n");
    client.print_and_log("Command DataLength: %d\n", cmd_len);

    // Fill route path (addr_array holds hop_count*4 bytes).
    // The structure is: [router0, router1, ..., routerN-1, cmd_data...]
    if (actual_hop_count == 0)
    {
        client.print_and_log("(%s) -> Gateway Only device bcz hop count zero\n", client.gateway_id);
        memcpy(&ptr->addr_array[0], &ptr->source_address[0], 4);
        client.print_and_log("No intermediate hops - using source address\n");
    }
    else
    {
        client.print_and_log("Individual Router Hop Addresses (intermediate destinations):\n");
        // Copy intermediate routers
        for (int i = 0; i < actual_hop_count; ++i)
        {
            memcpy(&ptr->addr_array[i * 4], target_route->paths[i], 4);
            client.print_and_log("  Hop[%d]: %02X %02X %02X %02X\n", i, target_route->paths[i][0], target_route->paths[i][1], target_route->paths[i][2], target_route->paths[i][3]);
        }
    }

    // compute base len: common_header + data_query_header (6 bytes) + hops (no target_mac copied)
    int base_len = sizeof(struct common_header) + 6 + (actual_hop_count * 4);

    if (base_len + cmd_len > CLIENT_TX_BUFFER_SIZE)
    {
        client.print_and_log("(%s) -> Packet size exceeds client_tx_buffer capacity\n", client.gateway_id);
        return e_failure;
    }

    // DEBUG: print hops, next-hop and final-hop
    client.print_and_log("=== STEP 2: ROUTING PATH SUMMARY ===\n");
    client.print_and_log("hop_count: %d\n", actual_hop_count);

    if (actual_hop_count > 0)
    {
        // Copy command data directly after the routers (without target_mac)
        int cmd_offset = actual_hop_count * 4;
        memcpy(&ptr->addr_array[cmd_offset], cmd_data, cmd_len);
        c->pkt_length = base_len + cmd_len;

        // DEBUG: Print length and structure summary
        client.print_and_log("=== STEP 3: PACKET STRUCTURE SUMMARY ===\n");
        client.print_and_log("Base Length (header + hops): %d bytes\n", base_len);
        client.print_and_log("Command Length: %d bytes\n", cmd_len);
        client.print_and_log("Total Packet Length: %d bytes\n", c->pkt_length + 1);
        client.print_and_log("Packet Structure: [Start(1)] + [Len(1)] + [Type(1)] + [PANID(4)] + [SrcAddr(4)] + [RouterIdx(1)] + [NumRouters(1)] + [Hops(%d)] + [Cmd(%d)]\n", actual_hop_count * 4, cmd_len);

        client.print_and_log("Next-hop (wire-destination): %02X:%02X:%02X:%02X\n",
                             ptr->addr_array[0], ptr->addr_array[1], ptr->addr_array[2], ptr->addr_array[3]);
        client.print_and_log("Final-hop (Target Node - last 4 bytes): %02X:%02X:%02X:%02X\n",
                             target_mac[4], target_mac[5], target_mac[6], target_mac[7]);
    }
    else
    {
        memcpy(&ptr->addr_array[4], cmd_data, cmd_len);
        c->pkt_length = base_len + 4 + cmd_len;
        client.print_and_log("=== STEP_3: PACKET STRUCTURE SUMMARY ===\n");
        client.print_and_log("Base Length (header + hops): %d bytes\n", base_len);
        client.print_and_log("Command Length: %d bytes\n", cmd_len);
        client.print_and_log("Total Packet Length: %d bytes\n", c->pkt_length + 1);
        client.print_and_log("Packet Structure: [Start(1)] + [Len(1)] + [Type(1)] + [PANID(4)] + [SrcAddr(4)] + [RouterIdx(1)] + [NumRouters(1)] + [Hops(%d)] + [Cmd(%d)]\n", 1 * 4, cmd_len);

        client.print_and_log("Direct route (no intermediate hops,so source as destination)\n");
        client.print_and_log("DestinationAddress: %02X:%02X:%02X:%02X\n", ptr->addr_array[0], ptr->addr_array[1], ptr->addr_array[2], ptr->addr_array[3]);
    }
    client.print_and_log("===================================================\n");
    // client.print_and_log("(%s) -> OTA Cmd Packet: ", client.gateway_id);
    // for (int i = 0; i < c->pkt_length + 1; i++)
    //     client.print_and_log("%02X ", this->client_tx_buffer[i]);
    // client.print_and_log("\n");

    return e_success_0;
}

// Direct-frame variant: force no intermediate routers and set final 4-byte destination
int Fuota::frame_pmesh_fuota_cmd_header_for_target_node_direct(unsigned char packet_type, unsigned char *cmd_data, int cmd_len, unsigned char *target_mac, router_path_t *target_route)
{
    (void)packet_type;

    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    if (!target_mac)
    {
        client.print_and_log("(%s) = target_mac is NULL\n", client.gateway_id);
        return e_failure;
    }
    if (!cmd_data || cmd_len <= 0)
    {
        client.print_and_log("(%s) = Invalid command data or length\n", client.gateway_id);
        return e_failure;
    }

    // basic header init
    this->client_tx_buffer[0] = HES_START_BYTE;
    unsigned char *pkt_buffer = &this->client_tx_buffer[1];

    struct common_header *c = (struct common_header *)pkt_buffer;
    unsigned char *t = pkt_buffer + sizeof(struct common_header);
    struct data_query_header *ptr = (struct data_query_header *)t;

    // get PANID and source from gateway id
    Utility::extract_ids((const char *)client.gateway_id, this->panid, this->dcu_short_addr);
    memcpy(&c->panid[0], this->panid, 4);
    memcpy(&ptr->source_address, this->dcu_short_addr, 4);
    c->flags = packet_type;

    // Determine hop count: prefer client.hop_count + gateway_route_info when available
    int actual_hop_count = 0;
    ptr->router_index = 0;

    route_entry *db_route = nullptr;
    if (this->gateway_route_info)
    {
        for (auto e : *(this->gateway_route_info))
        {
            if (memcmp(e->target_mac, target_mac, 8) == 0)
            {
                db_route = e;
                break;
            }
        }
    }

    bool target_route_valid = target_route && target_route->hop_count > 0 && target_route->hop_count <= MAX_ROUTE_HOPS;
    bool db_route_valid = db_route && db_route->hop_count > 0 && db_route->hop_count <= MAX_ROUTE_HOPS;

    if (target_route_valid)
    {
        actual_hop_count = (int)target_route->hop_count;
    }
    else if (db_route_valid)
    {
        actual_hop_count = (int)db_route->hop_count;
    }

    // If target is the gateway itself, force direct route
    if (memcmp(&target_mac[4], this->dcu_short_addr, 4) == 0)
    {
        actual_hop_count = 0;
        client.print_and_log("(%s) -> Target is gateway itself, forcing direct route\n", client.gateway_id);
    }

    if (actual_hop_count < 0)
        actual_hop_count = 0;
    if (actual_hop_count > 32)
    {
        client.print_and_log("(%s) -> Invalid hop_count in direct frame: %d\n", client.gateway_id, actual_hop_count);
        return e_failure;
    }

    ptr->num_routers = (unsigned char)actual_hop_count;

    client.print_and_log("=== STEP 1: DEBUG FRAME_PMESH_FUOTA_CMD_HEADER_FOR_TARGET_NODE_DIRECT ===\n");
    client.print_and_log("Hop Count (forced): %d\n", actual_hop_count);
    client.print_and_log("Target MAC (Final Destination): ");
    for (int i = 4; i < 8; i++)
        client.print_and_log("%02X ", target_mac[i]);
    client.print_and_log("\n");
    client.print_and_log("Source Address (Gateway): ");
    for (int i = 0; i < 4; i++)
        client.print_and_log("%02X ", ((unsigned char *)&ptr->source_address)[i]);
    client.print_and_log("\n");
    client.print_and_log("Command Data Length: %d\n", cmd_len);

    // compute base len: common_header + data_query_header (6 bytes) + hops
    int base_len = sizeof(struct common_header) + 6 + (actual_hop_count * 4);

    if (actual_hop_count == 0)
    {
        // No intermediate hops — place final 4-byte destination at addr_array[0..3]
        // Copy the final 4 bytes of the provided `target_mac` (bytes 4..7)
        // into the addr_array as the direct final destination.
        memcpy(&ptr->addr_array[0], &target_mac[4], 4);
        // copy command after the 4-byte destination
        memcpy(&ptr->addr_array[4], cmd_data, cmd_len);
        c->pkt_length = base_len + 4 + cmd_len;
    }
    else
    {
        // Copy intermediate router hops from DB route if available, else from provided route.
        // If the hop bytes are blank, fall back to the target's 4-byte address so the packet
        // contains a usable next-hop instead of zeroes.
        if (db_route)
        {
            for (int i = 0; i < actual_hop_count; ++i)
            {
                const unsigned char *src = &db_route->route_path[i * 4];
                const bool empty = (src[0] == 0x00 && src[1] == 0x00 && src[2] == 0x00 && src[3] == 0x00);
                memcpy(&ptr->addr_array[i * 4], empty ? &target_mac[4] : src, 4);
                client.print_and_log("  Hop[%d]: %02X %02X %02X %02X\n", i,
                                     ptr->addr_array[i * 4 + 0], ptr->addr_array[i * 4 + 1], ptr->addr_array[i * 4 + 2], ptr->addr_array[i * 4 + 3]);
            }
        }
        else
        {
            // fallback to provided route structure
            for (int i = 0; i < actual_hop_count; ++i)
            {
                if (target_route)
                {
                    const unsigned char *src = target_route->paths[i];
                    const bool empty = (src[0] == 0x00 && src[1] == 0x00 && src[2] == 0x00 && src[3] == 0x00);
                    memcpy(&ptr->addr_array[i * 4], empty ? &target_mac[4] : src, 4);
                    client.print_and_log("  Hop[%d]: %02X %02X %02X %02X\n", i,
                                         ptr->addr_array[i * 4 + 0], ptr->addr_array[i * 4 + 1], ptr->addr_array[i * 4 + 2], ptr->addr_array[i * 4 + 3]);
                }
            }
        }

        // Copy command data immediately after hops
        int cmd_offset = actual_hop_count * 4;
        memcpy(&ptr->addr_array[cmd_offset], cmd_data, cmd_len);
        c->pkt_length = base_len + cmd_len;
    }

    client.print_and_log("=== STEP 2: ROUTING PATH SUMMARY ===\n");
    client.print_and_log("hop_count: %d\n", actual_hop_count);
    client.print_and_log("Next-hop (wire-destination) [direct final]: %02X:%02X:%02X:%02X\n",
                         ptr->addr_array[0], ptr->addr_array[1], ptr->addr_array[2], ptr->addr_array[3]);
    client.print_and_log("Final-hop (Target Node - last 4 bytes): %02X:%02X:%02X:%02X\n",
                         target_mac[4], target_mac[5], target_mac[6], target_mac[7]);
    client.print_and_log("===================================================\n");

    return e_success_0;
}

int Fuota::frame_fuota_cmdheader_for_network(unsigned char packet_type, unsigned char *cmd_data, int cmd_len, unsigned char *target_mac, router_path_t *target_route)
{
    (void)target_mac;
    (void)packet_type;
    (void)cmd_data;
    (void)cmd_len;
    client.print_and_log("(%s) -> Fuota: To Frame Network Fuota OTAHeader\n", client.gateway_id);

    if (!target_route)
    {
        client.print_and_log("(%s) -> target_route is NULL\n", client.gateway_id);
        return e_failure;
    }
    if (!cmd_data || cmd_len <= 0)
    {
        client.print_and_log("(%s) -> Invalid command data or length\n", client.gateway_id);

        return e_failure;
    }

    // basic header init
    this->client_tx_buffer[0] = 0x2E;
    unsigned char *pkt_buffer = &this->client_tx_buffer[1];
    struct common_header *c = (struct common_header *)pkt_buffer;
    unsigned char *t = pkt_buffer + sizeof(struct common_header);
    struct data_query_header *ptr = (struct data_query_header *)t;

    // PAN ID & flags
    Utility::extract_ids((const char *)client.gateway_id, this->panid, this->dcu_short_addr);

    // PAN ID & flags — ensure correct copy (panid is 4 bytes)
    memcpy(&c->panid[0], this->panid, 4);
    // Source address — ensure correct copy (source_address is 4 bytes)
    memcpy(&ptr->source_address, this->dcu_short_addr, 4);
    c->flags = packet_type;

    // *** DO NOT overwrite target_route->hop_count here ***
    // If you need to limit hops due to ondemand_request->no_alternate_path,
    // compute a local limited_hop_count variable instead (do not overwrite the route).
    int actual_hop_count = (int)target_route->hop_count;
    if (actual_hop_count < 0)
        actual_hop_count = 0;
    if (actual_hop_count > 32)
    {
        client.print_and_log("(%s) -> Invalid hop_count:%d\n", client.gateway_id, actual_hop_count);
        return e_failure;
    }

    // Router Info
    ptr->num_routers = (unsigned char)actual_hop_count;
    ptr->router_index = 0;

    // Fill route path (addr_array holds hop_count*4 bytes). If hop_count == 0,
    // set the addr_array[0..3] to source address (as earlier code attempted)
    if (actual_hop_count == 0)
    {
        memcpy(&ptr->addr_array[0], &ptr->source_address[0], 4);
    }
    else
    {
        for (int i = 0; i < actual_hop_count; ++i)
        {
            memcpy(&ptr->addr_array[i * 4], target_route->paths[i], 4);
        }
    }

    // compute base len: common_header + data_query_header (6 bytes) + hops
    // NOTE: keep consistent with your earlier base_len formula
    int base_len = sizeof(struct common_header) + 6 + (actual_hop_count * 4);

    if (base_len + cmd_len > CLIENT_TX_BUFFER_SIZE)
    {
        client.print_and_log("(%s) -> Packet size exceeds client_tx_buffer capacity\n", client.gateway_id);
        return e_failure;
    }

    // append the command payload after the route bytes
    memcpy(&ptr->addr_array[actual_hop_count * 4], cmd_data, cmd_len);
    c->pkt_length = base_len + cmd_len;

    // debug: print hops, next-hop and final-hop
    client.print_and_log("(%s) -> Debug hop_count:%d\n", client.gateway_id, actual_hop_count);

    if (actual_hop_count > 0)
    {
        client.print_and_log("(%s) -> Next-hop (wire-destination) = %02X:%02X:%02X:%02X\n",
                             client.gateway_id, ptr->addr_array[0], ptr->addr_array[1], ptr->addr_array[2], ptr->addr_array[3]);
        client.print_and_log("(%s) -> Final-hop = %02X:%02X:%02X:%02X\n",
                             client.gateway_id,
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 0],
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 1],
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 2],
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 3]);
    }
    else
    {
        client.print_and_log("(%s) -> No hops, addr_array[0..3] = %02X:%02X:%02X:%02X\n", client.gateway_id, ptr->addr_array[0], ptr->addr_array[1], ptr->addr_array[2], ptr->addr_array[3]);
    }

    // print final packet
    client.print_and_log("(%s) -> Base length: %d, Command length: %d\n", client.gateway_id, base_len, cmd_len);
    // client.print_and_log("Network OTACmd Packet: ");
    // for (int i = 0; i < c->pkt_length + 1; i++)
    //     client.print_and_log("%02X ", this->client_tx_buffer[i]);
    // client.print_and_log("\n");

    return e_success_0;
}

void Fuota::start_fuota_response_timer(int timeout_sec)
{
    client.print_and_log("(%s) -> Starting FUOTA response timer (timeout=%d)\n", client.gateway_id, timeout_sec);
    // Always mark the client state immediately when a FUOTA timer begins.  Even if
    // consistent in case some other code erroneously changes it.
    client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;

    int ret = client.set_recv_timeout_for_client(timeout_sec); // epoll / timerfd / poll
    if (ret != SUCCESS)
    {
        client.print_and_log("(%s) -> WARNING: set_recv_timeout_for_client failed, kept timeoutState=FUOTA_RESPONSE\n", client.gateway_id);
    }
}

bool Fuota::extract_payload_from_tx(uint8_t *tx, uint16_t tx_len, uint8_t **payload, uint16_t *payload_len)
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    if (!tx || tx_len < 15)
        return false;

    uint8_t hop_count = tx[12];
    size_t payload_offset;

    // If there are zero routers, the addr_array contains a 4-byte destination
    // at offsets [13..16] and the command payload starts at offset 17.
    if (hop_count == 0)
        payload_offset = 13 + 4;
    else
        payload_offset = 13 + (hop_count * 4);

    if (payload_offset >= tx_len)
        return false;

    *payload = &tx[payload_offset];
    *payload_len = tx_len - payload_offset;

    return true;
}

// step 1: Create a single helper to build and copy the command into buff
int Fuota::build_and_store_fuota_cmd()
{
    client.print_and_log("(%s) -> build_and_store_fuota_cmd state:%d attempt=%d route=%s,resume flag=%d\n", client.gateway_id, this->ondemand_fuota_state, cntx.retry_count, use_alternate_fuota_route ? "ALTERNATE" : "PRIMARY", this->resume_fuota_flag);

    //====================== 31122025===================
    // Block alternate retry for gateway (hopcount 0x00) and direct neighbor (hopcount 0x01)
    if (this->ondemand_fuota_state == FUOTA_STATE::NETWORK_SILENCE)
    {
        client.print_and_log("(%s) -> FUOTA NETWORK_SILENCE state, checking hop count for route decision\n", client.gateway_id);

        if (((router_path_t *)this->current_fuota_route)->hop_count == 0x00 || ((router_path_t *)this->current_fuota_route)->hop_count == 0x01)
        {
            use_alternate_fuota_route = false;
        }

        if (this->use_alternate_fuota_route == true)
        {
            switch (this->network_silence_state)
            {
            case PATH_SILENCE_STATE::AT_FUOTA_ENABLE:
            {
                this->frame_fuota_cmdheader_for_network(MESH_COMMISSION_PACKET, fuota_enable, sizeof(fuota_enable), this->current_fuota_target_mac, (router_path_t *)this->current_fuota_route);
            }
            break;

            default:
                break;
            }
        }

        // client.print_and_log("(%s) -> this->current_fuota_target_mac =%s\n", client.gateway_id, this->current_fuota_target_mac);

        this->frame_fuota_cmdheader_for_network(MESH_COMMISSION_PACKET, fuota_enable, sizeof(fuota_enable), this->current_fuota_target_mac, (router_path_t *)this->current_fuota_route);
    }
    else if (this->ondemand_fuota_state == FUOTA_STATE::ENTIRE_NETWORK_SILENCE)
    {
        client.print_and_log("(%s) -> FUOTA ENTIRE_NETWORK_SILENCE state, checking hop count for route decision\n", client.gateway_id);

        if (((router_path_t *)this->current_fuota_route)->hop_count == 0x00 || ((router_path_t *)this->current_fuota_route)->hop_count == 0x01)
        {
            use_alternate_fuota_route = false;
        }

        if (this->use_alternate_fuota_route == true)
        {
            switch (this->network_silence_state)
            {
            case PATH_SILENCE_STATE::AT_FUOTA_ENABLE:
            {
                this->frame_fuota_cmdheader_for_network(MESH_COMMISSION_PACKET, fuota_enable, sizeof(fuota_enable), this->current_fuota_target_mac, (router_path_t *)this->current_fuota_route);
            }
            break;

            default:
                break;
            }
        }

        // client.print_and_log("(%s) -> this->current_fuota_target_mac =%s\n", client.gateway_id, this->current_fuota_target_mac);

        this->frame_fuota_cmdheader_for_network(MESH_COMMISSION_PACKET, fuota_enable, sizeof(fuota_enable), this->current_fuota_target_mac, (router_path_t *)this->current_fuota_route);
    }
    else if (this->ondemand_fuota_state == FUOTA_STATE::NETWORK_UNSILENCE)
    {
        client.print_and_log("(%s) -> FUOTA NETWORK_UNSILENCE state, checking hop count for route decision\n", client.gateway_id);

        if (((router_path_t *)this->current_fuota_route)->hop_count == 0x00 || ((router_path_t *)this->current_fuota_route)->hop_count == 0x01)
        {
            use_alternate_fuotaroute_disable = false;
        }

        if (use_alternate_fuotaroute_disable == true)
        {

            switch (this->network_silence_state)
            {
            case PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE:
            {
                this->frame_fuota_cmdheader_for_network(MESH_COMMISSION_PACKET, fuota_disable_cmd, sizeof(fuota_disable_cmd), this->current_fuota_target_mac, (router_path_t *)this->current_fuota_route);
            }
            break;

            default:
                break;
            }
        }

        this->frame_fuota_cmdheader_for_network(MESH_COMMISSION_PACKET, fuota_disable_cmd, sizeof(fuota_disable_cmd), this->current_fuota_target_mac, (router_path_t *)this->current_fuota_route);
    }
    //===================================================

    // client.print_and_log("(%s) -> FUOTA Command Packet: ", client.gateway_id);
    // for (int i = 0; i < this->client_tx_buffer[1] + 1; i++)
    // {
    //     client.print_and_log("%02X ", this->client_tx_buffer[i]);
    // }
    // client.print_and_log("\n");
    this->read_destination_from_tx_buffer(this->client_tx_buffer);

    client.print_Tx_Rx("TX [%s] -> Command Payload: ", client.gateway_id);
    for (int i = 0; i < this->client_tx_buffer[1] + 1; i++)
    {
        client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
    }
    client.print_Tx_Rx("\n");

    ssize_t sent = client.write_to_client(this->client_tx_buffer, this->client_tx_buffer[1] + 1);

    if (sent < 0)
    {
        client.print_and_log("(%s) -> Error sending FUOTA command: %s\n", client.gateway_id, strerror(errno));
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*success*/, this->current_active_request_id.load());
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        client.gatewayStatus = Status::DISCONNECTED; // mark gateway as disconnected to trigger cleanup

        return e_failure;
    }

    this->waiting_for_response = true;
    // Record authoritative hop count at the instant of send so timeout logic
    // doesn't rely on potentially-mutated buffers later.
    this->last_sent_hop_count = this->get_effective_route_hop_count();

    // mark the client state so poll_timeout_handler will check FUOTA branch
    client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
    client.print_and_log("(%s) -> [DEBUG] timeoutState set to %d after send\n", client.gateway_id, client.stateInfo.timeoutState);
    this->start_fuota_response_timer(FUOTA_TIMEOUT_SEC);
    return e_success_1;
}

// step 2: command building for gateway node silence
int Fuota::prepare_gateway_silence_cmd()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    if (this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
    {
        switch (this->fuota_gateway_silence_state)
        {
        case PATH_SILENCE_STATE::AT_FUOTA_ENABLE:
        {
            // For gateway silence we must send a direct packet to the gateway itself,
            // even when the restored resume route has hop_count=1.
            path_details saved_router_path = this->router_path;
            this->router_path.hop_count = 0;
            memset(this->router_path.paths, 0, sizeof(this->router_path.paths));

            int retValue = this->frame_pmesh_ota_cmd_header(MESH_COMMISSION_PACKET_TYPE, fuota_enable, sizeof(fuota_enable));

            this->router_path = saved_router_path;

            if (retValue < 0)
            {
                client.print_and_log("(%s) -> [ERROR] Failed to frame PMESH OTA command header for gateway silence\n", client.gateway_id);
                return e_failure;
            }
            if (this->resume_fuota_flag != true)
            {
                this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 1 /*success*/, this->current_active_request_id.load());
            }
            else
            {
                this->ondemand_fuota_update_status(FuotaProgStatus::RESUME_REQUEST, 1 /*success*/, this->current_active_request_id.load());
            }
        }
        break;

        default:
            return e_failure;
        }
        return this->build_and_store_fuota_cmd();
    }
    if (client.hop_count == 0)
    {
        client.print_and_log("(%s) -> Device is multi-hop (hop count %d), proceeding with after gateway silence command.\n", client.gateway_id, client.hop_count);
        // Immediately proceed to next FSM state to avoid hang
        this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;
        this->fuota_gateway_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE; // reset
    }
    else
    {
        client.print_and_log("(%s) -> Device isTarget (hop count %d), proceeding with after gateway silence command.\n", client.gateway_id, client.hop_count);
        // Finished gateway silence → move to next main FUOTA state
        this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_SILENCE;
        this->fuota_gateway_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE; // reset
    }
    return e_success_1;
}

int Fuota::prepare_targetnode_silence_cmd()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    if (client.gatewayStatus != Status::CONNECTED)
        return e_failure;

    if (!thread_run.load(std::memory_order_acquire))
        return e_failure;

    if (this->ondemand_fuota_state != FUOTA_STATE::TARGET_NODE_SILENCE)
        return e_success_1;

    this->target_node_mac_address();

    // -------------------------------------------------
    // CHECK IF TARGET NODE IS THE GATEWAY OR DIRECT ROUTE (21042026)
    // If the requested target is the gateway itself or a direct hop, target silence is redundant.
    // Skip redundant silence command and proceed directly to NETWORK_SILENCE state.
    // -------------------------------------------------
    unsigned char gateway_mac[8] = {0};
    Utility::ascii_hex_to_bin(gateway_mac, client.gateway_id, 16);

    if (client.hop_count == 0 || std::memcmp(ondemand_mac_addr, gateway_mac, 8) == 0)
    {
        client.print_and_log("(%s) -> [TARGET SILENCE] Target node is gateway/direct route, skipping silence command.\n", client.gateway_id);
        this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;
        return this->cansend_fuota_next_command();
    }

    // -------------------------------------------------
    // ENSURE ROUTE IS READY FOR REMOTE TARGET NODE
    // -------------------------------------------------
    if (!ensure_target_route_ready())
    {
        client.print_and_log("(%s) -> ERROR: Route not available\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::SILENCE_TARGET_NODE, 0 /*success*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        return e_failure;
    }

    // -------------------------------------------------
    // Build silence frame
    // -------------------------------------------------
    std::vector<uint8_t> payload = {0x03, 0x9B, 0x01};

    this->build_targetnode_mesh_tx_frame(MESH_COMMISSION_PACKET_TYPE, payload);

    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_silence_the_entire_network_for_fuota()
{
    client.print_and_log("(%s) -> Silencing the entire path for FUOTA\n", client.gateway_id);

    switch (this->ondemand_fuota_state)
    {
    case FUOTA_STATE::NETWORK_SILENCE:
    {
        client.print_and_log("(%s) -> Network Silence State - Preparing FUOTA command\n", client.gateway_id);

        Fuota *pan_list_ptr = this;
        int rc = client.get_the_gateway_undernodes_details_for_fuota((char *)client_query_buffer, (unsigned char *)client.gateway_id, pan_list_ptr);

        if (rc != e_success_0)
        {
            client.print_and_log("(%s) -> Failed to retrieve under-nodes for FUOTA, rc=%d. Aborting network silence step.\n", client.gateway_id, rc);
            return e_failure;
        }

        this->gateway_route_info = new std::vector<route_entry *>();

        if (!pan_list_ptr->gate_node || !pan_list_ptr->gate_node->meter_list)
        {
            client.print_and_log("(%s) -> No meter list found for gateway (gate_node or meter_list is NULL).\n", client.gateway_id);
            return e_success_0; // nothing to silence
        }

        for (auto &meter : *(pan_list_ptr->gate_node->meter_list))
        {
            route_entry *entry = new route_entry();
            memset(entry, 0, sizeof(route_entry));
            client.print_and_log("(%s) -> Network silence of current hop count:%d\n", client.gateway_id, meter->hop_count);
            entry->hop_count = meter->hop_count;

            memcpy(entry->target_mac, meter->meter_mac_address, 8);
            memcpy(entry->route_path, meter->route_path, meter->hop_count * 4);

            this->gateway_route_info->push_back(entry);
        }
        this->client_tx_buffer[2] = MESH_COMMISSION_PACKET_TYPE;
        client.print_and_log("(%s) -> Passing of On-demand mac as \n", client.gateway_id);
        this->ondemand_mac_addr[0] = {0};
        memset(this->ondemand_mac_addr, 0, 8);
        this->target_node_mac_address(); // 20022026 we can neglect the target node silence
        return process_rffuota_enable_sequence_refactored(this->ondemand_mac_addr);
    }

    default:
        return e_failure;
    }
}

int Fuota::prepare_entire_networksilence()
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    switch (this->ondemand_fuota_state)
    {
    case FUOTA_STATE::ENTIRE_NETWORK_SILENCE:
    {
        client.print_and_log("Entire Network Silence State - Preparing FUOTA command\n");

        // If we are resuming an interrupted FW_IMAGE_TRANSFER, ensure we
        // first perform gateway silence (hopcount=0) before proceeding to
        // silence the rest of the network. This preserves the expected
        // resume sequence: gateway silence -> entire network silence -> image transfer.
        if (this->resume_fuota_flag && this->ondemand_fuota_state != FUOTA_STATE::ENTIRE_NETWORK_SILENCE)
        {
            client.print_and_log("(%s) -> [RESUME] Detected resume flag: issuing gateway silence first\n", client.gateway_id);
            this->fuota_gateway_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE;
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
            return this->prepare_gateway_silence_cmd();
        }

        Fuota *pan_list_ptr = this;
        int rc = client.get_the_gateway_undernodes_details_for_fuota((char *)client_query_buffer, (unsigned char *)client.gateway_id, pan_list_ptr);

        if (rc != e_success_0)
        {
            client.print_and_log("(%s) -> Failed to retrieve under-nodes for FUOTA, rc=%d. Aborting network silence step.\n", client.gateway_id, rc);
            return e_failure;
        }

        this->gateway_route_info = new std::vector<route_entry *>();

        if (!pan_list_ptr->gate_node || !pan_list_ptr->gate_node->meter_list)
        {
            client.print_and_log("(%s) -> No meter list found for gateway (gate_node or meter_list is NULL).\n", client.gateway_id);
            return e_success_0; // nothing to silence
        }

        for (auto &meter : *(pan_list_ptr->gate_node->meter_list))
        {
            route_entry *entry = new route_entry();
            memset(entry, 0, sizeof(route_entry));
            client.print_and_log("(%s) -> Network silence of current hop count:%d\n", client.gateway_id, meter->hop_count);
            entry->hop_count = meter->hop_count;

            memcpy(entry->target_mac, meter->meter_mac_address, 8);
            memcpy(entry->route_path, meter->route_path, meter->hop_count * 4);

            this->gateway_route_info->push_back(entry);
        }
        this->client_tx_buffer[2] = MESH_COMMISSION_PACKET_TYPE;
        client.print_and_log("(%s) -> Passing of On-demand mac as \n", client.gateway_id);
        // this->ondemand_mac_addr[0] = {0};
        // memset(this->ondemand_mac_addr, 0, 8);
        this->target_node_mac_address(); // 20022026 we can neglect the target node silence
        return process_rffuota_entire_network_silencesequence(this->ondemand_mac_addr);
    }

    default:
        return e_failure;
    }
}

void Fuota::target_node_mac_address()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    memset(ondemand_mac_addr, 0, 8);
    Utility::ascii_hex_to_bin(ondemand_mac_addr, "3CC1F601", 8);

    // Validate contents: not all zero (invalid MAC)
    bool valid_target = false;
    for (int i = 0; i < 4; ++i)
    {
        if (requested_target_device[i] != 0)
        {
            valid_target = true;
            break;
        }
    }
#if 0
    /*---------------- Added on 28072026 ----------------*/
    // Attempt to recover requested target from active request context, firmware_file, or queued command
    if (!valid_target)
    {
        std::string mac_str;
        FuotaRequestContext *ctx = this->get_current_request_context();
        if (ctx && !ctx->firmware_file.empty())
        {
            size_t us = ctx->firmware_file.find_last_of('_');
            size_t dot = ctx->firmware_file.find_last_of('.');
            if (us != std::string::npos && dot != std::string::npos && dot > us)
                mac_str = ctx->firmware_file.substr(us + 1, dot - us - 1);
        }

        if (mac_str.empty() && !this->firmware_file.empty())
        {
            size_t us = this->firmware_file.find_last_of('_');
            size_t dot = this->firmware_file.find_last_of('.');
            if (us != std::string::npos && dot != std::string::npos && dot > us)
                mac_str = this->firmware_file.substr(us + 1, dot - us - 1);
        }

        if (mac_str.empty() && !this->cmd_bytes.empty())
        {
            std::string cmd(this->cmd_bytes.begin(), this->cmd_bytes.end());
            auto parts = client.split(cmd, ':');
            if (parts.size() >= 7)
            {
                std::string candidate = parts[6];
                size_t us = candidate.find_last_of('_');
                size_t dot = candidate.find_last_of('.');
                if (us != std::string::npos && dot != std::string::npos && dot > us)
                    mac_str = candidate.substr(us + 1, dot - us - 1);
            }
        }

        if (!mac_str.empty() && mac_str.length() == 8)
        {
            memset(requested_target_device, 0, 4);
            Utility::ascii_hex_to_bin(requested_target_device, mac_str.c_str(), mac_str.length());
            valid_target = true;
            client.print_and_log("(%s) -> Recovered RequestedTarget MAC = %02X:%02X:%02X:%02X from context\n", client.gateway_id, requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
        }
    }
#endif

    if (!valid_target)
    {
        client.print_and_log("(%s) -> ERROR: requested_target_device invalid (all zero)!\n", client.gateway_id);
        client.print_Tx_Rx("(%s) -> Requested Target Device: ", client.gateway_id);

        this->ondemand_fuota_update_status(FuotaProgStatus::SILENCE_TARGET_NODE, 0 /*success*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->requeue_current_fuota_request_for_retry();
        this->handle_fuota_completion();
        return;
    }
    memcpy(&ondemand_mac_addr[4], requested_target_device, 4);

    client.print_and_log("(%s) -> Ondemand MAC = %02X%02X%02X%02X%02X%02X%02X%02X\n",
                         client.gateway_id,
                         ondemand_mac_addr[0], ondemand_mac_addr[1],
                         ondemand_mac_addr[2], ondemand_mac_addr[3],
                         ondemand_mac_addr[4], ondemand_mac_addr[5],
                         ondemand_mac_addr[6], ondemand_mac_addr[7]);
    client.print_Tx_Rx("(%s) -> Requested Target Device: ", client.gateway_id);
    for (int i = 0; i < 8; i++)
    {
        client.print_Tx_Rx("%02X ", ondemand_mac_addr[i]);
    }
    client.print_Tx_Rx("\n");
}

int Fuota::prepare_parent_read_target_node_cmd()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    auto abort_if_terminal = [this]() -> bool
    {
        if (this->ondemand_fuota_state == FUOTA_STATE::IDLE ||
            this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
        {
            bool pending_work = !this->cmd_bytes.empty() || !client.RF_ONDEMANDQUEUE.empty() || !client.RF_RESUMEQUEUE.empty();
            if (!pending_work)
            {
                client.print_and_log("(%s) -> [PARENT READ] Skipping parent verification because FUOTA FSM is idle/terminal (state=%d)\n",
                                     client.gateway_id, (int)this->ondemand_fuota_state);
                this->waiting_for_response = false;
                client.stateInfo.currentState = ClientCurrentState::IDLE;
                client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                return true;
            }
        }
        return false;
    };

    if (client.gatewayStatus != Status::CONNECTED)
        return e_failure;

    if (!thread_run.load(std::memory_order_acquire))
        return e_failure;

    if (abort_if_terminal())
    {
        return -2;
    }

    this->target_node_mac_address();

    // -------------------------------------------------
    // Check if target is gateway/direct route (direct hop to gateway)
    // -------------------------------------------------
    unsigned char gateway_mac[8] = {0};
    Utility::ascii_hex_to_bin(gateway_mac, client.gateway_id, 16);

    if (client.hop_count == 0 || std::memcmp(ondemand_mac_addr, gateway_mac, 8) == 0)
    {
        client.print_and_log("(%s) -> [PARENT VERIFY] Target is gateway/direct route, skipping parent verification.\n", client.gateway_id);
        client.hop_count = 0; // force hop count to zero for direct route
        this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
        return this->cansend_fuota_next_command();
    }

    // -------------------------------------------------
    // Ensure route is ready for remote target node
    // -------------------------------------------------
    if (!ensure_target_route_ready())
    {
        client.print_and_log("(%s) -> ERROR: Route not available\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_READ_FAILED, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->requeue_current_fuota_request_for_retry();
        this->handle_fuota_completion();
        return e_failure;
    }

    uint8_t hop_count = 0;
    {
        std::lock_guard<std::mutex> lock(this->target_route_mutex);
        hop_count = this->current_target_route.route.hop_count;
    }

    if (hop_count == 0)
    {
        client.print_and_log("(%s) -> [PARENT READ] Skipping parent verification for direct route (hop_count=0)\n", client.gateway_id);
        this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
        return this->cansend_fuota_next_command();
    }

    // Reset any stale parent command hop count before issuing a new parent read.
    this->last_sent_hop_count = 0; // 05082026

    int parent_result = FAILURE;
    const int PRIMARY_TRIES = 3;
    for (int attempt = 1; attempt <= PRIMARY_TRIES; ++attempt)
    {
        client.print_and_log("======================= PARENT READ FOR TARGET NODE ======================\n");
        client.print_and_log("(%s) -> Attempting parent read for target node (attempt %d/%d primary)\n", client.gateway_id, attempt, PRIMARY_TRIES);
        int tmp_len = (int)this->client_tx_len;
        parent_result = parent_read_for_targetnode_at_rf_fuota_state(this->client_tx_buffer, tmp_len);
        this->client_tx_len = (size_t)tmp_len;
        // Validate response for error/status types (delayed/invalid/timeout/polltimeout/cmd inprogress/pkt type mismatch)
        if (parent_result == SUCCESS || parent_result == e_success_1)
        {
            if (parent_result == e_success_1)
            {
                client.print_and_log("(%s) -> Parent read response already handled by RF FUOTA state machine\n", client.gateway_id);
                return e_success_1; // State machine handled it, don't process again
            }
            client.print_and_log("(%s) -> Parent read/verify succeeded on primary route\n", client.gateway_id);
            // If hopcount matches, go for target node silence
            this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
            return this->cansend_fuota_next_command();
        }
        if (parent_result == -2)
        {
            client.print_and_log("(%s) -> Parent read aborted because FUOTA FSM is idle/terminal before retry exhaustion\n", client.gateway_id);
            return -2;
        }
        this->wait_after_flash(12, this->thread_run);
    }
    // If primary attempts failed, try alternate path(s) if present
    if (parent_result != SUCCESS && parent_result != e_success_1 && this->alternatepaths)
    {
        client.print_and_log("(%s) -> Primary parent read failed, trying alternate path(s)\n", client.gateway_id);
        TargetRouteContext saved_route;
        {
            std::lock_guard<std::mutex> lock(this->target_route_mutex);
            saved_route = this->current_target_route;
            alternate_path_info *alt = this->alternatepaths.get();
            if (alt)
            {
                TargetRouteContext altctx{};
                altctx.route.route_index = 0;
                altctx.route.hop_count = alt->hop_count;
                memcpy(altctx.pan_id, this->current_target_route.pan_id, 4);
                memcpy(altctx.src_addr, this->current_target_route.src_addr, 4);
                for (int i = 0; i < alt->hop_count && i < MAX_ROUTE_HOPS; ++i)
                {
                    memcpy(altctx.route.paths[i], &alt->route_path[i * 4], 4);
                }
                this->current_target_route = altctx;
            }
        }
        const int ALT_TRIES = 3;
        for (int attempt = 1; attempt <= ALT_TRIES; ++attempt)
        {
            client.print_and_log("======================= PARENT READ FOR TARGET NODE via ALTERNATE PATH ======================\n");
            client.print_and_log("(%s) -> Parent read attempt %d/%d (alternate)\n", client.gateway_id, attempt, ALT_TRIES);
            int tmp_len = (int)this->client_tx_len;
            parent_result = parent_read_for_targetnode_at_rf_fuota_state(this->client_tx_buffer, tmp_len);
            this->client_tx_len = (size_t)tmp_len;
            // Validate response for error/status types (delayed/invalid/timeout/polltimeout/cmd inprogress/pkt type mismatch)
            if (parent_result == SUCCESS || parent_result == e_success_1)
            {
                if (parent_result == e_success_1)
                {
                    client.print_and_log("(%s) -> Parent read response already handled by RF FUOTA state machine (alternate)\n", client.gateway_id);
                    return e_success_1; // State machine handled it
                }
                client.print_and_log("(%s) -> Parent read/verify succeeded on alternate route\n", client.gateway_id);
                this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                return this->cansend_fuota_next_command();
            }
            else if (parent_result == -2)
            {
                client.print_and_log("(%s) -> Parent read failed on route (attempt %d/%d)\n", client.gateway_id, attempt, ALT_TRIES);
                return -2;
            }
            this->wait_after_flash(12, this->thread_run);
        }
        {
            std::lock_guard<std::mutex> lock(this->target_route_mutex);
            this->current_target_route = saved_route;
        }
    }
    // If parent read failed after all retries, go for parent write only when the FSM is still active.
    if (abort_if_terminal())
    {
        client.print_and_log("(%s) -> [PARENT READ] Aborting parent-write fallback because FUOTA FSM is idle/terminal\n", client.gateway_id);
        return -2;
    }

    client.print_and_log("(%s) -> Parent read failed after all retries, attempting parent write.\n", client.gateway_id);
    return this->prepare_parent_set_target_node_cmd();
}

int Fuota::prepare_parent_set_target_node_cmd()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    auto abort_if_terminal = [this]() -> bool
    {
        if (this->ondemand_fuota_state == FUOTA_STATE::IDLE ||
            this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
        {
            bool pending_work = !this->cmd_bytes.empty() || !client.RF_ONDEMANDQUEUE.empty() || !client.RF_RESUMEQUEUE.empty();
            if (!pending_work)
            {
                client.print_and_log("(%s) -> [PARENT WRITE] Skipping parent verification because FUOTA FSM is idle/terminal (state=%d)\n",
                                     client.gateway_id, (int)this->ondemand_fuota_state);
                this->waiting_for_response = false;
                client.stateInfo.currentState = ClientCurrentState::IDLE;
                client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                return true;
            }
        }
        return false;
    };

    if (client.gatewayStatus != Status::CONNECTED)
        return e_failure;

    if (!thread_run.load(std::memory_order_acquire))
        return e_failure;

    if (abort_if_terminal())
    {
        return -2;
    }

    this->target_node_mac_address();

    // -------------------------------------------------
    // Check if target is gateway/direct route (direct hop to gateway)
    // -------------------------------------------------
    unsigned char gateway_mac[8] = {0};
    Utility::ascii_hex_to_bin(gateway_mac, client.gateway_id, 16);

    if (client.hop_count == 0 || std::memcmp(ondemand_mac_addr, gateway_mac, 8) == 0)
    {
        client.print_and_log("(%s) -> [PARENT VERIFY] Target is gateway/direct route, skipping parent verification.\n", client.gateway_id);
        this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
        return this->cansend_fuota_next_command();
    }

    // -------------------------------------------------
    // Ensure route is ready for remote target node
    // -------------------------------------------------
    if (!ensure_target_route_ready())
    {
        client.print_and_log("(%s) -> ERROR: Route not available\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_SET_FAILED, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->requeue_current_fuota_request_for_retry();
        this->handle_fuota_completion();
        return e_failure;
    }

    uint8_t hop_count = 0;
    {
        std::lock_guard<std::mutex> lock(this->target_route_mutex);
        hop_count = this->current_target_route.route.hop_count;
    }

    if (hop_count == 0)
    {
        client.print_and_log("(%s) -> [PARENT READ] Skipping parent verification for direct route (hop_count=0)\n", client.gateway_id);
        this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
        return this->cansend_fuota_next_command();
    }

    int parent_result = FAILURE;
    const int PRIMARY_TRIES = 3;
    for (int attempt = 1; attempt <= PRIMARY_TRIES; ++attempt)
    {
        client.print_and_log("======================= PARENT WRITE FOR TARGET NODE ======================\n");
        client.print_and_log("(%s) -> Attempting parent write for target node (attempt %d/%d primary)\n", client.gateway_id, attempt, PRIMARY_TRIES);

        // Send parent write command with single-byte payload (0x00)
        uint8_t parent_write_payload[] = {0x00};
        int tmp_len = (int)this->client_tx_len;
        parent_result = parent_write_for_target_node_for_rf_fuota(this->client_tx_buffer, tmp_len, parent_write_payload, sizeof(parent_write_payload));

        if (parent_result == SUCCESS || parent_result == e_success_1)
        {
            this->client_tx_len = (size_t)tmp_len;
            client.print_and_log("(%s) -> [✅PARENT WRITE SUCCESSFUL]\n", client.gateway_id);
            this->waiting_for_response = false;
            break;
        }
        if (parent_result == -2)
        {
            client.print_and_log("(%s) -> Parent write aborted because FUOTA FSM is idle/terminal before retry exhaustion\n", client.gateway_id);
            return -2;
        }
        this->wait_after_flash(12, this->thread_run);
    }

    // If primary attempts failed, try alternate path(s) if present
    if (parent_result != SUCCESS && parent_result != e_success_1 && this->alternatepaths)
    {
        client.print_and_log("(%s) -> Primary parent write failed, trying alternate path(s)\n", client.gateway_id);

        TargetRouteContext saved_route;
        {
            std::lock_guard<std::mutex> lock(this->target_route_mutex);
            saved_route = this->current_target_route;
            alternate_path_info *alt = this->alternatepaths.get();
            if (alt)
            {
                TargetRouteContext altctx{};
                altctx.route.route_index = 0;
                altctx.route.hop_count = alt->hop_count;
                memcpy(altctx.pan_id, this->current_target_route.pan_id, 4);
                memcpy(altctx.src_addr, this->current_target_route.src_addr, 4);
                for (int i = 0; i < alt->hop_count && i < MAX_ROUTE_HOPS; ++i)
                {
                    memcpy(altctx.route.paths[i], &alt->route_path[i * 4], 4);
                }
                this->current_target_route = altctx;
            }
        }

        const int ALT_TRIES = 3;
        for (int attempt = 1; attempt <= ALT_TRIES; ++attempt)
        {
            client.print_and_log("======================= PARENT WRITE FOR TARGET NODE via ALTERNATE PATH ======================\n");
            client.print_and_log("(%s) -> Parent write attempt %d/%d (alternate)\n", client.gateway_id, attempt, ALT_TRIES);
            uint8_t parent_write_payload[] = {0x00};
            int tmp_len = (int)this->client_tx_len;
            parent_result = parent_write_for_target_node_for_rf_fuota(this->client_tx_buffer, tmp_len, parent_write_payload, sizeof(parent_write_payload));
            if (parent_result == SUCCESS || parent_result == e_success_1)
            {
                client.print_and_log("(%s) -> Parent write succeeded on alternate route\n", client.gateway_id);
                break;
            }
            this->wait_after_flash(12, this->thread_run);
        }

        {
            std::lock_guard<std::mutex> lock(this->target_route_mutex);
            this->current_target_route = saved_route;
        }
    }

    if (parent_result != SUCCESS && parent_result != e_success_1)
    {
        client.print_and_log("(%s) -> CRITICAL: Parent write failed after all retries.\n", client.gateway_id);
        if (abort_if_terminal())
        {
            client.print_and_log("(%s) -> [PARENT WRITE] Aborting after retries because FUOTA FSM is idle/terminal\n", client.gateway_id);
            return -2;
        }
        // Check queue: if empty, go for gateway path unsilence, else handle_fuota_completion
        bool queue_empty = false;
        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            queue_empty = client.RF_ONDEMANDQUEUE.empty();
        }
        if (queue_empty)
        {
            client.print_and_log("(%s) -> Queue empty after parent write failure, going for gateway path unsilence.\n", client.gateway_id);
            this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
            return this->cansend_fuota_next_command();
        }
        else
        {
            client.print_and_log("(%s) -> Queue not empty after parent write failure, invoking handle_fuota_completion.\n", client.gateway_id);
            this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_SET_FAILED, 0 /*failure*/, this->current_active_request_id.load());
            this->waiting_for_response = false;
            this->stop_retry_context();
            this->requeue_current_fuota_request_for_retry();
            this->handle_fuota_completion();
            return e_failure;
        }
    }

    // If e_success_1, state machine already processed and changed state, just return
    if (parent_result == e_success_1)
    {
        client.print_and_log("(%s) -> Parent write response already handled by RF FUOTA state machine, state transitioned\n", client.gateway_id);
        return e_success_1; // Return code to indicate state machine handled it
    }

    // Parent write succeeded (normal SUCCESS) -> proceed to target node sector read
    client.print_and_log("(%s) -> Parent write completed successfully, advancing to target node sector read.\n", client.gateway_id);
    this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
    return this->cansend_fuota_next_command();
}

int Fuota::prepare_get_sector_read_for_target_node()
{
    client.print_and_log("(%s) -> Preparing Get Sector Read Command for Target Node\n", client.gateway_id);

    this->target_node_mac_address();

    router_path_t target_route;
    // Retrieve route into target_route before logging/using its hop_count
    memset(&target_route, 0, sizeof(target_route));
    this->get_target_node_route(ondemand_mac_addr, &target_route);
    client.print_and_log("(%s) -> Retrieving route for target node,hop_count: %d\n", client.gateway_id, target_route.hop_count);

    // Check for invalid route (hop_count == 0 and MAC all zero)
    bool invalid_route = (target_route.hop_count == 0);
    bool all_zero_mac = true;
    for (int i = 0; i < 4; ++i)
    {
        if (ondemand_mac_addr[i + 4] != 0)
        {
            all_zero_mac = false;
            break;
        }
    }
    if (invalid_route && all_zero_mac)
    {
        client.print_and_log("(%s) -> [ERROR] Route/path not available or target MAC invalid (all zero)! Aborting FUOTA step.\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::FUOTA_FAILED, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->requeue_current_fuota_request_for_retry();
        this->handle_fuota_completion();
        return e_failure;
    }

    if (this->ondemand_fuota_state == FUOTA_STATE::SECTOR_READ)
    {
        this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 1 /*in progress*/, this->current_active_request_id.load()); // 21032026
        client.hop_count = target_route.hop_count;                                                                                   // 28012026
        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, sector_read, sizeof(sector_read), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_fwimage_of_sector_count_cmd()
{
    client.print_and_log("(%s) -> Preparing FW Image of Sector Count Command\n", client.gateway_id);
    this->target_node_mac_address();

    router_path_t target_route;
    // Ensure route is populated before logging/using hop_count
    memset(&target_route, 0, sizeof(target_route));
    this->get_target_node_route(ondemand_mac_addr, &target_route);
    client.print_and_log("(%s) -> Retrieving route for target node,hop_count: %d\n", client.gateway_id, target_route.hop_count);

    if (this->ondemand_fuota_state == FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT)
    {
        this->ondemand_fuota_update_status(FuotaProgStatus::SEND_FIRMWAREINFO, 1 /*in progress*/, this->current_active_request_id.load());
        initiate_fw_info[4] = this->total_firmwaresize >> 24;
        initiate_fw_info[5] = this->total_firmwaresize >> 16;
        initiate_fw_info[6] = this->total_firmwaresize >> 8;
        initiate_fw_info[7] = this->total_firmwaresize;
        initiate_fw_info[8] = this->get_max_page_count(this->total_firmwaresize) >> 8;
        initiate_fw_info[9] = this->get_max_page_count(this->total_firmwaresize);
        initiate_fw_info[10] = this->get_max_sub_page_count(session.header_len);
        this->command_length = initiate_fw_info[1] + 1;
        initiate_fw_info[this->command_length - 1] = this->calculate_checksum(initiate_fw_info, initiate_fw_info[1]);
        client.hop_count = target_route.hop_count; // 28012026
        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, initiate_fw_info, sizeof(initiate_fw_info), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_flash_erase_command_to_target_node()
{
    client.print_and_log("(%s) -> Preparing FW Image of Flash Erase Command\n", client.gateway_id);
    this->target_node_mac_address();

    router_path_t target_route;
    this->get_target_node_route(ondemand_mac_addr, &target_route);

    if (this->ondemand_fuota_state == FUOTA_STATE::ERASE_FLASH)
    {
        this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 1 /*in progress*/, this->current_active_request_id.load());

        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, Erase_flash_area, sizeof(Erase_flash_area), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_and_get_the_endof_image_transfer()
{
    client.print_and_log("(%s) -> Preparing of Endof FW Image status Command\n", client.gateway_id);
    this->target_node_mac_address();

    router_path_t target_route;
    this->get_target_node_route(ondemand_mac_addr, &target_route);

    if (this->ondemand_fuota_state == FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER)
    {

        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, Endof_image_transfer, sizeof(Endof_image_transfer), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_and_calculate_and_verify_crc_value()
{
    client.print_and_log("(%s)-> %s\n", client.gateway_id, __FUNCTION__);
    this->target_node_mac_address();

    router_path_t target_route;
    this->get_target_node_route(ondemand_mac_addr, &target_route);

    if (this->ondemand_fuota_state == FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE)
    {
        // this->ondemand_fuota_update_status(FuotaProgStatus::VERIFYIMAGE, 1 /*in progress*/, this->current_active_request_id.load());
        this->calculate_crc_for_target_node();
        Verify_image[4] = (this->CRC >> 8) & 0xFF;
        Verify_image[5] = (this->CRC) & 0xFF;

        unsigned char checksum = Fuota::calculate_checksum(Verify_image, 6);
        Verify_image[6] = checksum;
        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, Verify_image, sizeof(Verify_image), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_and_get_the_firmware_activate_command()
{
    client.print_and_log("(%s)->%s\n", client.gateway_id, __FUNCTION__);
    this->target_node_mac_address();

    router_path_t target_route;
    this->get_target_node_route(ondemand_mac_addr, &target_route);

    if (this->ondemand_fuota_state == FUOTA_STATE::ACTIVATE_NEW_FWIMAGE)
    {

        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, activate_read, sizeof(activate_read), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_and_get_the_firmware_activate_status_command()
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);
    this->target_node_mac_address();

    router_path_t target_route;
    this->get_target_node_route(ondemand_mac_addr, &target_route);

    if (this->ondemand_fuota_state == FUOTA_STATE::SEND_ACTIVATE_CMD)
    {

        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, activate_status_read, sizeof(activate_status_read), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_to_read_the_firmware_version_for_comparision()
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);
    this->target_node_mac_address();

    router_path_t target_route;
    this->get_target_node_route(ondemand_mac_addr, &target_route);

    if (this->ondemand_fuota_state == FUOTA_STATE::READ_AND_COMPARE_FW_VERSION)
    {
        this->frame_pmesh_fuota_cmd_header_for_target_node_direct(MESH_COMMISSION_PACKET_TYPE, rf_internal_fw, sizeof(rf_internal_fw), ondemand_mac_addr, &target_route);
    }
    return this->build_and_store_fuota_cmd();
}

int Fuota::prepare_commands_to_Unsilence_the_network_for_fuota()
{
    client.print_and_log("(%s) -> UnSilencing the entirepath for FUOTA\n", client.gateway_id);
    switch (this->ondemand_fuota_state)
    {
    case FUOTA_STATE::NETWORK_UNSILENCE:
    {
        client.print_and_log("Network UNSilence State - Preparing FUOTA command\n");

        Fuota *pan_list_ptr = this;
        client.get_the_gateway_undernodes_details_for_fuota((char *)client_query_buffer, (unsigned char *)client.gateway_id, pan_list_ptr);

        this->gateway_route_info = new std::vector<route_entry *>();

        for (auto &meter : *(pan_list_ptr->gate_node->meter_list))
        {
            route_entry *entry = new route_entry();
            memset(entry, 0, sizeof(route_entry));

            entry->hop_count = meter->hop_count;
            memcpy(entry->target_mac, meter->meter_mac_address, 8);
            memcpy(entry->route_path, meter->route_path, meter->hop_count * 4);

            this->gateway_route_info->push_back(entry);
        }
        this->client_tx_buffer[2] = MESH_COMMISSION_PACKET_TYPE;
        // 03012025 to now the ondemand mac to exclude to unsilience
        return process_rffuota_disable_sequence(/*this->current_fuota_target_mac*/ this->ondemand_mac_addr);
    }

    default:
        return e_failure;
    }
    // after complete leaf node unsilence done go for targetnode unsilence state
    this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_UNSILENCE;
    this->fuota_targetnode_Unsilence_state = PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE;
    return e_success_1;
}

int Fuota::prepare_to_Unsilence_the_target_node()
{
    client.print_and_log("(%s) -> Preparing Target Node UnSilence Command\n", client.gateway_id);
    auto mac = this->current_fuota_target_mac;
    auto route = (router_path_t *)this->current_fuota_route;
    if (this->ondemand_fuota_state == FUOTA_STATE::TARGET_NODE_UNSILENCE)
    {
        switch (this->fuota_targetnode_Unsilence_state)
        {
        case PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE:
            this->frame_pmesh_fuota_cmd_header_for_target_node(
                MESH_COMMISSION_PACKET_TYPE, fuota_disable_cmd,
                sizeof(fuota_disable_cmd), mac, route);
            break;

        default:
            return e_failure;
        }
        return this->build_and_store_fuota_cmd();
    }

    // Finished gateway unsilence → move to next main FUOTA state
    this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
    this->fuota_targetnode_Unsilence_state = PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE; // reset

    return e_success_1;
}

int Fuota::prepare_to_Unsilence_the_gateway_node()
{
    client.print_and_log("(%s) -> Preparing Gateway UnSilence Command\n", client.gateway_id);
    if (this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_UNSILENCE)
    {
        client.hop_count = 0; // 15072026
        this->router_path.hop_count = 0;
        switch (this->fuota_gateway_Unsilence_state)
        {
        case PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE:
        {
            this->frame_pmesh_ota_cmd_header(MESH_COMMISSION_PACKET_TYPE, fuota_disable_cmd, sizeof(fuota_disable_cmd));
            break;
        }
        default:
            return e_failure;
        }
        return this->build_and_store_fuota_cmd();
    }

    // Finished gateway silence → move to next main FUOTA state
    this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;             // need to decide next state
    this->fuota_gateway_Unsilence_state = PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE; // reset

    return e_success_1;
}

int Fuota::prepare_rollback_to_normal_state()
{
    client.print_and_log("(%s) [FUOTA] prepare_rollback_to_normal_state: setting state to ROLLBACK_TO_NORMAL_COMM_MODE\n", client.gateway_id);

    // ===== MULTI-GROUP FIX (11022026) =====
    // Request is reaching terminal state, clear waiting flag to allow next dequeue
    this->waiting_for_response = false;
    // =======================================

    this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
    return this->ondemand_fuota_state;
}
int Fuota::get_effective_route_hop_count()
{
    if (this->client_tx_len > 12 && this->client_tx_buffer[0] == HES_START_BYTE)
    {
        uint8_t hop_count = this->client_tx_buffer[12];
        if (hop_count > 0 && hop_count <= MAX_ROUTE_HOPS)
        {
            return hop_count;
        }
    }

    router_path_t *route = reinterpret_cast<router_path_t *>(this->current_fuota_route);
    if (route && route->hop_count > 0 && route->hop_count <= MAX_ROUTE_HOPS)
    {
        return route->hop_count;
    }

    if (this->current_target_route.route.hop_count > 0 && this->current_target_route.route.hop_count <= MAX_ROUTE_HOPS)
    {
        return this->current_target_route.route.hop_count;
    }

    return 0;
}

bool Fuota::get_effective_route_info(router_path_t &out_route)
{
    memset(&out_route, 0, sizeof(out_route));

    if (this->client_tx_len > 13 && this->client_tx_buffer[0] == HES_START_BYTE)
    {
        uint8_t hop_count = this->client_tx_buffer[12];
        if (hop_count > 0 && hop_count <= MAX_ROUTE_HOPS)
        {
            const uint8_t *path_bytes = &this->client_tx_buffer[13];
            for (uint8_t i = 0; i < hop_count; ++i)
            {
                memcpy(out_route.paths[i], &path_bytes[i * 4], 4);
            }
            out_route.hop_count = hop_count;
            return true;
        }
    }

    router_path_t *route = reinterpret_cast<router_path_t *>(this->current_fuota_route);
    if (route && route->hop_count > 0 && route->hop_count <= MAX_ROUTE_HOPS)
    {
        memcpy(&out_route, route, sizeof(out_route));
        return true;
    }

    if (this->current_target_route.route.hop_count > 0 && this->current_target_route.route.hop_count <= MAX_ROUTE_HOPS)
    {
        out_route.hop_count = this->current_target_route.route.hop_count;
        for (uint8_t i = 0; i < out_route.hop_count; ++i)
        {
            memcpy(out_route.paths[i], this->current_target_route.route.paths[i], 4);
        }
        return true;
    }
    return false;
}

bool Fuota::select_next_alternate_route_for_retry()
{
    auto make_route_key = [&](const uint8_t *route_bytes, uint8_t hop_count) -> std::vector<uint8_t>
    {
        std::vector<uint8_t> key;
        key.reserve(1 + hop_count * 4);
        key.push_back(hop_count);
        for (uint8_t i = 0; i < hop_count; ++i)
        {
            const uint8_t *hop = &route_bytes[i * 4];
            key.push_back(hop[0]);
            key.push_back(hop[1]);
            key.push_back(hop[2]);
            key.push_back(hop[3]);
        }
        return key;
    };

    auto unpack_route_bytes = [&](const std::vector<uint8_t> &src_bytes, uint8_t hop_count) -> std::vector<uint8_t>
    {
        std::vector<uint8_t> unpacked;
        unpacked.resize(hop_count * 4, 0);
        for (uint8_t hop_idx = 0; hop_idx < hop_count; ++hop_idx)
        {
            size_t src_offset = (hop_idx * 8) + 4;
            if (src_offset + 4 <= src_bytes.size())
            {
                memcpy(unpacked.data() + hop_idx * 4, &src_bytes[src_offset], 4);
            }
        }
        return unpacked;
    };

    auto is_route_used = [&](const std::vector<uint8_t> &key) -> bool
    {
        for (const auto &used_key : this->cntx.alternate_route_keys)
        {
            if (used_key == key)
                return true;
        }
        return false;
    };

    if (this->alternate_hop_count > 1 && this->cntx.alternate_retry < this->cntx.alternate_maxcnt && this->current_alternate_path_index >= 0)
    {
        return true;
    }

    if (this->alternate_hop_count > 1 && this->current_alternate_path_index >= 0)
    {
        std::vector<uint8_t> current_key = make_route_key(this->alternate_path, (uint8_t)this->alternate_hop_count);
        if (!is_route_used(current_key))
        {
            this->cntx.alternate_route_keys.push_back(current_key);
        }
    }

    if (this->alternate_hop_count > 1)
    {
        std::vector<uint8_t> request_key = make_route_key(this->alternate_path, (uint8_t)this->alternate_hop_count);
        if (!is_route_used(request_key))
        {
            this->cntx.alternate_route_keys.push_back(request_key);
            this->cntx.alternate_retry = 0;
            this->current_alternate_path_index = -1;
            client.print_and_log("(%s) -> Selecting request-supplied alternate route for retry budget\n", client.gateway_id);
            return true;
        }
    }

    for (size_t idx = 0; idx < this->alternate_paths.size(); ++idx)
    {
        const auto &alt = this->alternate_paths[idx];
        if (alt.hop_count <= 1 || alt.path_bytes.size() < (size_t)alt.hop_count * 4)
            continue;

        std::vector<uint8_t> candidate_key = make_route_key(alt.path_bytes.data(), (uint8_t)alt.hop_count);
        if (is_route_used(candidate_key))
            continue;

        std::vector<uint8_t> unpacked = unpack_route_bytes(alt.path_bytes, alt.hop_count);
        if (unpacked.size() < (size_t)alt.hop_count * 4)
            continue;

        memset(this->alternate_path, 0, sizeof(this->alternate_path));
        size_t bytes_to_copy = std::min<size_t>(unpacked.size(), sizeof(this->alternate_path));
        memcpy(this->alternate_path, unpacked.data(), bytes_to_copy);
        this->alternate_hop_count = alt.hop_count;
        this->current_alternate_path_index = static_cast<int>(idx);
        this->cntx.alternate_retry = 0;
        this->cntx.alternate_route_keys.push_back(candidate_key);
        client.print_and_log("(%s) -> Switching to alternate path %zu for a new 3-retry budget\n", client.gateway_id, idx);
        return true;
    }

    return false;
}

FuotaTimeoutResult Fuota::decide_timeout_action()
{
    client.print_and_log("(%s) -> Function: %s \n", client.gateway_id, __FUNCTION__);
    // Debug: print alternate/route/use_alternate flags when making timeout decision
    {
        int route_hop = (this->last_sent_hop_count > 0) ? this->last_sent_hop_count : this->get_effective_route_hop_count();

        client.print_and_log("(%s) -> [DEBUG decide_timeout] alternate_hop_count=%d use_alternate_fuota_route=%d authoritative_route_hop=%d cntx.retry_count=%d\n", client.gateway_id, this->alternate_hop_count, this->use_alternate_fuota_route ? 1 : 0, route_hop, this->cntx.retry_count);
    }
    if (!cntx_active)
    {
        client.print_and_log("(%s) -> [FUOTA][FATAL] Retry context inactive — aborting\n", client.gateway_id);
        return FuotaTimeoutResult::TERMINATE;
    }

    const auto &rft = cntx.response_failure_tracking;
    bool poll_or_no_response_exhausted = is_poll_or_no_response_exhausted();
    bool invalid_response_exhausted = (rft.invalid_response_count >= rft.MAX_RETRIES_PER_TYPE);
    bool device_timeout_exhausted = (rft.device_timeout_count >= rft.MAX_RETRIES_PER_TYPE);
    bool in_progress_exhausted = (rft.in_progress_count >= rft.MAX_RETRIES_PER_TYPE);
    bool delayed_response_exhausted = (rft.delayed_response_count >= rft.MAX_RETRIES_PER_TYPE);

    client.print_and_log("(%s) -> [RESPONSE TYPE COUNTS] poll=%d no_response=%d invalid=%d device_timeout=%d in_progress=%d delayed=%d\n", client.gateway_id, rft.poll_timeout_count, rft.no_response_count, rft.invalid_response_count, rft.device_timeout_count, rft.in_progress_count, rft.delayed_response_count);

    // router_path_t *route = (router_path_t *)this->current_fuota_route;
    // bool has_alternate_path = route && route->hop_count > 1 && this->alternate_hop_count > 0;

    // Use last_sent_hop_count when available as authoritative, otherwise parse from buffers
    int effective_route_hop_count = (this->last_sent_hop_count > 0) ? this->last_sent_hop_count : this->get_effective_route_hop_count();

    router_path_t effective_route{};
    const bool has_effective_route = this->get_effective_route_info(effective_route);
    bool has_alternate_path = effective_route_hop_count > 1;

    bool on_primary_path = !this->use_alternate_fuota_route;
    int &active_retry_counter = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
    int active_max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

    if (poll_or_no_response_exhausted)
    {
        client.print_and_log("(%s) -> [RESPONSE FAILURE] No-response exhaustion detected (poll=%d no_response=%d)\n", client.gateway_id, rft.poll_timeout_count, rft.no_response_count);

        if (has_alternate_path && !this->use_alternate_fuota_route)
        {
            client.print_and_log("(%s) -> No-response exhaustion on primary route, attempting alternate route\n", client.gateway_id);
            cntx.alternate_retry = 0;
            return FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE;
        }

        // if (route && route->hop_count == 0 && this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
        if (effective_route_hop_count == 0 && this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
        {
            client.print_and_log("(%s) -> Direct gateway no-response failure exhausted — disconnecting gateway\n", client.gateway_id);
            return FuotaTimeoutResult::DISCONNECT;
        }

        const bool has_pending_queue_work = !client.RF_ONDEMANDQUEUE.empty() || !client.RF_RESUMEQUEUE.empty();
        if (has_pending_queue_work)
        {
            client.print_and_log("(%s) -> No-response failure exhausted while queued work exists — disconnecting and reconnecting gateway so the request follows the 3-attempt disconnect budget before requeueing\n", client.gateway_id);
            return FuotaTimeoutResult::DISCONNECT;
        }

        client.print_and_log("(%s) -> No-response failure exhausted — Reconnecting the Gateway\n", client.gateway_id);
        return FuotaTimeoutResult::DISCONNECT; // or NEXT_FROM_QUEUE depending on desired behavior
    }

    if (invalid_response_exhausted)
    {
        client.print_and_log("(%s) -> [RESPONSE FAILURE] Invalid-response exhaustion detected (%d/%d)\n", client.gateway_id, rft.invalid_response_count, rft.MAX_RETRIES_PER_TYPE);

        if (has_alternate_path && !this->use_alternate_fuota_route)
        {
            client.print_and_log("(%s) -> Invalid-response exhaustion on primary route, attempting alternate route\n", client.gateway_id);
            cntx.alternate_retry = 0;
            return FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE;
        }

        client.print_and_log("(%s) -> Invalid-response failure exhausted — Reconnecting the Gateway\n", client.gateway_id);
        return FuotaTimeoutResult::DISCONNECT; // or NEXT_FROM_QUEUE depending on desired behavior
    }

    if (device_timeout_exhausted)
    {
        client.print_and_log("(%s) -> [RESPONSE FAILURE] Device timeout exhaustion detected (%d/%d)\n", client.gateway_id, rft.device_timeout_count, rft.MAX_RETRIES_PER_TYPE);
        if (has_alternate_path && !this->use_alternate_fuota_route)
        {
            client.print_and_log("(%s) -> Device timeout exhaustion on primary route, attempting alternate route\n", client.gateway_id);
            cntx.alternate_retry = 0;
            return FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE;
        }
        client.print_and_log("(%s) -> Device timeout failure exhausted — Move to next request\n", client.gateway_id);
        return FuotaTimeoutResult::NEXT_FROM_QUEUE; // or NEXT_FROM_QUEUE depending on desired behavior
    }

    if (in_progress_exhausted || delayed_response_exhausted)
    {
        client.print_and_log("(%s) -> [RESPONSE FAILURE] Device/error exhaustion detected (device_timeout=%d in_progress=%d delayed=%d) — Reconnecting the Gateway\n", client.gateway_id, rft.device_timeout_count, rft.in_progress_count, rft.delayed_response_count);
        return FuotaTimeoutResult::DISCONNECT; // or NEXT_FROM_QUEUE depending on desired behavior
    }

    // Increment the active retry counter for the currently selected route.
    // This avoids double-counting when the caller already logged/checked a retry
    // budget before invoking the timeout handler.
    active_retry_counter++;
    if (active_retry_counter < active_max_retries)
    {
        client.print_and_log("(%s) -> [FUOTA] Retry %s route (%d/%d)\n", client.gateway_id, on_primary_path ? "same" : "alternate", active_retry_counter, active_max_retries);
        return FuotaTimeoutResult::RETRY_SAME_ROUTE;
    }

    // After 3 primary retries exhausted:
    // - If NO RESPONSE (timeout) → Disconnect gateway
    // - If INVALID RESPONSE → Try alternate paths (if available)
    //   - If alternate paths fail → handle_fuota_completion() for next request

    client.print_and_log("(%s) -> [FUOTA] Primary retries exhausted (%d/%d)\n", client.gateway_id, cntx.retry_count, cntx.max_retries);

    /* Check if last failure was due to invalid response (vs timeout/no response)
    If cntx stores whether it was a response validation error, use that
    For now, assume that alternate paths should be attempted if available

    Only attempt alternate paths if hop_count > 1 (multi-hop paths have alternates)
    For hop_count == 0 (direct to gateway) or hop_count == 1 (single intermediate),
    there's no meaningful alternate path, so skip to next request*/
    if (effective_route_hop_count > 1 && this->alternate_hop_count > 1)
    {
        if (!this->use_alternate_fuota_route)
        {
            client.print_and_log("(%s) -> Primary route hop_count = %d — trying same-hop alternate route after primary retries\n", client.gateway_id, effective_route_hop_count);
            cntx.alternate_retry = 0;
            return FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE;
        }
        else
        {
            if (cntx.alternate_retry < cntx.alternate_maxcnt)
            {
                this->advance_retry_counter(false);
                client.print_and_log("(%s) -> Alternate path retry ongoing (%d/%d) — continuing\n", client.gateway_id, cntx.alternate_retry, cntx.alternate_maxcnt);
                return FuotaTimeoutResult::RETRY_SAME_ROUTE;
            }

            if (this->select_next_alternate_route_for_retry())
            {
                client.print_and_log("(%s) -> Alternate path budget exhausted; switching to the next alternate path for a fresh 3-retry budget\n", client.gateway_id);
                return FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE;
            }

            client.print_and_log("(%s) -> Alternate path retries exhausted (%d/%d) — marking AP failure and moving to next request\n", client.gateway_id, cntx.alternate_retry, cntx.alternate_maxcnt);
            this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0 /*Failure*/, this->current_active_request_id.load());
            return FuotaTimeoutResult::NEXT_FROM_QUEUE;
        }
    }

    // No alternate paths available, or hop_count <= 1 (single/direct path no meaningful alternates)
    // For invalid responses with no alternate path: process next request
    // For timeout/no response: disconnect only for direct gateway silence failure
    // if ((route && route->hop_count == 0 /*|| this->alternate_hop_count == -1*/) && this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
    if ((effective_route_hop_count == 0 /*|| this->alternate_hop_count == -1*/) && this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
    {
        client.print_and_log("(%s) -> Gateway silence failure after retries exceeded, will disconnect gateway\n", client.gateway_id);
        return FuotaTimeoutResult::DISCONNECT;
    }
    else if (effective_route_hop_count <= 1) //(route && route->hop_count <= 1)
    {
        client.print_and_log("(%s) -> Single/direct path (hop_count = %d) — no alternate route was attempted, moving to next request\n", client.gateway_id, effective_route_hop_count);
        // this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0 /*Failure*/, this->current_active_request_id.load());
        return FuotaTimeoutResult::NEXT_FROM_QUEUE;
    }
    else
    {
        client.print_and_log("(%s) -> No alternate path available — moving to next request\n", client.gateway_id);
        // this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0 /*Failure*/, this->current_active_request_id.load());
        return FuotaTimeoutResult::NEXT_FROM_QUEUE;
    }
}

bool Fuota::prepare_alternate_route_retry(uint8_t *payload, uint16_t payload_len)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (!payload || payload_len == 0)
    {
        client.print_and_log("(%s) -> ERROR: Alternate retry with empty payload\n", client.gateway_id);
        return false;
    }

    this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 1, this->current_active_request_id.load());

    // router_path_t *route = (router_path_t *)this->current_fuota_route;

    router_path_t effective_route{};
    this->get_effective_route_info(effective_route);
    int effective_hop_count = effective_route.hop_count;

    /*---------------for gateway no alternate path--------*/
    // if (route->hop_count == 0)
    if (effective_hop_count == 0)
    {
        client.print_and_log("(%s) -> For self/Gateway node No routers present (%d)\n", client.gateway_id, this->ondemand_fuota_state);
        // Instead of disconnecting, try next request in queue
        this->waiting_for_response = false;
        client.print_and_log("(%s) -> Cleared waiting_for_response before completion handler (gateway/no routers)\n", client.gateway_id);

        if (this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
        {
            // Already in silence state, now disconnect
            this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*further attempts*/, this->current_active_request_id.load());
            this->stop_retry_context();
            client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
            client.gatewayStatus = Status::DISCONNECTED;
            client.print_and_log("(%s) -> [FUOTA] Gateway disconnected after silence state and no response\n", client.gateway_id);
            return false;
        }
        else
        {
            client.print_and_log("(%s) -> Not in gateway silence state, will attempt next request instead of disconnecting\n", client.gateway_id);
            this->waiting_for_response = false;
            client.print_and_log("(%s) -> Cleared waiting_for_response before completion handler (gateway/no routers)\n", client.gateway_id);
            this->stop_retry_context();
            this->handle_fuota_completion(); // Check queue for next request OR cleanup if empty
            return false;
        }
        return false;
    }

    // Do NOT attempt alternate routes for single-hop paths (hop_count == 1).
    // Alternates are only meaningful for multi-hop routes (hop_count > 1).
    // if (route->hop_count == 1)
    if (effective_hop_count == 1)
    {
        client.print_and_log("(%s) -> Primary route hop_count==1 — no alternate route meaningful, skipping alternates\n", client.gateway_id);
        this->waiting_for_response = false;
        client.print_and_log("(%s) -> Cleared waiting_for_response before completion handler (single-hop)\n", client.gateway_id);
        this->stop_retry_context();
        this->requeue_current_fuota_request_for_retry();
        this->handle_fuota_completion();
        return false;
    }

    // unsigned char last_router_mac[4];
    // memcpy(last_router_mac, route->paths[route->hop_count - 1], 4);
    unsigned char last_router_mac[4] = {0};
    if (effective_hop_count > 0)
    {
        memcpy(last_router_mac, effective_route.paths[effective_hop_count - 1], 4);
    }

    client.print_and_log("(%s) -> Last Router MAC = %02X%02X%02X%02X\n", client.gateway_id, last_router_mac[0], last_router_mac[1], last_router_mac[2], last_router_mac[3]);

    this->target_node_mac_address();

    // **STEP 1: Fetch alternate paths from DB if not already populated**
    // This is needed for on-demand FUOTA requests that don't have embedded alternates
    if (this->alternate_hop_count <= 1)
    {
        client.print_and_log("(%s) -> Attempting to fetch alternate paths from DB for on-demand FUOTA\n", client.gateway_id);
        char qbuf_local[1024] = {0};
        char target_mac_hex[17] = {0};
        snprintf(target_mac_hex, sizeof(target_mac_hex), "%02X%02X%02X%02X%02X%02X%02X%02X",
                 this->ondemand_mac_addr[0], this->ondemand_mac_addr[1], this->ondemand_mac_addr[2], this->ondemand_mac_addr[3],
                 this->ondemand_mac_addr[4], this->ondemand_mac_addr[5], this->ondemand_mac_addr[6], this->ondemand_mac_addr[7]);

        int rc = client.getalternate_source_route_network_from_db(qbuf_local, (unsigned char *)client.gateway_id, (unsigned char *)target_mac_hex, this);
        if (rc == SUCCESS || rc == e_success_0 || rc == 0)
        {
            client.print_and_log("(%s) -> DB query succeeded for alternates\n", client.gateway_id);
            if (this->alternatepaths)
            {
                // Find alternate with same hop_count as primary route
                // int primary_hop_count = route->hop_count;
                int primary_hop_count = effective_hop_count;
                alternate_path_info *cur = this->alternatepaths.get();
                while (cur)
                {
                    if (cur->hop_count == primary_hop_count)
                    {
                        client.print_and_log("(%s) -> Found alternate with matching hop_count = %d\n", client.gateway_id, primary_hop_count);
                        // Copy selected alternate into alternate_path buffer
                        memset(this->alternate_path, 0, sizeof(this->alternate_path));
                        int bytes = std::min((int)cur->hop_count * 4, (int)sizeof(this->alternate_path));
                        memcpy(this->alternate_path, cur->route_path, bytes);
                        this->alternate_hop_count = cur->hop_count;
                        client.print_and_log("(%s) -> Populated alternate_path (hop_count = %d) from DB for retry\n", client.gateway_id, this->alternate_hop_count);

                        // Validate: ensure the alternate route's final hop matches the requested target node.
                        // If alternate's last hop does not match the target node, skip alternate retry.
                        if (this->alternate_hop_count > 1)
                        {
                            int last_off = (this->alternate_hop_count - 1) * 4;
                            if (last_off + 4 <= (int)sizeof(this->alternate_path))
                            {
                                uint8_t alt_last_hop[4] = {0};
                                memcpy(alt_last_hop, &this->alternate_path[last_off], 4);
                                uint8_t target_mac[4];
                                memcpy(target_mac, &this->ondemand_mac_addr[4], 4);
                                if (memcmp(alt_last_hop, target_mac, 4) != 0)
                                {
                                    client.print_and_log("(%s) -> [ALT SKIP] Alternate path last hop (%02X%02X%02X%02X) does not match target (%02X%02X%02X%02X). Skipping alternate retry.\n",
                                                         client.gateway_id,
                                                         alt_last_hop[0], alt_last_hop[1], alt_last_hop[2], alt_last_hop[3],
                                                         target_mac[0], target_mac[1], target_mac[2], target_mac[3]);
                                    // No suitable alternate — bail out and move to next request/cleanup
                                    this->alternate_hop_count = 0;
                                    this->waiting_for_response = false;
                                    client.print_and_log("(%s) -> Cleared waiting_for_response before completion handler (alt last hop mismatch)\n", client.gateway_id);
                                    this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0, this->current_active_request_id.load());
                                    this->stop_retry_context();
                                    this->handle_fuota_completion();
                                    return false;
                                }
                            }
                            else
                            {
                                client.print_and_log("(%s) -> [ALT SKIP] Alternate path buffer corrupted (offset = %d) — skipping alternates\n", client.gateway_id, last_off);
                                this->alternate_hop_count = 0;
                                this->waiting_for_response = false;
                                client.print_and_log("(%s) -> Cleared waiting_for_response before completion handler (alt buffer corrupted)\n", client.gateway_id);
                                this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0, this->current_active_request_id.load());
                                this->stop_retry_context();
                                this->handle_fuota_completion();
                                return false;
                            }
                        }
                        break;
                    }
                    cur = cur->next.get();
                }
            }
        }
        else
        {
            client.print_and_log("(%s) -> DB query failed or returned no alternates (rc = %d)\n", client.gateway_id, rc);
        }
    }

    const uint8_t *inner_payload = nullptr;
    int inner_len = 0;

    // Extract inner payload first (before building/overwriting route state)
    if (payload_len > 13 && payload[0] == HES_START_BYTE)
    {
        if (!this->extract_payload_from_tx(payload, payload_len, (uint8_t **)&inner_payload, (uint16_t *)&inner_len))
        {
            client.print_and_log("(%s) -> ERROR: failed to extract inner payload from PMESH frame\n", client.gateway_id);
            return false;
        }
        client.print_and_log("(%s) -> Extracted inner payload (len = %d) for alternate-route retry\n", client.gateway_id, inner_len);
        // debug print bytes
        client.print_and_log("(%s) -> Inner payload bytes:", client.gateway_id);
        for (int i = 0; i < inner_len; ++i)
            client.print_and_log(" %02X", inner_payload[i]);
        client.print_and_log("\n");
    }
    else
    {
        client.print_and_log("(%s) -> Payload is not a PMESH frame, using entire payload for alternate-route retry\n", client.gateway_id);
        inner_payload = payload;
        inner_len = payload_len;
    }

    if (!this->build_alternate_route(ondemand_mac_addr))
    {
        client.print_and_log("(%s) -> Alternate route not found\n", client.gateway_id);
        this->waiting_for_response = false;
        this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0, this->current_active_request_id.load());
        // Instead of disconnecting, try next request in queue

        this->waiting_for_response = false;
        this->stop_retry_context();
        this->requeue_current_fuota_request_for_retry();
        this->handle_fuota_completion(); // Check queue for next request OR cleanup if empty
        return false;
    }

    this->use_alternate_fuota_route = true;

    // If the extracted inner payload begins with the previous route's last-router MAC,
    // it is likely the 4-byte destination that would be duplicated when we prepend
    // a new route. Strip it to avoid duplicate destination bytes on the wire.
    if (inner_len >= 4)
    {
        if (memcmp(inner_payload, last_router_mac, 4) == 0)
        {
            client.print_and_log("(%s) -> Stripping duplicate last-router MAC from inner payload\n", client.gateway_id);
            inner_payload = inner_payload + 4;
            inner_len -= 4;
        }
    }

    // Determine packet type for the inner payload.
    // If the original outer `payload` is a PMESH frame, its packet type is at payload[2].
    uint8_t pkt_type = 0xFF; // Unknown/invalid packet type by default
    if (payload_len > 2 && payload[0] == HES_START_BYTE)
    {
        pkt_type = payload[2];
        client.print_and_log("(%s) -> Original PMESH frame packet type: 0x%02X\n", client.gateway_id, pkt_type);
        if (pkt_type != MESH_COMMISSION_PACKET_TYPE)
        {
            pkt_type = FUOTA_DATA_QUERY; // For on-demand FUOTA, we expect the inner payload to be a FUOTA_DATA_QUERY if it's not a PMESH commission packet. This is a simplification and may need more robust handling based on actual packet structures.
        }
        client.print_and_log("(%s) -> Detected PMESH frame with packet type 0x%02X\n", client.gateway_id, pkt_type);
    }
    else if (inner_len > 2)
    {
        //  Fallback: default to commission packet type when we don't have outer header
        if (pkt_type != MESH_COMMISSION_PACKET_TYPE)
        {
            pkt_type = FUOTA_DATA_QUERY;
        }
        else
        {
            pkt_type = MESH_COMMISSION_PACKET_TYPE;
        }
        client.print_and_log("(%s) -> PMESH header detected packet type to 0x%02X for alternate-route retry\n", client.gateway_id, pkt_type);
    }

    // For FUOTA silence/retry commands, always use the fixed 3-byte command payload.
    // The last byte seen in responses is an error/status byte and must not be re-sent.
    const bool is_silence_retry_payload = inner_len >= 3 && inner_payload[0] == 0x03 && inner_payload[1] == 0x9B && inner_payload[2] == 0x01;
    if (is_silence_retry_payload)
    {
        if (inner_len > 3)
        {
            client.print_and_log("(%s) -> Trimming silence retry payload to the fixed 3-byte form before retry\n", client.gateway_id);
        }
        inner_len = 3;
    }
    else if ((pkt_type == MESH_COMMISSION_PACKET_TYPE || pkt_type == FUOTA_DATA_QUERY || pkt_type == 0x11) && inner_len > 0)
    {
        const uint8_t trailing_byte = inner_payload[inner_len - 1];
        if (trailing_byte >= 0x00 && trailing_byte <= 0x0C)
        {
            client.print_and_log("(%s) -> Stripping trailing error/status byte (0x%02X) from inner payload before retry\n", client.gateway_id, trailing_byte);
            inner_len -= 1;
        }
    }

    client.print_and_log("(%s) -> Final inner payload for alternate-route retry (len = %d):", client.gateway_id, inner_len);
    for (int i = 0; i < inner_len; i++)
    {
        client.print_and_log(" %02X", inner_payload[i]);
    }
    client.print_and_log("\n");
    // Protect against aliasing: inner_payload may point into this->client_tx_buffer.
    // Copy to a temporary buffer before rebuilding the outer frame.
    std::vector<uint8_t> inner_copy(inner_payload, inner_payload + inner_len);
    int length = this->update_client_tx_buffer_with_route(this->client_tx_buffer, inner_copy.data(), inner_len, pkt_type);

    if (length <= 0)
    {
        client.print_and_log("(%s) -> ERROR: update_client_tx_buffer_with_route failed\n", client.gateway_id);
        return false;
    }

    if (length > CLIENT_TX_BUFFER_SIZE)
    {
        client.print_and_log("(%s) -> ERROR: computed length %d exceeds buffer size\n", client.gateway_id, length);
        return false;
    }

    /* ensure length byte in client_tx_buffer is correct (len-1 stored at index 1) */
    this->client_tx_buffer[1] = (unsigned char)(length - 1);

    client.print_and_log("(%s) -> Prepared FUOTA alternate route retry (len = %d, alt_retry = %d)\n", client.gateway_id, length, cntx.alternate_retry);
    client.print_and_log("(%s) -> Alternate retry TX buffer (len = %d):", client.gateway_id, length);
    for (int i = 0; i < length; ++i)
        client.print_and_log(" %02X", this->client_tx_buffer[i]);
    client.print_and_log("\n");

    return true; // Alternate route preparation succeeded
}

void Fuota::prepare_same_route_retry()
{
    client.print_and_log("(%s) -> Function: %s \n", client.gateway_id, __FUNCTION__);
    // Retry counters are managed centrally by decide_timeout_action()

    // this->current_fuota_command = &this->client_tx_buffer[0];
    client.print_and_log("(%s) -> Before send Tx:", client.gateway_id);
    client.print_Tx_Rx("(%s) -> Before send Tx:", client.gateway_id);
    for (int i = 0; i < this->client_tx_buffer[1] + 1; i++)
    {
        client.print_and_log("%02X ", this->client_tx_buffer[i]);
        client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
    }
    client.print_and_log("\n");
    client.print_Tx_Rx("\n");

    this->build_and_store_fuota_cmd();

    client.print_and_log("(%s) -> Retrying FUOTA on same route\n", client.gateway_id);
}

void Fuota::start_retry_context()
{
    cntx = Fuota_retry_contex{}; // value reset
    cntx_active = true;

    // Ensure alternate retry policy matches desired sequence: 3 primary retries after the
    // original send, then up to 3 alternate retries before moving on.
    cntx.retry_count = 0;
    cntx.max_retries = 3;
    cntx.alternate_retry = 0;
    cntx.alternate_maxcnt = 3;
    cntx.alternate_route_retry = 0;
    cntx.alternate_route_keys.clear();

    client.print_and_log("[FUOTA] Retry context initialized (primary max=%d alt=%d)\n", cntx.max_retries, cntx.alternate_maxcnt);
}

void Fuota::stop_retry_context()
{
    client.print_and_log("(%s) -> Function: %s \n", client.gateway_id, __FUNCTION__);
    // Reset all retry counters to initial state (0), not to max_retries
    reset_response_failure_tracking(); // Reset per-response-type counters on success
    cntx.retry_count = 0;
    cntx.alternate_retry = 0;
    cntx.alternate_route_retry = 0;
    cntx_active = false;
}

int Fuota::command_response_timeout_at_fuota()
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);
    cntx_active = true;
    auto action = decide_timeout_action();
    client.print_and_log("(%s) -> Timeout action decided: %d\n", client.gateway_id, static_cast<int>(action));

    switch (action)
    {
    case FuotaTimeoutResult::RETRY_SAME_ROUTE:
    {
        client.print_and_log("(%s) -> [FUOTA] Retry same route (%d/%d)\n", client.gateway_id, cntx.retry_count, cntx.max_retries);

        this->build_and_store_fuota_cmd();
        return client.set_recv_timeout_for_client(12);
    }

    case FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE:
    {
        client.print_and_log("(%s) -> [FUOTA] Retry via alternate route(%d/%d)\n", client.gateway_id, cntx.alternate_retry, cntx.alternate_maxcnt);
        if (this->current_fuota_command == NULL)
        {
            client.print_and_log("(%s) -> null this->current_fuota_command\n", client.gateway_id);
        }
        int length = this->client_tx_buffer[1] + 1;
        bool alt_prepared = this->prepare_alternate_route_retry(this->client_tx_buffer, length);

        if (!alt_prepared)
        {
            // Alternate retry preparation failed (no alternate found, etc.)
            // handle_fuota_completion() has already been called within prepare_alternate_route_retry()
            // Do NOT call build_and_store_fuota_cmd() again — return immediately
            client.print_and_log("(%s) -> [FUOTA] Alternate route preparation failed — completion handler already called\n", client.gateway_id);
            return SUCCESS;
        }

        this->build_and_store_fuota_cmd();
        return client.set_recv_timeout_for_client(12);
    }

    case FuotaTimeoutResult::NEXT_FROM_QUEUE:
    {
        client.print_and_log("(%s) -> [FUOTA] Retries exhausted — next queue entry\n", client.gateway_id);
        client.print_and_log("(%s) -> [CRITICAL] Clearing waiting_for_response (was: %d) before handle_fuota_completion()\n", client.gateway_id, this->waiting_for_response ? 1 : 0);

        // **CRITICAL**: Clear waiting_for_response BEFORE calling handle_fuota_completion()
        // Otherwise, handle_fuota_completion() will skip dequeuing because it thinks
        // the current request is still in-flight (waiting_for_response==true)
        this->waiting_for_response = false;

        client.print_and_log("(%s) -> [CRITICAL] waiting_for_response cleared (now: %d)\n", client.gateway_id, this->waiting_for_response ? 1 : 0);

        int state_status = static_cast<int>(this->ondemand_fuota_state);
        int failure_error_code = 0; // Generic failure error code
        int status_to_update = -1;  // -1 means no update needed

        // Map FUOTA states to appropriate status codes
        switch (this->ondemand_fuota_state)
        {
        case FUOTA_STATE::NETWORK_SILENCE:
            status_to_update = FuotaProgStatus::NETWORK_SILENCE;
            break;
        case FUOTA_STATE::PARENT_READ_TARGET_NODE:
            status_to_update = FuotaProgStatus::PARENT_READ_FAILED;
            break;
        case FUOTA_STATE::PARENT_SET_TARGET_NODE:
            status_to_update = FuotaProgStatus::PARENT_SET_FAILED;
            break;
        case FUOTA_STATE::GATEWAY_PATH_SILENCE:
            status_to_update = FuotaProgStatus::NETWORK_SILENCE;
            break;
        case FUOTA_STATE::TARGET_NODE_SILENCE:
            status_to_update = FuotaProgStatus::SILENCE_TARGET_NODE;
            break;
        case FUOTA_STATE::SECTOR_READ:
            status_to_update = FuotaProgStatus::SECTOR_SIZE;
            break;
        case FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT:
            status_to_update = FuotaProgStatus::INTIMATE_FW_SIZE;
            break;
        case FUOTA_STATE::ERASE_FLASH:
            status_to_update = FuotaProgStatus::ERASEFLASH;
            break;
        case FUOTA_STATE::FW_IMAGE_TRANSFER:
            status_to_update = FuotaProgStatus::IMAGE_TRANSFER;
            break;
        case FUOTA_STATE::LAST_UPDATE_FWIMAGE_OF_SECTORCOUNT:
            status_to_update = FuotaProgStatus::GET_P_SUB_PAGE_COUNT;
            break;
        case FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER:
            status_to_update = FuotaProgStatus::ENDOF_IMAGE_TF;
            break;
        case FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE:
            status_to_update = FuotaProgStatus::VERIFYIMAGE;
            break;
        case FUOTA_STATE::ACTIVATE_NEW_FWIMAGE:
            status_to_update = FuotaProgStatus::ACTIVATE_IMAGE;
            break;
        case FUOTA_STATE::SEND_ACTIVATE_CMD:
        {
            client.print_and_log("(%s) -> [FUOTA] SEND_ACTIVATE_CMD retries exhausted — moving to READ_AND_COMPARE_FW_VERSION to verify activation\n", client.gateway_id);

            status_to_update = FuotaProgStatus::WAITING_OF_ACTIVATE_STS;
            /* If SEND_ACTIVATE_CMD exhausts retries, do NOT treat this as a
               definitive failure. Some devices apply activation but fail to
               acknowledge it (or the ACK is lost). Transitioning to
               READ_AND_COMPARE_FW_VERSION explicitly reads the target's
               firmware version to verify whether activation actually
               occurred. If verification shows activation succeeded the
               request completes normally; otherwise normal failure paths
               continue. This prevents false negatives when activation ACKs
               are missing. (03/08/2026) */
            this->stop_retry_context();
            this->ondemand_fuota_state = FUOTA_STATE::READ_AND_COMPARE_FW_VERSION;
            this->waiting_for_response = false;
            // Send the read/verify command now and return immediately so the
            // generic "requeue/complete" logic below does not run for this
            // special-case transition.
            this->cansend_fuota_next_command();
            return SUCCESS;
        }
        break;
        case FUOTA_STATE::READ_AND_COMPARE_FW_VERSION:
            status_to_update = FuotaProgStatus::READ_FW_TARGET_NODE;
            break;
        case FUOTA_STATE::NETWORK_UNSILENCE:
        case FUOTA_STATE::TARGET_NODE_UNSILENCE:
        case FUOTA_STATE::GATEWAY_PATH_UNSILENCE:
        {
            status_to_update = FuotaProgStatus::NETWORK_UNSILENCE;
            this->ondemand_fuota_update_status(status_to_update, failure_error_code, this->current_active_request_id.load());
            {
                client.print_and_log("(%s) -> [FUOTA] Moving to ROLLBACK_TO_NORMAL_COMM_MODE after unsilence timeout\n", client.gateway_id);
                this->handle_unsilencefailure_fuotaCompletion_backtonormal();
            }
            break;
        }
        case FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE:
        case FUOTA_STATE::IDLE:
        default:
            // For unmapped states, mark as FUOTA_FAILED to ensure upgrade is marked as failed
            status_to_update = FuotaProgStatus::FUOTA_FAILED;
            break;
        }

        // Always update status when retries are exhausted (status_to_update should never be -1 now)
        if (status_to_update != -1)
        {
            client.print_and_log("(%s) -> [STATUS UPDATE] State %d timeout (after %d retries), updating status to %d with error_code=%d\n", client.gateway_id, state_status, cntx.retry_count, status_to_update, failure_error_code);
            this->ondemand_fuota_update_status(status_to_update, failure_error_code, this->current_active_request_id.load());
        }
        else
        {
            // This should not happen after the fix, but kept for safety
            client.print_and_log("(%s) -> [STATUS] State %d timeout (after %d retries), marking as FUOTA_FAILED\n", client.gateway_id, state_status, cntx.retry_count);
            this->ondemand_fuota_update_status(FuotaProgStatus::FUOTA_FAILED, failure_error_code, this->current_active_request_id.load());
        }

        this->stop_retry_context();
        this->waiting_for_response = false;
        this->requeue_current_fuota_request_for_retry();
        client.print_and_log("(%s) -> [FUOTA] Moving to completion handler after retry exhaustion,current state: %d\n", client.gateway_id, static_cast<int>(this->ondemand_fuota_state));
        this->handle_fuota_completion();
        return SUCCESS;
    }

    case FuotaTimeoutResult::DISCONNECT:
    {
        client.print_and_log("(%s) -> [FUOTA] No response after primary retries — disconnecting gateway and deferring the request to the tail of the queue\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*further attempts*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->stop_retry_context();

        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

        client.gatewayStatus = Status::DISCONNECTED;
        client.print_and_log("(%s) -> [FUOTA] Gateway disconnected at state and no response (main retry exhaustion), last FSM state :%d\n", client.gateway_id, this->ondemand_fuota_state);
        return e_failure;
    }

    case FuotaTimeoutResult::TERMINATE:
    default:
    {
        client.print_and_log("(%s) -> [FUOTA] Fatal timeout — aborting FUOTA\n", client.gateway_id);

        this->stop_retry_context();
        this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
        return e_failure;
    }
    }
}

// not using as of now
int Fuota::frame_a_retry_comamnd_for_pmesh_routine()
{
    client.print_and_log("(%s) -> Function: Retry command for pmesh Routine\n", client.gateway_id);
    unsigned char last_command[1024] = {0};
    char txd_time[26] = {0};
    int send_req_count = 0;
    int l_len = 0;
    int l_written = 0;
    memset(last_command, 0, sizeof(last_command));

    // Store the original command to resend on retry
    memcpy(last_command, this->client_tx_buffer, sizeof(this->client_tx_buffer));
    int last_command_length = this->client_tx_buffer[1] + 2; // Length is stored in byte 1

    do
    {
        if (send_req_count < cntx.max_retries)
        {
            l_written = send(client.get_client_socket(), last_command, last_command_length - 1, 0);

            gettimeofday(&this->startTime, nullptr);
            // page_ctx.current_page++;
            client.print_Tx_Rx("(%s) -> PMESH command: ", client.gateway_id);
            for (int i = 0; i < last_command_length - 1; i++)
            {
                client.print_Tx_Rx("%02X ", last_command[i]);
            }
            client.print_Tx_Rx("\n");

            client.print_and_log("(%s) -> l_written: %d", client.gateway_id, l_written);
            client.print_and_log("(%s) -> this->current_fuotacommand[]: %lu", client.gateway_id, sizeof(this->current_fuota_command));
            client.print_and_log("(%s) -> (unsigned char *)&this->current_fuota_command[0]: %p", client.gateway_id, (unsigned char *)&this->current_fuota_command[0]);

            if (l_written == -1) // socket error
            {
                client.print_and_log("(%s) -> [FUOTA] send() error: %s\n", client.gateway_id, strerror(errno));
                // this->thread_run = 0;
                return e_failure;
            }
            if (errno == EPIPE)
            {
                client.print_and_log("(%s) -> [CRITICAL] send() epipe: %s\n", client.gateway_id, strerror(errno));
                // this->thread_run = 0;
                return e_failure;
            }

            int millisec = this->client_get_time(txd_time);
            int ret = clock_gettime(CLOCK_MONOTONIC, &this->start_time);
            if (ret == -1)
            {
                int err_number = errno;
                client.print_and_log("(%s) -> ERROR: clock_gettime failed with error_val: %d, clockget_time return val: %s\n", client.gateway_id, err_number, strerror(errno));
            }
            client.print_and_log("(%s) -> l_written: %d", client.gateway_id, l_written);
            client.print_and_log("(%s) -> Tx Retry Command:", client.gateway_id);

            client.print_and_log("(%s) ->[%s.%03d] = ", client.gateway_id, txd_time, millisec);

            client.print_and_log("(%s) -> client.gateway_id: %s", client.gateway_id, client.gateway_id);

            for (int l_index = 0; l_index < l_written; l_index++)
            {
                client.print_and_log("%02X ", this->current_fuota_command[l_index]);
            }
            client.print_and_log("\n");

            if (l_written == l_len)
            {
                break;
            }
            else
            {
                l_len = l_len - l_written;
            }
            if (l_len < 0) // this is just to be at the safe side
            {
                client.print_and_log("(%s) -> Negative value of l_len: %d", client.gateway_id, l_len);
                break;
            }
        }
        else
        {
            client.print_and_log("(%s) -> Retry write Exceeded ,Aborting the Gateway Conncetion\n", client.gateway_id);
            // this->thread_run = 0;
            return e_failure;
        }
    } while (cntx.retry_count < cntx.max_retries);
    return client.set_recv_timeout_for_client(12);
}

int Fuota::update_client_tx_buffer_with_route(uint8_t *client_tx_buffer, const uint8_t *payload, int payload_len, uint8_t pkt_type)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (!client_tx_buffer || !payload)
        return -1;

    int idx = 0;
    client_tx_buffer[idx++] = 0x2E; // Start byte

    int len_index = idx;
    client_tx_buffer[idx++] = 0x00; // length placeholder

    client_tx_buffer[idx++] = pkt_type; // Packet type 0x03/0x09

    // IDs
    Utility::extract_ids((const char *)client.gateway_id, this->panid, this->dcu_short_addr);

    // PAN ID
    memcpy(&client_tx_buffer[idx], this->panid, 4);
    idx += 4;

    // SRC addr
    memcpy(&client_tx_buffer[idx], this->dcu_short_addr, 4);
    idx += 4;

    // router index
    client_tx_buffer[idx++] = 0x00;

    // hop count
    router_path_t *route = (router_path_t *)this->current_fuota_route;
    client_tx_buffer[idx++] = route->hop_count;
    // hop paths
    if (route->hop_count == 0)
    {
        // Direct destination — place final 4-byte target address here.
        // `ondemand_mac_addr` holds 8-byte MAC: first 4 = gateway, last 4 = target.
        if (idx + 4 > CLIENT_TX_BUFFER_SIZE)
        {
            client.print_and_log("(%s) -> ERROR: buffer overflow while writing direct destination\n", client.gateway_id);
            this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 3 /*further attempts*/, this->current_active_request_id.load());
            return -1;
        }
        memcpy(&client_tx_buffer[idx], &this->ondemand_mac_addr[4], 4);
        idx += 4;
    }
    else
    {
        for (int i = 0; i < route->hop_count; i++)
        {
            if (idx + 4 > CLIENT_TX_BUFFER_SIZE) // safety check
            {
                client.print_and_log("(%s) -> ERROR: buffer overflow at hop paths\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 3 /*further attempts*/, this->current_active_request_id.load());
                return -1;
            }
            memcpy(&client_tx_buffer[idx], route->paths[i], 4);
            idx += 4;
        }
    }

    // payload
    if (idx + payload_len > CLIENT_TX_BUFFER_SIZE)
    {
        client.print_and_log("(%s) -> ERROR: payload overflow, payload_len=%d\n", client.gateway_id, payload_len);
        return -1;
    }
    memcpy(&client_tx_buffer[idx], payload, payload_len);
    idx += payload_len;

    client_tx_buffer[len_index] = idx - 1; // length
    client.print_and_log("(%s) -> Prepared client_tx_buffer with route (len = %d):\n", client.gateway_id, idx);
    for (int j = 0; j < idx; j++)
    {
        client.print_and_log("%02X ", client_tx_buffer[j]);
    }
    client.print_and_log("\n");
    for (int j = 0; j < idx; j++)
    {
        client.print_Tx_Rx("%02X ", client_tx_buffer[j]);
    }
    client.print_Tx_Rx("\n");
    return idx;
}

int Fuota::cansend_fuota_next_command()
{
    client.print_and_log("(%s) -> Function: %s, timeoutState=%d\n", client.gateway_id, __FUNCTION__, client.stateInfo.timeoutState);

    const bool terminal_fuota_state = this->ondemand_fuota_state == FUOTA_STATE::IDLE || this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;

    // **GUARD (13022026)**: Skip processing if FSM is in terminal/idle state
    // This prevents stale/delayed responses from earlier retries interfering with current state
    if (terminal_fuota_state)
    {
        bool pending_work = !this->cmd_bytes.empty() || !client.RF_ONDEMANDQUEUE.empty();

        client.print_and_log("(%s) -> [STALE RESPONSE] FSM is in terminal state (%d), pending work = %d\n", client.gateway_id, (int)this->ondemand_fuota_state, pending_work, this->cmd_bytes.empty() ? "empty" : "not empty", client.RF_ONDEMANDQUEUE.empty() ? "empty" : "not empty");

        bool resume_pending = !this->cmd_bytes.empty() || !client.RF_RESUMEQUEUE.empty() || this->resume_fuota_flag || resume_post_initiation;

        // If there is pending work (queued resumes or new requests), kick off processing
        if (resume_pending)
        {
            client.print_and_log("(%s) -> [STALERESPONSE] FSM is in terminal state (%d), resume_pending = %d\n", client.gateway_id, (int)this->ondemand_fuota_state, resume_pending);
            client.print_and_log("(%s) -> [RESUME TRIGGER] Pending FUOTA work exists while FSM idle — starting queue processing\n", client.gateway_id);

            // Clear transient response state but set flags to process queued items
            this->waiting_for_response = false;
            this->cmd_bytes.clear();
            client.FUOTA_flag = 1; // ensure FUOTA processing enabled
            this->resume_fuota_flag = true;
            // Start processing queued FUOTA work; process_fuota_queue is re-entrant safe here
            this->process_fuota_queue();
            return e_success_1;
        }

        if (pending_work)
        {
            client.print_and_log("(%s) -> [STALERESPONSE] FSM is in terminal state (%d), resume_pending = %d\n", client.gateway_id, (int)this->ondemand_fuota_state, resume_pending);
            client.print_and_log("(%s) -> [ONDEMAND] Pending FUOTA work exists while FSM idle — starting queue processing\n", client.gateway_id);

            // Clear transient response state but set flags to process queued items
            this->waiting_for_response = false;
            this->cmd_bytes.clear();
            client.FUOTA_flag = 1;
            // Start processing queued FUOTA work; process_fuota_queue is re-entrant safe here
            this->process_fuota_queue();
            return e_success_1;
        }

        // No pending work — treat as stale/delayed response and discard
        this->waiting_for_response = false;
        this->cmd_bytes.clear();
        client.FUOTA_flag = 0;
        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        client.print_and_log("(%s) -> [STALE RESPONSE] FSM in terminal state (%d), ignoring late response\n", client.gateway_id, (int)this->ondemand_fuota_state);
        return e_success_1; // Silently discard stale response
    }

    // Check if gateway is disconnected and abort FUOTA if so
    if (client.gatewayStatus == Status::DISCONNECTED)
    {
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*further attempts*/, this->current_active_request_id.load());
        client.print_and_log("(%s) -> Gateway is disconnected, aborting FUOTA command\n", client.gateway_id);
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

        return e_failure;
    }
    if (client.Meter_Fuota_flag == 1)
    {
        client.print_and_log("(%s) -> Meter FUOTA in progress, skipping FUOTA command processing\n", client.gateway_id);
        client.during_rfFuota_meterFuota_requestscancelled();
    }

    switch (this->ondemand_fuota_state)
    {
    case FUOTA_STATE::OPEN_FILE:
    {
        client.print_and_log("(%s) -> Get the Firmware file path and Name - Preparing FUOTA command\n", client.gateway_id);
        client.print_and_log("[FUOTA ASSERT] Active cmd_bytes = %s\n", std::string(cmd_bytes.begin(), cmd_bytes.end()).c_str());

        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
        // ===== MULTI-GROUP FIX (11022026) =====
        // CRITICAL: Close any stale file pointer from a previous request
        // This prevents file pointer contamination when switching between multi-group requests
        if (this->fouta_read_fd != nullptr)
        {
            client.print_and_log("(%s) -> [MULTI-GROUP] Closing stale file pointer from previous request\n", client.gateway_id);
            fclose(this->fouta_read_fd);
            this->fouta_read_fd = nullptr;
        }
        // =======================================

        if (client.FUOTA_flag == false)
        {
            client.print_and_log("(%s) -> FUOTA already in progress\n", client.gateway_id);
            client.FUOTA_flag = true;
        }

        // Safety check: if cmd_bytes is empty, reset state and exit
        if (cmd_bytes.empty() && this->resume_fuota_flag == false)
        {
            client.print_and_log("(%s) -> [FUOTA] No pending command, rollback to normal mode\n", client.gateway_id);
            ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
            return e_failure;
        }

        if (this->resume_fuota_flag == true)
        {
            client.print_and_log("(%s) -> Resumption of Pending Fuota Request\n", client.gateway_id);
            this->get_resumefuota_for_requestedfirmware_filepath(this->resumed_target_mac, this->firmware_path, client.request_id); // 13072026
        }
        else
        {
            client.print_and_log("(%s) -> [MQTT] FUOTA request Interpreting\n", client.gateway_id);
            this->BASE_HDR_LEN = 0;
            this->resume_from_lastleft = false;
            memset(this->image_tf_command, 0, sizeof(this->image_tf_command));
            this->open_requested_firmware(this->get_app_base_path(), this->firmware_file, this->firmware_path);

            // After opening the firmware for a normal (MQTT) request, check if a persisted
            // resume JSON exists for this request id. If so, load it and continue from
            // the restored state instead of restarting from the beginning.//03082026
            bool loaded_resume = false;
            try
            {
                loaded_resume = this->load_persisted_fuota_resume_state(client.request_id);
            }
            catch (...)
            {
                loaded_resume = false;
            }

            if (!loaded_resume)
            {
                this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
                client.print_and_log("(%s) -> [FUOTA] File opened, state set to GATEWAY_PATH_SILENCE - continuing FSM\n", client.gateway_id);
            }
            else
            {
                // load_persisted_fuota_resume_state already set the FSM state and file position
                client.print_and_log("(%s) -> [RESUME-FOUND] Persisted resume JSON loaded for ReqID=%d; resuming state=%u\n", client.gateway_id, client.request_id, this->ondemand_fuota_state);
                // Mark that we're resuming from last left point so image transfer routines pick up correctly
                this->resume_from_lastleft = true;
            }
        }

        if (this->resume_fuota_flag == true)
        {
            client.print_and_log("(%s) -> [FUOTA] Resume request opened, continuing FSM from restored state=%u\n", client.gateway_id, this->ondemand_fuota_state);
        }
        else
        {
            client.print_and_log("(%s) -> [FUOTA] File opened, state set to GATEWAY_PATH_SILENCE - continuing FSM\n", client.gateway_id);
        }
        return this->cansend_fuota_next_command(); // Recursively process GATEWAY_PATH_SILENCE
    }
    break;

    case FUOTA_STATE::PARENT_READ_TARGET_NODE:
    {
        client.print_and_log("(%s) -> Parent Read Target Node State - Preparing FUOTA command\n", client.gateway_id);
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
        int ret = prepare_parent_read_target_node_cmd();
        if (ret == -2)
        {
            return ret;
        }
        return ret;
    }
    break;

    case FUOTA_STATE::PARENT_SET_TARGET_NODE:
    {
        client.print_and_log("(%s) -> Parent Set Target Node State - Preparing FUOTA command\n", client.gateway_id);
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
        return prepare_parent_set_target_node_cmd();
    }
    break;

    case FUOTA_STATE::GATEWAY_PATH_SILENCE:
        client.print_and_log("(%s) -> Gateway Path Silence State - Preparing FUOTA command\n", client.gateway_id);
        return prepare_gateway_silence_cmd();

    case FUOTA_STATE::TARGET_NODE_SILENCE:
    {
        client.print_and_log("(%s) -> Target Node Path Silence State - Preparing FUOTA command\n", client.gateway_id);
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
        return prepare_targetnode_silence_cmd();
    }

    case FUOTA_STATE::NETWORK_SILENCE:
    {
        client.print_and_log("(%s)-> Next state: NetworkSilence State - Preparing FUOTA command\n", client.gateway_id);
        int status = client.check_gateway_nodelist_empty_or_not((unsigned char *)client.gateway_id);
        if (status > 0)
        {
            client.print_and_log("(%s) -> Gateway node list is empty,proceed with Gateway Only FUOTA\n", client.gateway_id);

            memcpy(&this->current_fuota_target_mac[4], this->dcu_short_addr, 4);
            for (int i = 0; i < 4; i++)
            {
                client.print_and_log("(%s) -> %02X ", client.gateway_id, this->current_fuota_target_mac[i]);
            }
            client.print_and_log("\n");
            // this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ; // skip silencing if no under nodes
            this->ondemand_fuota_state = FUOTA_STATE::PARENT_READ_TARGET_NODE; // skip silencing if no under nodes
            return this->prepare_parent_read_target_node_cmd();
        }
        return this->prepare_silence_the_entire_network_for_fuota();
    }

    case FUOTA_STATE::ENTIRE_NETWORK_SILENCE:
    {
        client.print_and_log("(%s) -> Entire NetworkSilence State - Preparing FUOTA command\n", client.gateway_id);
        int status = client.check_gateway_nodelist_empty_or_not((unsigned char *)client.gateway_id);
        if (status > 0)
        {
            client.print_and_log("(%s) -> Gateway node list is empty,proceed with Gateway Only FUOTA\n", client.gateway_id);

            memcpy(&this->current_fuota_target_mac[4], this->dcu_short_addr, 4);
            for (int i = 0; i < 4; i++)
            {
                client.print_and_log("(%s) -> %02X ", client.gateway_id, this->current_fuota_target_mac[i]);
            }
            client.print_and_log("\n");

            this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER; // skip silencing if no under nodes
            this->ondemand_fuota_update_status(FuotaProgStatus::IMAGE_TRANSFER, 1, this->current_active_request_id.load());
            this->target_node_mac_address();
            router_path_t target_route;
            this->get_target_node_route(ondemand_mac_addr, &target_route);
            this->rfdevicetimeout_resume = false;
            return this->fuota_uploading_process();
        }
        return this->prepare_entire_networksilence();
    }

    case FUOTA_STATE::SECTOR_READ:
        client.print_and_log("(%s) -> Get sector Read State - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_get_sector_read_for_target_node();

    case FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT:
        client.print_and_log("(%s) -> FW Image of Sector Count State - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_fwimage_of_sector_count_cmd();

    case FUOTA_STATE::ERASE_FLASH:
        client.print_and_log("(%s) -> Flash Erase Area State - Preparing FUOTA command\n", client.gateway_id);
        return prepare_flash_erase_command_to_target_node();

    case FUOTA_STATE::FW_IMAGE_TRANSFER:
        client.print_and_log("(%s) -> Flash Image Transfer State - Preparing FUOTA command\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::IMAGE_TRANSFER, 1, this->current_active_request_id.load());
        this->target_node_mac_address();
        router_path_t target_route;
        this->get_target_node_route(ondemand_mac_addr, &target_route);
        return this->fuota_uploading_process();

    case FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER: //
        client.print_and_log("(%s) -> Endof page Transfer State - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_and_get_the_endof_image_transfer();

    case FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE:
        client.print_and_log("(%s) -> Calculate crc State - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_and_calculate_and_verify_crc_value();

    case FUOTA_STATE::ACTIVATE_NEW_FWIMAGE: // write
        client.print_and_log("(%s) -> Activate image State - Preparing FUOTA command\n", client.gateway_id);
        // Basedon prev cmd status wait and send next cmd decision
        return this->prepare_and_get_the_firmware_activate_command();

    case FUOTA_STATE::SEND_ACTIVATE_CMD: // status read
        client.print_and_log("(%s) -> Activate image status read confirmation State - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_and_get_the_firmware_activate_status_command();

    case FUOTA_STATE::READ_AND_COMPARE_FW_VERSION:
        client.print_and_log("(%s) -> Final comparision of Firmware Version - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_to_read_the_firmware_version_for_comparision();

    case FUOTA_STATE::NETWORK_UNSILENCE:
    {
        client.print_and_log("(%s) -> Network UnSilence State - Preparing FUOTA command\n", client.gateway_id);
        int status = client.check_gateway_nodelist_empty_or_not((unsigned char *)client.gateway_id);
        if (status > 0)
        {
            client.print_and_log("(%s) -> Gateway node list is empty, Move to gateway Path Un-silence Only\n", client.gateway_id);
            memcpy(&this->current_fuota_target_mac[4], this->dcu_short_addr, 4);
            for (int i = 0; i < 4; i++)
            {
                client.print_and_log("(%s) -> %02X ", client.gateway_id, this->current_fuota_target_mac[i]);
            }
            client.print_and_log("\n");
            // ---------skip Uns-silencing if no under nodes---------
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
            return this->prepare_to_Unsilence_the_gateway_node();
        }
        return this->prepare_commands_to_Unsilence_the_network_for_fuota();
    }

    case FUOTA_STATE::TARGET_NODE_UNSILENCE:
        client.print_and_log("(%s) -> Target Node Path UnSilence State - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_to_Unsilence_the_target_node();

    case FUOTA_STATE::GATEWAY_PATH_UNSILENCE:
        client.print_and_log("(%s) -> Gateway Path UNSilence State - Preparing FUOTA command\n", client.gateway_id);
        return this->prepare_to_Unsilence_the_gateway_node();

    case FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE:
        return this->prepare_rollback_to_normal_state();
    case FUOTA_STATE::IDLE:
        client.print_and_log("(%s) -> FUOTA FSM is idle, no command to send\n", client.gateway_id);
        return e_success_1;

    default:
        return e_failure;
    }
    return e_success_1;
}

void Fuota::handle_fuota_completion()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    // --------------------------------------------------
    // 1. Prevent Re-Entry
    // --------------------------------------------------
    std::unique_lock<std::mutex> lock(fuota_completion_mutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        client.print_and_log("(%s) -> handle_fuota_completion already running\n", client.gateway_id);
        return;
    }

    auto reset_retry_state = [this]()
    {
        this->stop_retry_context();
        this->reset_request_runtime_state();
        fuota_imagetf_retry_count = 4;
        fuotaimagetf_alternate_count = 0;
        using_alternate_path = false;
        waiting_for_response = false;
        this->rfdevicetimeout_resume = false;
        fuota_retry_count = 0;
        this->lastsector_read_failure_count = 0;
        this->lastsector_page_mismatch_count = 0;
        this->reset_crc(this->crc);
        if (fouta_read_fd != nullptr)
        {
            fclose(fouta_read_fd);
            fouta_read_fd = nullptr;
        }
    };

    // --------------------------------------------------
    // 2. Snapshot queue sizes (diagnostic)
    // --------------------------------------------------
    size_t normal_q = 0, resume_q = 0;
    {
        std::lock_guard<std::mutex> qlock(client.queue_mutex);
        normal_q = client.RF_ONDEMANDQUEUE.size();
        resume_q = client.RF_RESUMEQUEUE.size();
    }

    client.print_and_log("(%s) -> NormalQ=%zu ResumeQ=%zu ResumeFlag=%d\n", client.gateway_id, normal_q, resume_q, resume_fuota_flag);

    // --------------------------------------------------
    // 3. Resume Queue Handling
    // --------------------------------------------------
    // A reconnect-resume request should only take precedence while the resume lane
    // is actively in use. If a newer normal request is already queued, that normal
    // request must be processed before the older requeued request.
    const bool resume_lane_active = this->resume_fuota_flag || this->resume_post_initiation;
    const bool has_resume_pending = !client.RF_RESUMEQUEUE.empty();
    const bool has_normal_pending = !client.RF_ONDEMANDQUEUE.empty();

    if (has_normal_pending)
    {
        resume_fuota_flag = false;
    }
    else if (resume_lane_active && has_resume_pending)
    {
        resume_fuota_flag = true;
    }
    else if (has_resume_pending)
    {
        resume_fuota_flag = true;
    }
    else if (resume_fuota_flag && !has_resume_pending && !has_normal_pending)
    {
        // If resume_fuota_flag is true but both queues are empty, we should not reset the flag
        client.print_and_log("(%s) -> Resume lane active but no pending requests, setting resume_fuota_flag\n", client.gateway_id);
        resume_fuota_flag = true; // Keep it true to indicate that we are in a resume state, even if no requests are pending
    }
    else
    {
        resume_fuota_flag = false;
    }

    if (resume_fuota_flag)
    {
        std::vector<uint8_t> cmd;
        int selected_resume_req_id = -1;

        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            resume_post_initiation = true;
            // Resume cleanup case
            if (resume_q == 0 && normal_q == 0)
            {
                client.print_and_log("(%s) -> Resume cleanup → NETWORK_UNSILENCE\n", client.gateway_id);

                reset_retry_state();
                resume_fuota_flag = true; // Keep resume flag true to indicate initconnection should check mqtt
                ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
                lock.unlock();
                this->cansend_fuota_next_command();
                return;
            }

            std::vector<std::pair<int, std::vector<uint8_t>>> pending_resume_cmds;
            while (!client.RF_RESUMEQUEUE.empty())
            {
                std::vector<uint8_t> entry = client.RF_RESUMEQUEUE.front();
                client.RF_RESUMEQUEUE.pop();

                int req_id = -1;
                std::string entry_str(entry.begin(), entry.end());
                auto parts = client.split(entry_str, ':');
                if (!parts.empty())
                {
                    try
                    {
                        req_id = std::stoi(parts[0]);
                    }
                    catch (...)
                    {
                    }
                }

                pending_resume_cmds.emplace_back(req_id, std::move(entry));
            }

            if (!pending_resume_cmds.empty())
            {
                std::string queued_req_ids;
                for (size_t i = 0; i < pending_resume_cmds.size(); ++i)
                {
                    if (!queued_req_ids.empty())
                        queued_req_ids += ",";
                    queued_req_ids += std::to_string(pending_resume_cmds[i].first);
                }

                client.print_and_log("(%s) -> Resume queue ordering before completion dequeue: [%s]\n",
                                     client.gateway_id, queued_req_ids.c_str());

                auto selected_it = pending_resume_cmds.begin();
                selected_resume_req_id = selected_it->first;
                cmd = std::move(selected_it->second);

                std::vector<std::pair<int, std::vector<uint8_t>>> remaining_resume_cmds;
                remaining_resume_cmds.reserve(pending_resume_cmds.size() - 1);
                for (auto it = pending_resume_cmds.begin() + 1; it != pending_resume_cmds.end(); ++it)
                {
                    remaining_resume_cmds.emplace_back(std::move(*it));
                }

                /*
                std::stable_sort(remaining_resume_cmds.begin(), remaining_resume_cmds.end(),
                                 [](const auto &lhs, const auto &rhs) {
                                     const bool lhs_valid = lhs.first >= 0;
                                     const bool rhs_valid = rhs.first >= 0;
                                     if (lhs_valid != rhs_valid)
                                         return lhs_valid > rhs_valid;
                                     return lhs.first > rhs.first;
                                 });*/

                for (auto &entry : remaining_resume_cmds)
                {
                    client.RF_RESUMEQUEUE.emplace(std::move(entry.second));
                }

                client.print_and_log("(%s) -> Selected resume request REQ=%d (FIFO order)\n", client.gateway_id, selected_resume_req_id);
            }
        }

        if (cmd.empty())
            return;

        client.print_and_log("(%s) -> Processing RESUME request REQ=%d\n", client.gateway_id, selected_resume_req_id);

        reset_retry_state();

        cmd_bytes = cmd;
        std::string cmd_str(cmd.begin(), cmd.end());

        if (!parse_and_update_fuota_request(cmd_str))
        {
            client.print_and_log("(%s) -> Invalid resume command\n", client.gateway_id);
            return;
        }

        client.print_and_log("(%s) -> Parsed resume command for REQ=%d\n", client.gateway_id, client.request_id);
        // Context creation
        FuotaRequestContext *ctx = create_request_context(client.request_id);
        if (!ctx || !switch_to_request(client.request_id))
        {
            client.print_and_log("(%s) -> Failed to create/switch context for resume REQ=%d\n", client.gateway_id, client.request_id);
            cleanup_request_context(client.request_id, true);
            return;
        }

        // Resume always restart from silence. Clear the transient resume-init flag
        // once this request has been consumed so the next queued normal request is
        // not delayed behind an older resume entry.
        ondemand_fuota_state = FUOTA_STATE::OPEN_FILE;
        resume_fuota_flag = true;
        resume_post_initiation = true;

        lock.unlock();
        this->cansend_fuota_next_command();
        return;
    }

    // --------------------------------------------------
    // 4. Normal Queue Empty → Cleanup
    // NormalQ=0 ResumeQ=1 ResumeFlag=0 means we are in a state where a resume request is pending but not yet processed (resume_fuota_flag should be true in this case). We should NOT proceed to cleanup until the resume request is processed. Only when both queues are empty and no resume is pending do we cleanup.
    // --------------------------------------------------
    if (normal_q == 0 && resume_q == 0)
    {
        client.print_and_log("(%s) -> Both FUOTA queues empty → NETWORK_UNSILENCE\n", client.gateway_id);

        reset_retry_state();
        ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
        lock.unlock();
        this->cansend_fuota_next_command();
        return;
    }

    // --------------------------------------------------
    // 5. FSM Protection (Multi-Group Fix)
    // --------------------------------------------------
    if (this->waiting_for_response)
    {
        client.print_and_log("(%s) -> FSM still active for REQ=%d (state=%d)\n", client.gateway_id, client.request_id, (int)ondemand_fuota_state);
        return;
    }

    // --------------------------------------------------
    // 6. Dequeue Normal Request
    // --------------------------------------------------
    std::vector<uint8_t> cmd;
    {
        std::lock_guard<std::mutex> qlock(client.queue_mutex);
        if (!client.RF_ONDEMANDQUEUE.empty())
        {
            cmd = client.RF_ONDEMANDQUEUE.front();
            client.RF_ONDEMANDQUEUE.pop();
        }
    }

    if (cmd.empty())
        return;

    client.print_and_log("(%s) -> Processing NORMAL request\n", client.gateway_id);

    reset_retry_state();

    cmd_bytes = cmd;
    std::string cmd_str(cmd.begin(), cmd.end());

    if (!parse_and_update_fuota_request(cmd_str))
    {
        client.print_and_log("(%s) -> Invalid normal FUOTA command\n", client.gateway_id);
        return;
    }

    // --------------------------------------------------
    // 7. Context Isolation (Multi-Group Safe)
    // --------------------------------------------------
    int old_req = current_active_request_id.load();

    if (old_req >= 0 && old_req != client.request_id)
    {
        client.print_and_log("(%s) -> Switching context from old REQ=%d to new REQ=%d\n", client.gateway_id, old_req, client.request_id);
        cleanup_request_context(old_req, true);
        client.print_and_log("(%s) -> Cleaned old context REQ=%d\n", client.gateway_id, old_req);
    }
    client.print_and_log("(%s) -> Creating/switching context for new REQ=%d\n", client.gateway_id, client.request_id);
    FuotaRequestContext *ctx = create_request_context(client.request_id);
    if (!ctx || !switch_to_request(client.request_id))
    {
        client.print_and_log("(%s) -> Failed to switch to REQ=%d\n", client.gateway_id, client.request_id);
        cleanup_request_context(client.request_id, true);
        return;
    }
    client.print_and_log("(%s) -> Context created/switched for REQ=%d\n", client.gateway_id, client.request_id);
    ctx->request_id = client.request_id;
    ctx->firmware_file = this->firmware_file;
    ctx->fuota_state = FUOTA_STATE::OPEN_FILE;

    ondemand_fuota_state = FUOTA_STATE::OPEN_FILE;
    lock.unlock();
    this->cansend_fuota_next_command();
    return;
}

bool Fuota::wait_after_flash(int wait_sec, std::atomic<bool> &thread_run)
{
    std::mutex mtx;
    std::condition_variable cv;
    std::unique_lock<std::mutex> lock(mtx);

    return cv.wait_for(lock, std::chrono::seconds(wait_sec), [&thread_run]()
                       { return !thread_run.load(std::memory_order_acquire); });
}

#if 0
bool Fuota::wait_after_flash(int wait_sec, std::atomic<bool> &thread_run)
{
    if (!thread_run.load(std::memory_order_acquire))
    {
        return false;
    }

    int sd = client.get_client_socket();
    if (sd < 0)
    {
        client.print_and_log("(%s) -> [WAIT] No valid client socket for FUOTA wait\n", client.gateway_id);
        struct timeval delay = {wait_sec, 0};
        select(0, nullptr, nullptr, nullptr, &delay);
        return false;
    }

    client.print_and_log("(%s) -> [WAIT] Waiting for %d seconds before retry\n", client.gateway_id, wait_sec);

    struct timeval delay = {wait_sec, 0};
    while (thread_run.load(std::memory_order_acquire))
    {
        int sel = select(0, nullptr, nullptr, nullptr, &delay);
        if (sel < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            client.print_and_log("(%s) -> [WAIT] sleep failed during FUOTA wait: %s\n", client.gateway_id, strerror(errno));
            break;
        }
        break;
    }
    return false;
}

bool Fuota::wait_after_flash(int wait_sec, std::atomic<bool> &thread_run)
{
    if (!thread_run.load(std::memory_order_acquire))
    {
        return false;
    }

    int sd = client.get_client_socket();
    if (sd < 0)
    {
        client.print_and_log("(%s) -> [WAIT] No valid client socket for FUOTA wait, skipping socket wait\n", client.gateway_id);
        return false;
    }

    fd_set read_fds;
    struct timeval timeout;
    FD_ZERO(&read_fds);
    FD_SET(sd, &read_fds);

    timeout.tv_sec = wait_sec;
    timeout.tv_usec = 0;

    client.print_and_log("(%s) -> [WAIT] Listening for socket activity for %d seconds...\n", client.gateway_id, wait_sec);

    int sel = select(sd + 1, &read_fds, nullptr, nullptr, &timeout);
    if (sel < 0)
    {
        if (errno != EINTR)
        {
            client.print_and_log("(%s) -> [WAIT] select failed during FUOTA wait: %s\n", client.gateway_id, strerror(errno));
        }
        return false;
    }

    if (!thread_run.load(std::memory_order_acquire))
    {
        return false;
    }
    return sel > 0 && FD_ISSET(sd, &read_fds);
}
#endif

bool Fuota::parse_and_update_fuota_request(const std::string &cmd)
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    std::vector<std::string> parts = client.split(cmd, ':');
    client.print_and_log("(%s) -> FUOTAcmd, parts=%zu, cmd=%s\n\n", client.gateway_id, parts.size(), cmd.c_str());

    if (parts.size() < 7)
    {
        client.print_and_log("(%s) -> [FUOTA ERROR] Invalid FUOTA cmd, parts=%zu, cmd=%s\n", client.gateway_id, parts.size(), cmd.c_str());
        return false;
    }

    try
    {
        client.request_id = std::stoi(parts[0]);
    }
    catch (const std::exception &e)
    {
        client.print_and_log("(%s) -> [FUOTA ERROR] Invalid request_id in FUOTA cmd: %s\n", client.gateway_id, parts[0].c_str());
        return false;
    }

    client.request_id = std::stoi(parts[0]);
    client.firmware_path = parts[5];
    client.firmware_filename = parts[6];

    /* 🔑 CRITICAL */
    this->firmware_file = client.firmware_filename;
    if (this->resume_fuota_flag)
    {
        this->resume_file_name = client.firmware_filename;
        this->resume_fwpath = client.firmware_path;
        client.print_and_log("(%s) -> [RESUME] Updated resume file state: %s\n", client.gateway_id, this->resume_file_name.c_str());
    }
    else
    {
        this->resume_file_name.clear();
        this->resume_fwpath.clear();
    }

    client.print_and_log("(%s) -> [FUOTA] Parsed REQ=%d ,route_from_post_dequeue=%d FWFILE=%s\n\n", client.gateway_id, client.request_id, route_from_post_dequeue, this->firmware_file.c_str());

    std::string paths_block = parts[3];

    // Extract primary path (before first ';')
    size_t semicolon_pos = paths_block.find(';');
    std::string primary_path = (semicolon_pos != std::string::npos) ? paths_block.substr(0, semicolon_pos) : paths_block;
    client.print_and_log("(%s) -> dequed request primary_path:%s\n", client.gateway_id, primary_path.c_str());

    // ---- Validate format ----
    size_t dot_pos = primary_path.find('.');
    if (dot_pos == std::string::npos)
    {
        client.print_and_log("(%s) -> [ERROR] Invalid path format (missing dot)\n", client.gateway_id);
        return false;
    }

    // ---- Extract hop count ----
    int hop_count = 0;
    try
    {
        hop_count = std::stoi(primary_path.substr(0, dot_pos));
    }
    catch (...)
    {
        client.print_and_log("(%s) -> [ERROR] Invalid hop_count format\n", client.gateway_id);
        return false;
    }
    client.print_and_log("(%s) -> Parsed hop_count = %d\n", client.gateway_id, hop_count);

    // ================= ROUTE DECISION =================
    if (hop_count > 0)
    {
        // Multi-hop case → update route
        bool route_updated =
            this->post_fuota_update_route_from_path_string(parts[1], primary_path);

        if (!route_updated)
        {
            client.print_and_log("(%s) -> [ERROR] Route update failed\n", client.gateway_id);
            return false;
        }
    }
    else
    {
        // hop_count == 0 → Direct gateway case

        TargetRouteContext direct_ctx{};
        std::vector<uint8_t> gw_bin(8);

        Utility::ascii_hex_to_bin(gw_bin.data(), parts[1].c_str(), 16);

        // Source = gateway short address (last 4 bytes)
        memcpy(direct_ctx.src_addr, &gw_bin[4], 4);

        // PAN = derived from gateway
        direct_ctx.pan_id[0] = 0x00;
        direct_ctx.pan_id[1] = 0x00;
        direct_ctx.pan_id[2] = gw_bin[6];
        direct_ctx.pan_id[3] = gw_bin[7];

        direct_ctx.route.route_index = 0;
        direct_ctx.route.hop_count = 0;

        {
            std::lock_guard<std::mutex> lock(target_route_mutex);
            current_target_route = direct_ctx;
            route_from_post_dequeue = true;
        }

        client.print_and_log("(%s) -> Direct gateway route prepared (hop=0)\n", client.gateway_id);
    }
    size_t us = this->firmware_file.find_last_of('_');
    size_t dot = this->firmware_file.find_last_of('.');

    bool target_from_path = false;
    if (hop_count > 0)
    {
        uint8_t path_target_mac[4] = {0};
        {
            std::lock_guard<std::mutex> lock(target_route_mutex);
            if (current_target_route.route.hop_count == hop_count && hop_count <= MAX_ROUTE_HOPS)
            {
                memcpy(path_target_mac, current_target_route.route.paths[hop_count - 1], 4);
            }
        }
        if (path_target_mac[0] || path_target_mac[1] || path_target_mac[2] || path_target_mac[3])
        {
            memcpy(requested_target_device, path_target_mac, 4);
            target_from_path = true;
            client.print_and_log("(%s) -> Requested Target MAC derived from route path = %02X:%02X:%02X:%02X\n",
                                 client.gateway_id,
                                 requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
        }
    }

    if (!target_from_path)
    {
        if (us != std::string::npos && dot != std::string::npos && dot > us)
        {
            std::string mac_str = this->firmware_file.substr(us + 1, dot - us - 1);
            if (mac_str.length() != 8)
            {
                client.print_and_log("(%s) -> [ERROR] Invalid MAC length in filename: %s\n", client.gateway_id, mac_str.c_str());
                return false;
            }
            memset(requested_target_device, 0, 4);
            Utility::ascii_hex_to_bin(requested_target_device, mac_str.c_str(), mac_str.length());
            client.print_and_log("(%s) -> Requested Target MAC = %02X:%02X:%02X:%02X\n", client.gateway_id, requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
        }
        else
        {
            client.print_and_log("(%s) -> [ERROR] Unable to extract target MAC from firmware filename\n", client.gateway_id);
            return false;
        }
    }

    return true;
}

// ============================================================================================
// STAGE 2: Response validation - Check if response is from the correct target node
// ============================================================================================
bool Fuota::validate_fuota_response_from_target(unsigned char *data, int len, uint8_t expected_pkt_type)
{
    /**
     * Validates that a FUOTA response packet is from the expected target/destination node.
     *
     * PMESH Response Packet Format:
     * [0]=START_BYTE(0x2E) [1]=LENGTH [2]=PACKET_TYPE [3-6]=PAN_ID [7-10]=SOURCE_MAC [11-14]=DEST_MAC [15+]=PAYLOAD
     *
     * For alternate path responses, the source MAC (bytes 7-10) should match either:
     * - The target node if it's a direct response
     * - The intermediate router if coming through alternate path
     *
     * Returns: true if valid response from expected destination, false otherwise
     */

    client.print_and_log("(%s) -> [RESPONSE VALIDATION] Validating response (len=%d, expected_pkt_type=0x%02X)\n", client.gateway_id, len, expected_pkt_type);

    if (len < 16)
    {
        client.print_and_log("(%s) -> [ERROR] Response too short: %d bytes (min 16 required)\n", client.gateway_id, len);
        return false;
    }

    if (data[0] != HES_START_BYTE)
    {
        client.print_and_log("(%s) -> [ERROR] Invalid start byte: 0x%02X (expected 0x%02X)\n", client.gateway_id, data[0], HES_START_BYTE);
        return false;
    }

    uint8_t response_pkt_type = data[2];
    client.print_and_log("(%s) -> Response packet type: 0x%02X (expected 0x%02X)\n", client.gateway_id, response_pkt_type, expected_pkt_type);

    // For commission response, also accept related response types
    if (expected_pkt_type == COMMISSION_RESP_PACKET_TYPE)
    {
        if (response_pkt_type != COMMISSION_RESP_PACKET_TYPE && response_pkt_type != 0x04)
        {
            client.print_and_log("(%s) -> [ERROR] Unexpected packet type. Expected 0x%02X, got 0x%02X\n", client.gateway_id, expected_pkt_type, response_pkt_type);
            return false;
        }
    }

    // Extract source MAC from response (bytes 7-10)
    uint8_t response_source_mac[4] = {0};
    memcpy(response_source_mac, &data[7], 4);

    client.print_and_log("(%s) -> Response source MAC: %02X:%02X:%02X:%02X\n", client.gateway_id, response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);

    // Extract destination MAC from response (bytes 11-14) for reverse-path validation
    uint8_t response_dest_mac[4] = {0};
    memset(response_dest_mac, 0, 4);
    memcpy(response_dest_mac, &data[11], 4);
    client.print_and_log("(%s) -> Response dest MAC: %02X:%02X:%02X:%02X\n", client.gateway_id, response_dest_mac[0], response_dest_mac[1], response_dest_mac[2], response_dest_mac[3]);

    // Validate both source and destination MACs for target node silence
    router_path_t *route = (router_path_t *)this->current_fuota_route;
    uint8_t expected_dest_mac[4] = {0};
    memset(expected_dest_mac, 0, sizeof(expected_dest_mac));

    if (route)
    {
        if (route->hop_count == 0)
        {
            // memcpy(expected_dest_mac, &client.pgwid[8], 4);
            sscanf(&client.gateway_id[8], "%2hhx%2hhx%2hhx%2hhx", &expected_dest_mac[0], &expected_dest_mac[1], &expected_dest_mac[2], &expected_dest_mac[3]);

            // Target node is gateway, expected dest MAC is gateway MAC
            client.print_and_log("(%s) -> Direct hop (gateway), dest MAC = %02X:%02X:%02X:%02X\n", client.gateway_id, expected_dest_mac[0], expected_dest_mac[1], expected_dest_mac[2], expected_dest_mac[3]);
        }
        else if (route->hop_count == 1)
        {
            // Single hop, expected dest MAC is ondemand MAC (target node)
            memcpy(expected_dest_mac, &this->ondemand_mac_addr[4], 4);
        }
        else if (route->hop_count > 1)
        {
            // Multi-hop, expected dest MAC is last router in route
            memcpy(expected_dest_mac, route->paths[route->hop_count - 1], 4);
        }
    }

    client.print_and_log("(%s) -> Expected destination MAC based on route: %02X:%02X:%02X:%02X\t,route hop: %d\n", client.gateway_id, expected_dest_mac[0], expected_dest_mac[1], expected_dest_mac[2], expected_dest_mac[3], route->hop_count);

    client.print_and_log("(%s) -> Validating destination MACs %02X:%02X:%02X:%02X\n", client.gateway_id, this->addr_check_buffer[0], this->addr_check_buffer[1], this->addr_check_buffer[2], this->addr_check_buffer[3]);

    // Fallback: when resuming, `addr_check_buffer` may not have been
    // reconstructed from the transmit buffer. Populate it from the
    // persisted expected-response header if empty.
    bool addr_empty = (this->addr_check_buffer[0] == 0 && this->addr_check_buffer[1] == 0 && this->addr_check_buffer[2] == 0 && this->addr_check_buffer[3] == 0);
    if (addr_empty)
    {
        // rf_fuota_expected_resp_header layout: first 11 bytes are fixed header
        // followed by the 4-byte expected source/dest MAC used for response matching.
        if (this->rf_fuota_expected_resp_header[0] == HES_START_BYTE)
        {
            // Defensive: ensure we don't read out of bounds
            int hdr_len = FUOTA_Resp_Header_Len;
            if (hdr_len + 4 <= (int)sizeof(this->rf_fuota_expected_resp_header))
            {
                memcpy(this->addr_check_buffer, &this->rf_fuota_expected_resp_header[hdr_len], 4);
                client.print_and_log("(%s) -> [RESUME-FALLBACK] Reconstructed addr_check_buffer from persisted expected header: %02X:%02X:%02X:%02X\n", client.gateway_id, this->addr_check_buffer[0], this->addr_check_buffer[1], this->addr_check_buffer[2], this->addr_check_buffer[3]);
            }
        }
    }

    // Accept if both source and destination MACs match expected values04032026
    if (memcmp(response_source_mac, response_dest_mac, 4) == 0 && memcmp(response_dest_mac, this->addr_check_buffer, 4) == 0)
    {
        client.print_and_log("(%s) -> Response source MAC matches gateway MAC and destination MAC matches expected target\n", client.gateway_id);
        return true;
    }

    if (memcmp(response_dest_mac, this->addr_check_buffer /*transmitted dest address*/, 4) == 0)
    {
        client.print_and_log("(%s) -> Response destination MAC matches with expected target, accepting response\n", client.gateway_id);
        return true;
    }

    {
        // Debug: print expected ondemand MAC and current route bytes for easier diagnosis
        client.print_and_log("(%s) -> ondemand MAC (final destination 8 bytes): ", client.gateway_id);
        for (int i = 0; i < 8; ++i)
            client.print_and_log(" %02X", this->ondemand_mac_addr[i]);
        client.print_and_log("\n");
    }

    // Check if this is the target node we're communicating with
    // For on-demand FUOTA, validate against target_fuota_route (primary or alternate)
    if (use_alternate_fuota_route && this->alternate_hop_count > 1)
    {
        // When using alternate route, validate response comes from the last hop of alternate path
        // alternate_path is stored as raw bytes (4 bytes per hop)
        client.print_and_log("(%s) -> [DEBUG] Validating against alternate path (hop_count=%d)\n", client.gateway_id, this->alternate_hop_count);

        // Extract the last hop (2nd hop for 2-hop alternate paths) from alternate_path buffer
        // Each hop is 4 bytes, so last hop starts at (hop_count - 1) * 4
        uint8_t expected_alternate_mac[4] = {0};
        int last_hop_offset = (this->alternate_hop_count - 1) * 4;

        if (last_hop_offset + 4 <= (int)sizeof(this->alternate_path))
        {
            memcpy(expected_alternate_mac, &this->alternate_path[last_hop_offset], 4);
            client.print_and_log("(%s) -> Expected alternate path last hop MAC: %02X:%02X:%02X:%02X\n",
                                 client.gateway_id, expected_alternate_mac[0], expected_alternate_mac[1],
                                 expected_alternate_mac[2], expected_alternate_mac[3]);

            // Validate that response comes from the expected alternate path node
            if (memcmp(response_source_mac, expected_alternate_mac, 4) == 0)
            {
                client.print_and_log("(%s) -> ✓ Response from correct alternate path node\n", client.gateway_id);
                return true;
            }
            else
            {
                client.print_and_log("(%s) -> ✗ Response from unexpected node on alternate path. Expected: %02X:%02X:%02X:%02X, Got: %02X:%02X:%02X:%02X\n",
                                     client.gateway_id, expected_alternate_mac[0], expected_alternate_mac[1], expected_alternate_mac[2], expected_alternate_mac[3],
                                     response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);
                return false; // Invalid response - skip alternate retry and go to terminal
            }
        }
        else
        {
            client.print_and_log("(%s) -> [ERROR] Alternate path buffer too small or corrupted (offset=%d)\n", client.gateway_id, last_hop_offset);
            return false; // Corrupted alternate path - skip retry
        }
    }
    else if (((router_path_t *)this->current_fuota_route)->hop_count >= 0)
    {
        client.print_and_log("(%s) -> [DEBUG] Validating against primary path (hop_count=%d)\n", client.gateway_id, ((router_path_t *)this->current_fuota_route)->hop_count);

        router_path_t *route = (router_path_t *)this->current_fuota_route;
#if 0
        // Special case: when hop_count==0 with router_index==0 (direct gateway/self node),
        // accept response from gateway address, not from router path
        uint8_t first_router[4] = {0};
        if (route->hop_count == 0)
        {
            memcpy(first_router, route->paths[0], 4);
        }
        // Check if this is a direct self-node (gateway) response: hop_count forced to 1, but router[0] is gateway MAC
        // uint8_t gateway_mac[4] = {0};
        // memcpy(gateway_mac, &client.pgwid[8], 4); // Gateway MAC is last 4 bytes of pgwid

        bool is_self_node = ((route->hop_count == 0) && memcmp(first_router, this->addr_check_buffer /*gateway_mac*/, 4) == 0);
        client.print_and_log("(%s) -> Is self-node response: %s\n", client.gateway_id, is_self_node ? "YES" : "NO");
        if (is_self_node)
        {
            // Direct gateway response: accept response from gateway address
            if (memcmp(response_source_mac, this->addr_check_buffer /*gateway_mac*/, 4) == 0)
            {
                client.print_and_log("(%s) -> ✓ Response from gateway (direct self-node, hop_count=0 with router[0]=gateway)\n", client.gateway_id);
                return true;
            }
            else
            {
                client.print_and_log("(%s) -> ✗ Expected response from gateway, got: %02X:%02X:%02X:%02X\n", client.gateway_id, response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);
                return false;
            }
        }
#endif
        client.print_and_log("(%s) -> Hop Count %d\n", client.gateway_id, route->hop_count);

        // Special case: direct gateway route (hop_count == 0)
        if (route->hop_count == 0)
        {
            client.print_and_log("(%s) -> [DEBUG] Direct gateway route expected (hop_count=0). Validating response source against gateway MAC\n", client.gateway_id);

            client.print_and_log("(%s) -> MAC %02X:%02X:%02X:%02X, got %02X:%02X:%02X:%02X\n", client.gateway_id, this->addr_check_buffer[0], this->addr_check_buffer[1], this->addr_check_buffer[2], this->addr_check_buffer[3], response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);

            if (memcmp(response_source_mac, this->addr_check_buffer /*gateway MAC from original TX dest*/, 4) == 0)
            {
                client.print_and_log("(%s) -> ✓ Direct gateway silence response accepted (source == gateway MAC)\n", client.gateway_id);
                return true;
            }
            client.print_and_log("(%s) -> ✗ Direct gateway response mismatch. Expected gateway MAC %02X:%02X:%02X:%02X, got %02X:%02X:%02X:%02X\n", client.gateway_id, this->addr_check_buffer[0], this->addr_check_buffer[1], this->addr_check_buffer[2], this->addr_check_buffer[3], response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);
            return false;
        }

        if (route->hop_count > 0)
        {
            // Use helper for target node silence response validation
            if (validate_target_node_silence_response(data, route, this->requested_target_device))
            {
                client.print_and_log("(%s) -> ✓ Response from correct last router (primary path) [helper validated]\n", client.gateway_id);
                return true;
            }
            else
            {
                client.print_and_log("(%s) -> ✗ Response from unexpected router (primary path) [helper failed]\n", client.gateway_id);
                return false;
            }
        }
        else
        {
            client.print_and_log("(%s) -> [ERROR] Invalid route response state hop_count=%d\n", client.gateway_id, route->hop_count);
            return false;
        }
    }
    else
    {
        client.print_and_log("(%s) -> [DEBUG] Delayed response as received -is\n", client.gateway_id);
        return false; // For direct path, we should have already validated source/dest above, so if we reach here it's invalid
    }

    return true;
}

bool Fuota::is_delayed_fuota_packet_type(uint8_t pkt_type)
{
    return pkt_type == 0x03 || pkt_type == 0x09 || pkt_type == 0x05 || pkt_type == 0x11;
}

int Fuota::client_process_rf_fuota_data(unsigned char *data, int len)
{
    client.print_and_log("(%s) -> Function:%s, next state:%d\n", client.gateway_id, __FUNCTION__, this->ondemand_fuota_state);

    handle_meter_fuota_cancel(); // If a Meter FUOTA request comes in during RF FUOTA processing, we need to cancel the current RF FUOTA and handle the Meter FUOTA request instead. This is because the Meter FUOTA request takes precedence and may require different handling than the ongoing RF FUOTA process. By calling this function at the start of processing any RF FUOTA response, we ensure that if a Meter FUOTA request is pending, we can gracefully exit the current RF FUOTA flow and transition to handling the Meter FUOTA request without conflicts or resource contention between the two processes.

    if (client.Meter_Fuota_flag == 1)
    {
        client.print_and_log("(%s) -> During RF FUOTA , Meter Fuota request invoked\n", client.gateway_id);
        client.during_rfFuota_meterFuota_requestscancelled();
    }

    const bool terminal_fuota_state = this->ondemand_fuota_state == FUOTA_STATE::IDLE || this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;

    const bool delayed_response_packet = len > 2 && (data[2] == 0x07 || data[2] == 0x08 || is_delayed_fuota_packet_type(data[2]));

    // Late delayed/in-progress packets must be ignored while the FSM is already
    // terminal. Otherwise they can spuriously wake the queue processor and jump
    // to the next request even though the prior request is already done or stale.
    if (terminal_fuota_state && delayed_response_packet)
    {
        client.print_and_log("(%s) -> [STALE RESPONSE] Ignoring delayed/in-progress packet 0x%02X while FSM is in terminal state %d\n", client.gateway_id, data[2], (int)this->ondemand_fuota_state);
        this->waiting_for_response = false;
        return e_success_0;
    }

    // **GUARD (13022026)**: Skip processing if FSM is in terminal/idle state
    // This prevents stale/delayed responses from earlier retries interfering with current state
    if (terminal_fuota_state)
    {
        bool pending_work = !this->cmd_bytes.empty() || !client.RF_ONDEMANDQUEUE.empty();

        client.print_and_log("(%s) -> [STALE RESPONSE] FSM is in terminal state (%d), pending work = %d\n", client.gateway_id, (int)this->ondemand_fuota_state, pending_work, this->cmd_bytes.empty() ? "empty" : "not empty", client.RF_ONDEMANDQUEUE.empty() ? "empty" : "not empty");

        bool resume_pending = !this->cmd_bytes.empty() || !client.RF_RESUMEQUEUE.empty() || this->resume_fuota_flag || resume_post_initiation;

        // If there is pending work (queued resumes or new requests), kick off processing
        if (resume_pending)
        {
            client.print_and_log("(%s) -> [STALERESPONSE] FSM is in terminal state (%d), resume_pending = %d\n", client.gateway_id, (int)this->ondemand_fuota_state, resume_pending);
            client.print_and_log("(%s) -> [RESUME TRIGGER] Pending FUOTA work exists while FSM idle — starting queue processing\n", client.gateway_id);

            // Clear transient response state but set flags to process queued items
            this->waiting_for_response = false;
            this->cmd_bytes.clear();
            client.FUOTA_flag = 1; // ensure FUOTA processing enabled
            this->resume_fuota_flag = true;
            // Start processing queued FUOTA work; process_fuota_queue is re-entrant safe here
            this->process_fuota_queue();
            return e_success_0;
        }

        if (pending_work)
        {
            client.print_and_log("(%s) -> [STALERESPONSE] FSM is in terminal state (%d), resume_pending = %d\n", client.gateway_id, (int)this->ondemand_fuota_state, resume_pending);
            client.print_and_log("(%s) -> [ONDEMAND] Pending FUOTA work exists while FSM idle — starting queue processing\n", client.gateway_id);

            // Clear transient response state but set flags to process queued items
            this->waiting_for_response = false;
            this->cmd_bytes.clear();
            client.FUOTA_flag = 1;
            // Start processing queued FUOTA work; process_fuota_queue is re-entrant safe here
            this->process_fuota_queue();
            return e_success_0;
        }

        // No pending work — treat as stale/delayed response and discard
        this->waiting_for_response = false;
        this->cmd_bytes.clear();
        client.FUOTA_flag = 0;
        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        client.print_and_log("(%s) -> [STALE RESPONSE] FSM in terminal state (%d), ignoring late response\n", client.gateway_id, (int)this->ondemand_fuota_state);
        return e_success_0; // Silently discard stale response
    }

    if (client.FUOTA_flag != 0)
    {
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
    }

    if (this->current_active_request_id.load() < 0)
    {
        client.print_and_log("(%s) -> [NO ACTIVE FUOTA REQUEST] Ignoring response packet type 0x%02X len=%d because no active request exists\n",
                             client.gateway_id,
                             len > 2 ? data[2] : 0,
                             len);
        this->waiting_for_response = false;
        return e_success_0;
    }

    // ------------------------------------------------------------------
    // GENERIC COMMAND-IN-PROGRESS CHECK 110320226
    // If the last byte of the returned ANT response is 0x07 the device is
    // still working on the previous command.  The FSM should not advance or
    // count this as a failure; instead wait twelve seconds and retry the
    // same command from whatever state we're currently in.  This early
    // catch makes the behaviour consistent across *all* states.
    // ------------------------------------------------------------------
    if (len > 2 && is_delayed_fuota_packet_type(data[2]))
    {
        client.print_and_log("(%s) -> [IGNORE_ECHO] received echoed/delayed command packet 0x%02X while in state %d\n",
                             client.gateway_id, data[2], (int)this->ondemand_fuota_state);
        this->waiting_for_response = false;
        return e_success_0;
    }

    if (len > 0 && (data[2] == 0x03 || data[2] == 0x09) && data[len - 1] == 0x07)
    {
        client.print_and_log("(%s) -> [IN_PROGRESS GENERIC] response=0x07 while in state %d - delaying 12s before retry\n", client.gateway_id, (int)this->ondemand_fuota_state);

        // do not change ondemand_fuota_state so that the next retry sends the
        // same command again
        this->waiting_for_response = false;
        client.set_recv_timeout_for_client(12); // extend socket timeout
        this->wait_after_flash(12, this->thread_run);
        return e_success_0;
    }

    switch (this->ondemand_fuota_state)
    {
    case FUOTA_STATE::OPEN_FILE:
    {
        handle_meter_fuota_cancel();

        if (this->resume_fuota_flag == true)
        {
            client.print_and_log("(%s) -> Resumption of Pending FuotaRequest\n", client.gateway_id);
            this->get_resumefuota_for_requestedfirmware_filepath(this->resumed_target_mac, this->firmware_path, client.request_id);
            this->resume_fuota_flag = true;
            this->ondemand_fuota_update_status(FuotaProgStatus::RESUME_REQUEST, 1, this->current_active_request_id.load());
        }
        else
        {
            client.print_and_log("(%s) -> [MQTT] FUOTA request\n", client.gateway_id);
            this->open_requested_firmware(this->get_app_base_path(), this->firmware_file, this->firmware_path);
        }
        this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
        this->fuota_gateway_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE;
    }
    break;

    case FUOTA_STATE::GATEWAY_PATH_SILENCE:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing Gateway Path Silence Response\n", client.gateway_id);

        // **STAGE 2: Response Validation - Check if from correct node**
        this->fuota_resp_status = data[2];
        bool is_valid_response = this->validate_fuota_response_from_target(data, len, COMMISSION_RESP_PACKET_TYPE);

        if (!is_valid_response)
        {
            if (is_delayed_fuota_packet_type(this->fuota_resp_status))
            {
                client.print_and_log("(%s) -> [RETRY] Delayed/command-echo packet type 0x%02X received in Gateway Path Silence; waiting before retry\n", client.gateway_id, this->fuota_resp_status);
                track_response_failure("DELAYED_RESPONSE");
                this->waiting_for_response = false;
                this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;

                if (has_response_type_exhausted())
                {
                    client.print_and_log("(%s) -> [FAILURE] Gateway Path Silence: Delayed response type exhausted (3 retries)\n", client.gateway_id);
                    reset_response_failure_tracking(); // Reset for next state/request
                    this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0, this->current_active_request_id.load());
                    // this->ondemand_fuota_state = FUOTA_STATE::IDLE;
                    reset_response_failure_tracking(); // Reset per-response-type counters on terminal failure
                    this->waiting_for_response = false;
                    this->stop_retry_context();

                    this->handle_fuota_completion();
                    return e_success_0;
                }

                this->wait_after_flash(12, this->thread_run);
                this->command_response_timeout_at_fuota();
                return e_success_0;
            }

            client.print_and_log("(%s) -> [RETRY] Response from unexpected source, treating as invalid.\n", client.gateway_id);

            // Invalid response from wrong node - track by type and trigger timeout handler
            track_response_failure("INVALID_RESPONSE"); // Track per-response-type counter
            this->waiting_for_response = false;         // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;

            if (has_response_type_exhausted())
            {
                client.print_and_log("(%s) -> [FAILURE] Gateway Path Silence: Invalid response type exhausted (3 retries)\n", client.gateway_id);
                reset_response_failure_tracking(); // Reset for next state/request
                this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0, this->current_active_request_id.load());
                // this->ondemand_fuota_state = FUOTA_STATE::IDLE;
                reset_response_failure_tracking(); // Reset per-response-type counters on terminal failure
                this->waiting_for_response = false;
                this->stop_retry_context();

                this->handle_fuota_completion();
                return e_success_0;
            }
            this->command_response_timeout_at_fuota();
            return e_success_0;
        }

        // **Valid response - proceed with processing**
        if (this->fuota_resp_status == COMMISSION_RESP_PACKET_TYPE)
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 1, this->current_active_request_id.load());
            if (data[len - 1] == 0x00 && (data[len - 2] == 0x9B || data[len - 2] == 0x9D))
            {
                client.print_and_log("(%s) -> ✓ Gateway Path Silence successful, CRC/Status OK, wait for 30sec...\n", client.gateway_id);
                client.insert_fuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)client.gateway_id, (unsigned char *)client.gateway_id, 1 /*gateway silenced*/, 0);

                // Clear waiting_for_response BEFORE waiting, so next command isn't blocked
                this->waiting_for_response = false;

                // Reset retry counters and response-type tracking on success
                cntx.retry_count = 0;
                cntx.alternate_retry = 0;
                use_alternate_fuota_route = false;
                reset_response_failure_tracking(); // Reset per-response-type counters on success

                // After flash exit wait for particular period of time then move forward
                this->wait_after_flash(30, this->thread_run);
                client.print_and_log("(%s) -> Moving to next state after successful gateway silence, hop_count = %d\n", client.gateway_id, client.hop_count);

                if (route_from_post_dequeue && this->rfdevicetimeout_resume == true && !this->resume_fuota_flag) // 09082026
                {
                    // due to rf timeout resume and start from gateway silence irrespective of that resume state then, we need to go to entire network silence state the resume state.
                    client.print_and_log("(%s) -> [POST-DEQUEUE] Route was from post-dequeue, enter into Entire Network Silence\n", client.gateway_id);
                    this->ondemand_fuota_state = FUOTA_STATE::ENTIRE_NETWORK_SILENCE;
                    this->fuota_gateway_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE;
                }
                else
                {
                    // 19022026 Always proceed to TARGET_NODE_SILENCE; skipping is handled in prepare_targetnode_silence_cmd
                    if (client.hop_count == 0)
                    {
                        this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;
                        this->fuota_gateway_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE;
                    }
                    else
                    {
                        this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_SILENCE;
                        this->fuota_gateway_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE;
                    }
                }
            }
            else
            {
                // Status/CRC mismatch - track and retry
                client.print_and_log("(%s) -> [RETRY] Gateway Path Silence - Invalid CRC/Status byte (len=%d, [len-2]=0x%02X, [len-1]=0x%02X)\n", client.gateway_id, len, data[len - 2], data[len - 1]);
                // Insert failure status for gateway node
                client.insert_fuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)client.gateway_id, (unsigned char *)client.gateway_id, 0 /*gateway silence failed*/, 0);
                track_response_failure("INVALID_RESPONSE"); // Track per-response-type counter
                this->waiting_for_response = false;         // Reset flag before retry
                this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;

                if (has_response_type_exhausted())
                {
                    client.print_and_log("(%s) -> [FAILURE] Gateway Path Silence: Invalid response type exhausted (3 retries)\n", client.gateway_id);
                    reset_response_failure_tracking();
                    this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0, this->current_active_request_id.load());
                    // this->ondemand_fuota_state = FUOTA_STATE::IDLE;
                    reset_response_failure_tracking(); // Reset per-response-type counters on terminal failure
                    this->waiting_for_response = false;
                    this->stop_retry_context();

                    this->handle_fuota_completion();
                    return e_success_0;
                }
                this->command_response_timeout_at_fuota();
            }
        }
        else if (this->fuota_resp_status == FUOTA_RESP_PACKET_TYPE)
        {
            client.print_and_log("(%s) -> [RETRY] Unexpected response packet type as Fuota pkt type wait & retry: 0x%02X (expected 0x%02X)\n", client.gateway_id, this->fuota_resp_status, COMMISSION_RESP_PACKET_TYPE);
            this->wait_after_flash(12, this->thread_run);
            track_response_failure("DELAYED_RESPONSE"); // Track as delayed/wrong packet type
            this->waiting_for_response = false;         // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;

            if (has_response_type_exhausted())
            {
                client.print_and_log("(%s) -> [FAILURE] Gateway Path Silence: Delayed response type exhausted (3 retries)\n", client.gateway_id);

                this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0, this->current_active_request_id.load());
                // this->ondemand_fuota_state = FUOTA_STATE::IDLE;
                reset_response_failure_tracking(); // Reset per-response-type counters on terminal failure
                this->waiting_for_response = false;
                this->stop_retry_context();
                this->handle_fuota_completion();
                return e_success_0;
            }
            this->command_response_timeout_at_fuota();
        }
        else
        {
            // Unexpected packet type - go for retry
            client.print_and_log("(%s) -> [RETRY] Unexpected response packet type: 0x%02X (expected 0x%02X)\n", client.gateway_id, this->fuota_resp_status, COMMISSION_RESP_PACKET_TYPE);
            track_response_failure("INVALID_RESPONSE"); // Track per-response-type counter
            this->waiting_for_response = false;         // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;

            if (has_response_type_exhausted())
            {
                client.print_and_log("(%s) -> [FAILURE] Gateway Path Silence: Invalid response type exhausted (3 retries)\n", client.gateway_id);

                this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0, this->current_active_request_id.load());

                reset_response_failure_tracking(); // Reset per-response-type counters on terminal failure
                this->waiting_for_response = false;
                this->stop_retry_context();

                this->handle_fuota_completion();
                return e_success_0;
            }
            this->command_response_timeout_at_fuota();
        }
    }
    break;

    case FUOTA_STATE::TARGET_NODE_SILENCE:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing Target Node Silence Response\n", client.gateway_id);

        // **STAGE 2: Response Validation**
        bool is_valid_response = this->validate_fuota_response_from_target(data, len, 0x04);

        if (!is_valid_response)
        {
            // Categorize the type of response failure (09072026)
            ResponseFailureType failure_type = this->categorize_silence_response_failure(data, len, 0x04, false);

            bool on_primary_path = !this->use_alternate_fuota_route;
            int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
            int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

            // Track failure by type
            int *failure_counter = nullptr;
            const char *failure_type_str = "UNKNOWN";

            switch (failure_type)
            {
            case ResponseFailureType::DEVICE_TIMEOUT:
                failure_counter = &cntx.silence_response_state.device_timeout_count;
                failure_type_str = "DEVICE_TIMEOUT";
                track_response_failure("DEVICE_TIMEOUT");
                break;
            case ResponseFailureType::DELAYED_RESPONSE:
                failure_counter = &cntx.silence_response_state.delayed_response_count;
                failure_type_str = "DELAYED_RESPONSE";
                track_response_failure("DELAYED_RESPONSE");
                break;
            case ResponseFailureType::VALIDATION_FAILED:
                failure_counter = &cntx.silence_response_state.invalid_response_count;
                failure_type_str = "VALIDATION_FAILED";
                track_response_failure("INVALID_RESPONSE");
                break;
            case ResponseFailureType::NO_RESPONSE:
                failure_counter = &cntx.silence_response_state.no_response_count;
                failure_type_str = "NO_RESPONSE";
                track_response_failure("NO_RESPONSE");
                break;
            default:
                failure_counter = &cntx.silence_response_state.invalid_response_count;
                failure_type_str = "UNKNOWN";
                track_response_failure("INVALID_RESPONSE");
            }

            if (failure_counter)
            {
                (*failure_counter)++;
                client.print_and_log("(%s) -> [RESPONSE_STATE] Type=%s Count=%d/%d (Route=%s)\n",
                                     client.gateway_id, failure_type_str, *failure_counter,
                                     cntx.silence_response_state.max_retries_per_state,
                                     on_primary_path ? "PRIMARY" : "ALTERNATE");
            }

            client.print_and_log("(%s) -> [RETRY] Target Node Silence - Response from unexpected source. Type=%s Retry: %d/%d (%s path)\n", client.gateway_id, failure_type_str, current_retry_count, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");

            this->waiting_for_response = false; // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_SILENCE;

            bool delayed_or_device_timeout = (failure_type == ResponseFailureType::DELAYED_RESPONSE || failure_type == ResponseFailureType::DEVICE_TIMEOUT);
            if (delayed_or_device_timeout && current_retry_count < max_retries)
            {
                client.print_and_log("(%s) -> [DELAYED RETRY] Waiting 12 seconds before retrying Target Node Silence due to %s\n", client.gateway_id, failure_type_str);
                this->wait_after_flash(12, this->thread_run);
                this->command_response_timeout_at_fuota();
                return e_success_0;
            }

            if (current_retry_count < max_retries)
            {
                this->command_response_timeout_at_fuota();
            }
            else
            {
                if (on_primary_path && cntx.alternate_maxcnt > 0)
                {
                    client.print_and_log("(%s) -> [RETRY] Primary path exhausted, switching to ALTERNATE path for Target Node Silence\n", client.gateway_id);
                    this->use_alternate_fuota_route = true;
                    cntx.alternate_retry = 0;
                    reset_response_failure_tracking(); // Reset per-response-type counters for alternate path attempt
                    this->command_response_timeout_at_fuota();
                }
                else
                {
                    client.print_and_log("(%s) -> [TERMINAL] Target Node Silence failed after PRIMARY+ALTERNATE retries. Response type=%s Device_timeout=%d Delayed=%d Invalid=%d NoResp=%d\n",
                                         client.gateway_id, failure_type_str,
                                         cntx.silence_response_state.device_timeout_count,
                                         cntx.silence_response_state.delayed_response_count,
                                         cntx.silence_response_state.invalid_response_count,
                                         cntx.silence_response_state.no_response_count);
                    // Update status in DB for failure (customize status/error_code as needed)
                    this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    cntx.retry_count = 0; // Reset for next state
                    cntx.alternate_retry = 0;
                    use_alternate_fuota_route = false;
                    // Reset response state counters for next request
                    cntx.silence_response_state.device_timeout_count = 0;
                    cntx.silence_response_state.delayed_response_count = 0;
                    cntx.silence_response_state.invalid_response_count = 0;
                    cntx.silence_response_state.no_response_count = 0;
                    reset_response_failure_tracking(); // Reset per-response-type counters on terminal failure
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
        }
        else
        {
            uint8_t response_destmac[4] = {0};
            memset(response_destmac, 0, 4);
            memcpy(response_destmac, &data[11], 4);
            client.print_and_log("(%s) -> Response dest address: %02X:%02X:%02X:%02X\n", client.gateway_id, response_destmac[0], response_destmac[1], response_destmac[2], response_destmac[3]);

            if (data[2] == COMMISSION_RESP_PACKET_TYPE && memcmp(this->addr_check_buffer /*transmit dest address*/, response_destmac, 4) == 0)
            {
                if (data[len - 1] == 0x00 && (data[len - 2] == 0x9B))
                {
                    uint8_t target_mac[8] = {0x3C, 0xC1, 0xF6, 0x01, response_destmac[0], response_destmac[1], response_destmac[2], response_destmac[3]};
                    int target_hop_count = 0;

                    client.print_and_log("(%s) -> [DEBUG] Validating target node silence response for target MAC %02X:%02X:%02X:%02X, hop_count=%d\n", client.gateway_id, response_destmac[0], response_destmac[1], response_destmac[2], response_destmac[3], this->current_target_route.route.hop_count);

                    // The silence response packet does not reliably carry hop count in its tail bytes.
                    // Use the hop count from the stored current target route instead.
                    if (this->current_target_route.route.hop_count > 0)
                    {
                        target_hop_count = this->current_target_route.route.hop_count;
                    }
                    else
                    {
                        client.print_and_log("(%s) -> [WARN] No stored target route hop count found, defaulting to 0\n", client.gateway_id);
                    }

                    client.print_and_log("(%s) -> ✅ Target Node Silence successful, CRC/Status OK\n", client.gateway_id);
                    client.print_and_log("(%s) -> Target MAC: %02X%02X%02X%02X%02X%02X%02X%02X\n",
                                         client.gateway_id,
                                         target_mac[0], target_mac[1], target_mac[2], target_mac[3],
                                         target_mac[4], target_mac[5], target_mac[6], target_mac[7]);
                    client.print_and_log("(%s) -> Target hop count: %d\n", client.gateway_id, target_hop_count);

                    client.insert_fuota_Unsilenced_meter_details_in_db((char *)client_query_buffer,
                                                                       target_mac,
                                                                       (unsigned char *)client.gateway_id,
                                                                       1 /*gateway silenced*/,
                                                                       target_hop_count);

                    // Reset retry counters on success
                    cntx.retry_count = 0;
                    cntx.alternate_retry = 0;
                    use_alternate_fuota_route = false;
                    route_from_post_dequeue = false;

                    // Reset response state counters on success
                    cntx.silence_response_state.device_timeout_count = 0;
                    cntx.silence_response_state.delayed_response_count = 0;
                    cntx.silence_response_state.invalid_response_count = 0;
                    cntx.silence_response_state.no_response_count = 0;
                    reset_response_failure_tracking(); // Reset per-response-type counters for next state

                    /*............(20022026)To reset the previous state.........*/
                    router_path_t target_route;
                    target_route.hop_count = -1;
                    std::memset(&target_route, 0, sizeof(target_route));
                    this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;
                    this->fuota_targetnode_silence_state = PATH_SILENCE_STATE::AT_FUOTA_ENABLE;
                }
            }
            else
            {
                // go for retry (invalid packet type)
                client.print_and_log("(%s) -> [RETRY] Target Node Silence - Unexpected packet type 0x%02X\n", client.gateway_id, data[2]);

                // Categorize the type of response failure for invalid packet type case
                ResponseFailureType failure_type = ResponseFailureType::VALIDATION_FAILED;

                bool on_primary_path = !this->use_alternate_fuota_route;
                int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
                int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

                // Track invalid response failure
                cntx.silence_response_state.invalid_response_count++;
                track_response_failure("INVALID_RESPONSE"); // Track per-response-type counter
                client.print_and_log("(%s) -> [RESPONSE_STATE] Type=INVALID_RESPONSE Count=%d/%d (Route=%s)\n",
                                     client.gateway_id, cntx.silence_response_state.invalid_response_count,
                                     cntx.silence_response_state.max_retries_per_state,
                                     on_primary_path ? "PRIMARY" : "ALTERNATE");

                client.print_and_log("(%s) -> [RETRY] Target Node Silence - Response from unexpected source. Retry count: %d/%d (%s path)\n", client.gateway_id, current_retry_count, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");

                this->waiting_for_response = false; // Reset flag before retry
                this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_SILENCE;

                if (current_retry_count < max_retries)
                {
                    this->command_response_timeout_at_fuota();
                }
                else
                {
                    if (on_primary_path && cntx.alternate_maxcnt > 0)
                    {
                        client.print_and_log("(%s) -> [RETRY] Primary path exhausted, switching to ALTERNATE path for Target Node Silence\n", client.gateway_id);
                        this->use_alternate_fuota_route = true;
                        cntx.alternate_retry = 1;
                        reset_response_failure_tracking(); // Reset per-response-type counters for alternate path attempt
                        this->command_response_timeout_at_fuota();
                    }
                    else
                    {
                        client.print_and_log("(%s) -> [TERMINAL] Target Node Silence failed after PRIMARY+ALTERNATE retries. Invalid_response=%d Device_timeout=%d Delayed=%d NoResp=%d\n",
                                             client.gateway_id,
                                             cntx.silence_response_state.invalid_response_count,
                                             cntx.silence_response_state.device_timeout_count,
                                             cntx.silence_response_state.delayed_response_count,
                                             cntx.silence_response_state.no_response_count);
                        // Update status in DB for failure (customize status/error_code as needed)
                        this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0, this->current_active_request_id.load());
                        this->waiting_for_response = false;
                        cntx.retry_count = 0;
                        cntx.alternate_retry = 0;
                        use_alternate_fuota_route = false;
                        // Reset response state counters for next request
                        cntx.silence_response_state.device_timeout_count = 0;
                        cntx.silence_response_state.delayed_response_count = 0;
                        cntx.silence_response_state.invalid_response_count = 0;
                        cntx.silence_response_state.no_response_count = 0;
                        reset_response_failure_tracking(); // Reset per-response-type counters on terminal failure
                        this->handle_fuota_completion();
                        return e_success_0;
                    }
                }
            }
        }
    }
    break;

    case FUOTA_STATE::NETWORK_SILENCE:
    {
        // **STAGE 1: Validate packet type match and extract error code**
        client.print_and_log("(%s) ->  Network Silence Response Processing\n", client.gateway_id);
        if (client.Meter_Fuota_flag == 1)
        {
            client.print_and_log("(%s) -> During RF FUOTA , Meter Fuota request invoked\n", client.gateway_id);
            client.during_rfFuota_meterFuota_requestscancelled();
        }

        handle_meter_fuota_cancel();
        // Get TX packet type from last command buffer (stored at offset 2)
        uint8_t tx_pkt_type = this->client_tx_buffer[2];
        uint8_t rx_pkt_type = data[2];
        uint8_t error_code = data[len - 1]; // Last byte is error code

        client.print_and_log("(%s) -> [PACKET_TYPE_CHECK] TX:0x%02X RX:0x%02X Error_Code:0x%02X\n", client.gateway_id, tx_pkt_type, rx_pkt_type, error_code);

        // Extract source and destination MAC from response (bytes 7-10 is source)
        uint8_t response_source_mac[4];
        uint8_t response_dest_mac[4];
        if (len >= 11)
        {
            memcpy(response_source_mac, &data[7], 4);
            memcpy(response_dest_mac, &data[3], 4);
            client.print_and_log("(%s) -> [RESPONSE SOURCE] %02X:%02X:%02X:%02X\n",
                                 client.gateway_id, response_source_mac[0], response_source_mac[1],
                                 response_source_mac[2], response_source_mac[3]);
            client.print_and_log("(%s) -> [RESPONSE DEST] %02X:%02X:%02X:%02X\n",
                                 client.gateway_id, response_dest_mac[0], response_dest_mac[1],
                                 response_dest_mac[2], response_dest_mac[3]);
        }

        // Extract expected destination from tx buffer (last 4 bytes of route path or direct destination)
        uint8_t expected_dest_mac[4] = {0};
        if (this->client_tx_buffer[10] == 0) // hop_count at byte 10
        {
            // Direct destination (hop_count = 0), use ondemand_mac_addr last 4 bytes
            memcpy(expected_dest_mac, &this->ondemand_mac_addr[4], 4);
        }
        else
        {
            // Multi-hop: expected destination is the last hop in the path
            uint8_t hop_count = this->client_tx_buffer[10];
            int last_hop_offset = 11 + (hop_count - 1) * 4;
            if (last_hop_offset + 4 <= CLIENT_TX_BUFFER_SIZE)
            {
                memcpy(expected_dest_mac, &this->client_tx_buffer[last_hop_offset], 4);
            }
        }

        client.print_and_log("(%s) -> [EXPECTED DEST] %02X:%02X:%02X:%02X\n", client.gateway_id, expected_dest_mac[0], expected_dest_mac[1], expected_dest_mac[2], expected_dest_mac[3]);

        // **VALIDATION 1: Check if TX and RX packet types match**
        if (tx_pkt_type == rx_pkt_type && (data[len - 1] == 0x00 || data[len - 2] == 0x9B))
        {
            client.print_and_log("(%s) -> [PKT TYPE MATCH] TX & RX packet types match (0x%02X). Checking error code...\n", client.gateway_id, tx_pkt_type);

            // When packet types match, check error code (last byte)
            // Error codes 0x00-0x0C are valid success/error indicators
            // 0x07 specifically means "in-progress" - requires 12 second delay before retry
            if (error_code == 0x07 || error_code == 0x06)
            {
                client.print_and_log("(%s) -> [IN-PROGRESS] Received 0x07 (in-progress). Waiting 12 seconds before retry...\n", client.gateway_id);
                this->waiting_for_response = false;
                this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;

                // Determine if on primary or alternate path
                bool on_primary_path = !this->use_alternate_fuota_route;
                int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
                int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

                if (current_retry_count < max_retries)
                {
                    this->advance_retry_counter(on_primary_path);

                    client.print_and_log("(%s) -> [RETRY] Received in-progress response, retrying (Attempt %d/%d) on %s path after 12s delay\n", client.gateway_id, current_retry_count, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");
                    // Set timeout to 12 seconds for in-progress delay
                    client.set_recv_timeout_for_client(12);
                    this->wait_after_flash(12, this->thread_run); // After waiting, the timeout handler will trigger the retry logic
                    return e_success_0;
                }
                else
                {
                    client.print_and_log("(%s) -> [RETRY] %s path retries exhausted (%d/%d), attempting next action\n", client.gateway_id, on_primary_path ? "Primary" : "Alternate", current_retry_count, max_retries);
                    FuotaTimeoutResult retry_action = this->decide_timeout_action();

                    if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                    {
                        this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                        return e_success_0;
                    }
                    else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                    {
                        client.print_and_log("(%s) -> [TERMINAL] Network Silence failed after %d retries - in-progress response\n", client.gateway_id, current_retry_count);
                        this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0 /*failed*/, this->current_active_request_id.load());
                        this->waiting_for_response = false;
                        this->stop_retry_context();
                        this->requeue_current_fuota_request_for_retry(); // Requeue for next attempt
                        this->handle_fuota_completion();
                        return e_success_0;
                    }
                }
                return e_success_0;
            }
        }

        // **VALIDATION 2: Check if response is from expected destination (skip for timeout/in-progress)**
        if (error_code != 0x06 && error_code != 0x07 && memcmp(response_source_mac, expected_dest_mac, 4) != 0)
        {
            client.print_and_log("(%s) -> [VALIDATION FAILED] Response from wrong node - Expected %02X:%02X:%02X:%02X, got %02X:%02X:%02X:%02X\n",
                                 client.gateway_id, expected_dest_mac[0], expected_dest_mac[1], expected_dest_mac[2], expected_dest_mac[3],
                                 response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);

            // Invalid source - increment retry
            this->waiting_for_response = false;
            this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;

            bool on_primary_path = !this->use_alternate_fuota_route;
            int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
            int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

            if (current_retry_count < max_retries)
            {
                client.print_and_log("(%s) -> [RETRY] Retrying (Attempt %d/%d) on %s path\n",
                                     client.gateway_id, current_retry_count + 1, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");
                this->advance_retry_counter(on_primary_path);
                this->command_response_timeout_at_fuota();
            }
            else
            {
                client.print_and_log("(%s) -> [RETRY] %s path retries exhausted (%d/%d), attempting next action\n", client.gateway_id, on_primary_path ? "Primary" : "Alternate", current_retry_count, max_retries);
                FuotaTimeoutResult retry_action = this->decide_timeout_action();
                if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                {
                    this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                    return e_success_0;
                }
                else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                {
                    client.print_and_log("(%s) -> [TERMINAL] Network Silence failed after %d retries - response from wrong node\n", client.gateway_id, current_retry_count);
                    this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0 /*failed*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            return e_success_0;
        }

        // **VALIDATION 3: Check packet type match for success**
        if (rx_pkt_type != COMMISSION_RESP_PACKET_TYPE)
        {
            client.print_and_log("(%s) -> [RETRY] Network Silence - Unexpected packet type: 0x%02X (expected 0x%02X). Attempt %d/%d\n", client.gateway_id, rx_pkt_type, COMMISSION_RESP_PACKET_TYPE, cntx.retry_count + 1, cntx.max_retries);

            this->waiting_for_response = false;
            this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;

            bool on_primary_path = !this->use_alternate_fuota_route;
            int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
            int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

            if (current_retry_count < max_retries)
            {
                this->advance_retry_counter(on_primary_path);
                this->command_response_timeout_at_fuota();
            }
            else
            {
                FuotaTimeoutResult retry_action = this->decide_timeout_action();
                if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                {
                    this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                    return e_success_0;
                }
                else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                {
                    client.print_and_log("(%s) -> [TERMINAL] Network Silence failed after %d retries - invalid packet type\n", client.gateway_id, current_retry_count);
                    this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0 /*failed*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            return e_success_0;
        }

        // **VALIDATION 4: Check CRC/Status bytes (must be 0x00)**
        if (error_code != 0x00)
        {
            client.print_and_log("(%s) -> [RETRY] Network Silence - Invalid status: [len-1]= 0x%02X (expected 0x00). Attempt %d/%d\n", client.gateway_id, error_code, cntx.retry_count + 1, cntx.max_retries);

            this->waiting_for_response = false;
            this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;

            bool on_primary_path = !this->use_alternate_fuota_route;
            int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
            int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

            if (current_retry_count < max_retries)
            {
                this->advance_retry_counter(on_primary_path);
                this->command_response_timeout_at_fuota();
            }
            else
            {
                FuotaTimeoutResult retry_action = this->decide_timeout_action();
                if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                {
                    this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                    return e_success_0;
                }
                else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                {
                    client.print_and_log("(%s) -> [TERMINAL] Network Silence failed after %d retries - invalid status byte\n", client.gateway_id, current_retry_count);
                    this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0 /*failed*/, this->current_active_request_id.load());
                    this->stop_retry_context();
                    this->waiting_for_response = false;
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            return e_success_0;
        }

        // **Valid response - Success**
        client.print_and_log("(%s) -> ✓ Network Silence successful, checking parent read/write hop count\n", client.gateway_id);

        // Clear waiting_for_response BEFORE waiting, so next command isn't blocked
        this->waiting_for_response = false;

        // Reset retry counters on success
        cntx.retry_count = 0;
        cntx.alternate_retry = 0;
        this->fuota_retry_count = 0;
        use_alternate_fuota_route = false;

        // Wait for device to stabilize after network silence command
        this->wait_after_flash(30, this->thread_run);

        this->ondemand_fuota_state = FUOTA_STATE::PARENT_READ_TARGET_NODE;
    }
    break;

    case FUOTA_STATE::ENTIRE_NETWORK_SILENCE:
    {
        client.print_and_log("(%s) -> [Upon Resume jump to ENTIRE_NETWORK_SILENCE] Processing Entire Network Silence Response\n", client.gateway_id);
        handle_meter_fuota_cancel();
        if (len < 15)
        {
            client.print_and_log("(%s) -> [RETRY] Entire Network Silence response too short: %d\n", client.gateway_id, len);
            return INVALID_RESPONSE;
        }
        uint8_t rx_pkt_type = data[2];
        if (rx_pkt_type == COMMISSION_RESP_PACKET_TYPE && data[len - 1] == 0x00)
        {
            client.print_and_log("(%s) -> Entire Network Silence successful. Advancing to PARENT_READ_TARGET_NODE.\n", client.gateway_id);
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            use_alternate_fuota_route = false;
            reset_response_failure_tracking(); // Reset per-response-type counters on success

            this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER;
            if (this->rfdevicetimeout_resume)
            {
                client.print_and_log("(%s) -> [RESUME] Persisting latest resume information after Entire Network Silence\n", client.gateway_id);
                this->persist_fuota_resume_state(this->current_active_request_id.load());
            }
            return this->cansend_fuota_next_command();
        }
        else
        {
            client.print_and_log("(%s) -> [RETRY] Entire Network Silence failed. Packet type: 0x%02X, Status: 0x%02X\n", client.gateway_id, rx_pkt_type, data[len - 1]);
            this->waiting_for_response = false;
            cntx.retry_count++;
            if (cntx.retry_count < cntx.max_retries)
            {
                this->ondemand_fuota_state = FUOTA_STATE::ENTIRE_NETWORK_SILENCE;
                return this->cansend_fuota_next_command();
            }
            else
            {
                client.print_and_log("(%s) -> [FAILURE] Entire Network Silence failed after %d retries.\n", client.gateway_id, cntx.retry_count);
                this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 0 /*failure*/, this->current_active_request_id.load());
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion();
                return SUCCESS;
            }
        }
    }
    break;

    case FUOTA_STATE::PARENT_READ_TARGET_NODE:
    {
        client.print_and_log("(%s) -> Processing Parent Read Target Node Response\n", client.gateway_id);
        handle_meter_fuota_cancel();
        if (len < 15)
        {
            client.print_and_log("(%s) -> [RETRY] Parent Read Target Node response too short: %d\n", client.gateway_id, len);
            return INVALID_RESPONSE;
        }
        TargetRouteContext local_route;
        {
            std::lock_guard<std::mutex> lock(this->target_route_mutex);
            local_route = this->current_target_route;
        }
        uint8_t rx_pkt_type = data[2];
        if (rx_pkt_type == MESH_COMMISSION_PACKET_RESPONSE)
        {
            // Parent Read response
            if (memcmp(&data[3], local_route.pan_id, 4) != 0 ||
                memcmp(&data[7], local_route.src_addr, 4) != 0)
            {
                client.print_and_log("(%s) -> [RETRY] Parent Verify Target response PAN/SRC mismatch\n", client.gateway_id);
                return INVALID_RESPONSE;
            }

            uint8_t cmd = data[len - 7];
            uint8_t status = data[len - 6];
            uint8_t rx_hop_count = data[len - 5];

            if (cmd != 0x1F)
            {
                client.print_and_log("(%s) -> [RETRY] Parent Verify Target unexpected command field: 0x%02X\n", client.gateway_id, cmd);
                return INVALID_RESPONSE;
            }
            if (status != 0x00)
            {
                client.print_and_log("(%s) -> [ERROR] Parent Read reported failure status: 0x%02X\n", client.gateway_id, status);
                this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_READ_FAILED, 0 /*failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion();
                return SUCCESS;
            }
            client.print_and_log("(%s) -> Parent Read Target Node response received. Reported hop count: %d, Payload command Type:%02X\n", client.gateway_id, rx_hop_count, cmd);

            // Use the authoritative hop count recorded at send time when available
            int expected_hop = (this->last_sent_hop_count > 0) ? this->last_sent_hop_count : local_route.route.hop_count;
            if (rx_hop_count == expected_hop && (cmd == 0x1F))
            {
                client.print_and_log("(%s) -> [✅PARENT VERIFY] Hop count matches (%d). Advancing to SECTOR_READ.\n", client.gateway_id, rx_hop_count);
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                cntx.alternate_retry = 0;
                use_alternate_fuota_route = false;
                reset_response_failure_tracking(); // Reset per-response-type counters on success
                this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                // CRITICAL: Must call cansend_fuota_next_command() to prepare and send sector read command
                return this->cansend_fuota_next_command();
            }

            client.print_and_log("(%s) -> [❌PARENT VERIFY] Hop count mismatch expected = %d rx = %d, switching to parent write\n", client.gateway_id, expected_hop, rx_hop_count);
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            use_alternate_fuota_route = false;
            this->ondemand_fuota_state = FUOTA_STATE::PARENT_SET_TARGET_NODE;
            return prepare_parent_set_target_node_cmd();
        }
        else
        {
            client.print_and_log("(%s) -> [❌PARENT VERIFY] Hop count mismatch expected = %d retrycount = %d, sending parent write\n", client.gateway_id, local_route.route.hop_count, cntx.retry_count);
            if (cntx.retry_count < 3)
            {
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::PARENT_READ_TARGET_NODE;
            }
            else
            {
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->requeue_current_fuota_request_for_retry(); // need to requeue the current request for retry test and confirmation
                this->parent_readwrite_for_targetnode_at_rf_fuota_state_cleanup();
            }
        }
    }
    break;

    case FUOTA_STATE::PARENT_SET_TARGET_NODE:
    {
        client.print_and_log("(%s) -> Processing Parent Set Target Node Response\n", client.gateway_id);
        handle_meter_fuota_cancel();

        if (len < 15)
        {
            client.print_and_log("(%s) -> [RETRY] Parent Set Target Node response too short: %d\n", client.gateway_id, len);
            return INVALID_RESPONSE;
        }

        TargetRouteContext local_route;
        {
            std::lock_guard<std::mutex> lock(this->target_route_mutex);
            local_route = this->current_target_route;
        }

        uint8_t rx_pkt_type = data[2];

        if (rx_pkt_type == FUOTA_PARENT_RESP)
        {
            if (memcmp(&data[3], local_route.pan_id, 4) != 0 ||
                memcmp(&data[7], local_route.src_addr, 4) != 0)
            {
                client.print_and_log("(%s) -> [RETRY] Parent Write response PAN/SRC mismatch\n", client.gateway_id);
                return INVALID_RESPONSE;
            }

            client.print_and_log("(%s) -> [✅PARENT WRITE] Response received and validated. Advancing to SECTOR_READ.\n", client.gateway_id);
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            use_alternate_fuota_route = false;
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
            // CRITICAL: Must call cansend_fuota_next_command() to prepare and send sector read command
            return this->cansend_fuota_next_command();
        }
        else
        {
            client.print_and_log("(%s) -> [❌PARENT WRITE] Unexpected packet type: 0x%02X\n", client.gateway_id, rx_pkt_type);
            if (cntx.retry_count < 3)
            {
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::PARENT_SET_TARGET_NODE;
            }
            else
            {
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->parent_readwrite_for_targetnode_at_rf_fuota_state_cleanup();
            }
        }
    }
    break;

    case FUOTA_STATE::SECTOR_READ:
    {
        handle_meter_fuota_cancel();

        // If we receive a response packet that is not the expected sector-read reply,
        // it is likely stale or from a previous parent-read/parent-write command.
        // Ignore it rather than treating it as a SECTOR_READ failure.//23072026
        if (len >= 3 && data[2] != 0x0A)
        {
            client.print_and_log("(%s) -> [SECTOR_READ] Ignoring non-sector-read packet type 0x%02X in SECTOR_READ state\n", client.gateway_id, data[2]);
            this->waiting_for_response = false;
            return e_success_0;
        }

        if (data[len - 2] == 0x00 && data[2] == 0x0A)
        {
            // Shift the high byte 8 bits to the left and use bitwise OR to add the low byte
            this->sector_value = ((data[len - 3] << 8) | data[len - 2]);
            this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 1 /*success*/, this->current_active_request_id.load());
            client.print_and_log("(%s) -> Sector value: %d\n", client.gateway_id, this->sector_value);

            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            this->fuota_retry_count = 0;
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            use_alternate_fuota_route = false;

            if (this->resume_fuota_flag == true)
            {
                client.print_and_log("(%s) -> Resumption of Pending Fuota_Request - Calculate DynamicFuota Parameters\n", client.gateway_id);
                int ret_value = this->resume_dynamicfuotacalculate();
                if (ret_value == e_failure)
                {
                    if (session.file.empty() || this->total_firmwaresize <= 0)
                    {
                        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_SIZE_NULL, 0, this->current_active_request_id.load());
                        this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
                    }
                }
                else
                {
                    this->ondemand_fuota_state = FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT;
                }
            }
            else
            {
                client.print_and_log("(%s) -> Calculate Dynamic Fuota Parameters\n", client.gateway_id);
                int ret_value = this->dynamic_fuota_calculate();
                if (ret_value == e_failure)
                {
                    if (session.file.empty() || this->total_firmwaresize <= 0)
                    {
                        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_SIZE_NULL, 0 /*failure*/, this->current_active_request_id.load());
                        this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
                        // return e_success_1;
                    }
                }
                else
                {
                    this->ondemand_fuota_state = FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT;
                }
            }
        }
        else
        {
            // Check if response validation failed on alternate path
            if (this->use_alternate_fuota_route && !this->validate_fuota_response_from_target(data, len, data[2]))
            {
                client.print_and_log("(%s) -> [TERMINAL] Response validation FAILED on alternate path at SECTOR_READ - skipping alternate retries\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion();
                return e_success_0;
            }

            uint8_t timeout_decision = data[len - 1]; // Last byte is timeout decision code
            int polltimeout = 0;                      // no response from target node
            int invalid_response = 0;                 // invalid response from target node other than 0x06, 0x07

            if (timeout_decision == 0x06)
            {
                // Device timeout: use dedicated counter
                this->device_timeout_retry_count++;
                client.print_and_log("(%s) -> [SECTOR_READ] Device timeout (0x06). Attempt %d/%d\n", client.gateway_id, this->device_timeout_retry_count, this->device_timeout_max_retries);

                if (this->device_timeout_retry_count < this->device_timeout_max_retries)
                {
                    this->waiting_for_response = true;
                    this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 1 /*retry*/, this->current_active_request_id.load());
                    this->advance_retry_counter(true);
                    this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                }
                else
                {
                    client.print_and_log("(%s) -> [SECTOR_READ] Device timeout retries exhausted, moving to network unsilence\n", client.gateway_id);
                    this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    cntx.retry_count = 0;
                    this->device_timeout_retry_count = 0;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            else if (timeout_decision == 0x07)
            {
                // Device still processing previous command: use in-progress counter
                this->device_inprogress_retry_count++;
                client.print_and_log("(%s) -> [SECTOR_READ] Device in-progress (0x07). Attempt %d/%d - waiting 12s then retry\n", client.gateway_id, this->device_inprogress_retry_count, this->device_inprogress_max_retries);
                wait_after_flash(12, this->thread_run); // Wait 12 seconds before retrying
                if (this->device_inprogress_retry_count < this->device_inprogress_max_retries)
                {
                    this->waiting_for_response = true;
                    this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 1 /*retry*/, this->current_active_request_id.load());
                    this->advance_retry_counter(true);
                    this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                }
                else
                {
                    client.print_and_log("(%s) -> [SECTOR_READ] In-progress retries exhausted, moving to network unsilence\n", client.gateway_id);
                    this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    cntx.retry_count = 0;
                    this->device_inprogress_retry_count = 0;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            else
            {
                client.print_and_log("(%s) -> [SECTOR_READ] Invalid response: [len-2]=0x%02X, [2]=0x%02X. Attempt %d/%d\n", client.gateway_id, data[len - 2], data[2], cntx.retry_count + 1, cntx.max_retries);

                // Determine if we're on primary or alternate path and check appropriate retry counter
                bool on_primary_path = !this->use_alternate_fuota_route;
                int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
                int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

                // go for retry
                if (current_retry_count < max_retries)
                {
                    client.print_and_log("(%s) -> [RETRY] Retry of sector read status (Attempt %d/%d) on %s path\n",
                                         client.gateway_id, current_retry_count + 1, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");
                    this->waiting_for_response = true;
                    this->advance_retry_counter(on_primary_path);
                    this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                    this->command_response_timeout_at_fuota();
                }
                else
                {
                    client.print_and_log("(%s) -> [RETRY] %s path retries exhausted (%d/%d), attempting next action\n", client.gateway_id, on_primary_path ? "Primary" : "Alternate", current_retry_count, max_retries);
                    FuotaTimeoutResult retry_action = this->decide_timeout_action();

                    if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                    {
                        client.print_and_log("(%s) -> [ALTERNATE] Switching to alternate route for SECTOR_READ\n", client.gateway_id);
                        // DO NOT reset cntx.retry_count here. Instead, rely on use_alternate_fuota_route flag
                        // and cntx.alternate_retry counter for independent alternate path retry tracking.
                        // This ensures alternate path gets its own 3 full retries.
                        this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                        return e_success_0;
                    }
                    else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                    {
                        client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate) at SECTOR_READ, checking queue\n", client.gateway_id);
                        this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                        this->waiting_for_response = false;
                        this->stop_retry_context();
                        this->requeue_current_fuota_request_for_retry();
                        this->handle_fuota_completion(); // go for check queue if empty network unsilence
                        return e_success_0;
                    }
                    else
                    {
                        client.print_and_log("(%s) -> [TERMINAL] Timeout decision: TERMINATE at SECTOR_READ\n", client.gateway_id);
                        this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                        this->waiting_for_response = false;
                        this->stop_retry_context();
                        this->requeue_current_fuota_request_for_retry();
                        this->handle_fuota_completion();
                        return e_success_0;
                    }
                }
            }
        }
    }
    break;

    case FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing Firmware size\n", client.gateway_id);
        client.print_and_log("(%s) -> Received data for FWIMAGE_OF_SECTOR_COUNT: [len-2]=0x%02X, [len-3]=0x%02X, [2]=0x%02X\n", client.gateway_id, data[len - 2], data[len - 3], data[2]);

        if ((data[len - 2] == 0x00 && data[len - 3] == 0x03) && data[2] == 0x0A)
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::INTIMATE_FW_SIZE, 1 /*success*/, this->current_active_request_id.load());
            this->waiting_for_response = false;

            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            this->fuota_retry_count = 0;
            use_alternate_fuota_route = false;
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
        }
        else
        {
            // Check if response validation failed on alternate path
            if (this->use_alternate_fuota_route && !this->validate_fuota_response_from_target(data, len, data[2]))
            {
                client.print_and_log("(%s) -> [TERMINAL] Response validation FAILED on alternate path at FWIMAGE_OF_SECTOR_COUNT - skipping alternate retries\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::INTIMATE_FW_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry(); // next re-enqueue for retry
                this->handle_fuota_completion();
                return e_success_0;
            }

            client.print_and_log("(%s) -> [FWIMAGE_OF_SECTOR_COUNT] Invalid response: [len-3]=0x%02X, [len-2]=0x%02X, [2]=0x%02X. Attempt %d/%d\n", client.gateway_id, data[len - 3], data[len - 2], data[2], cntx.retry_count + 1, cntx.max_retries);

            // Determine if we're on primary or alternate path and check appropriate retry counter
            bool on_primary_path = !this->use_alternate_fuota_route;
            int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
            int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

            // go for retry
            if (current_retry_count < max_retries)
            {
                client.print_and_log("(%s) -> [RETRY] Retry firmware image sector count (Attempt %d/%d) on %s path\n", client.gateway_id, current_retry_count, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");
                this->waiting_for_response = true;
                this->advance_retry_counter(on_primary_path);
                this->ondemand_fuota_state = FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT;
                this->command_response_timeout_at_fuota();
            }
            else
            {
                client.print_and_log("(%s) -> [RETRY] %s path retries exhausted (%d/%d), attempting next action\n", client.gateway_id, on_primary_path ? "Primary" : "Alternate", current_retry_count, max_retries);
                FuotaTimeoutResult retry_action = this->decide_timeout_action();

                if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                {
                    client.print_and_log("(%s) -> [ALTERNATE] Switching to alternate route for FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);
                    // DO NOT reset cntx.retry_count here. Instead, rely on use_alternate_fuota_route flag
                    // and cntx.alternate_retry counter for independent alternate path retry tracking.
                    // This ensures alternate path gets its own 3 full retries.
                    this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                    return e_success_0;
                }
                else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                {
                    client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate) at FWIMAGE_OF_SECTOR_COUNT, checking queue\n", client.gateway_id);
                    this->ondemand_fuota_update_status(FuotaProgStatus::INTIMATE_FW_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion(); // go for check queue if empty network unsilence
                    return e_success_0;
                }
                else
                {
                    client.print_and_log("(%s) -> [TERMINAL] Timeout decision: TERMINATE at FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);

                    // If all retries are exhausted, mark the gateway as disconnected and update status changed on 13072026
                    this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
                    client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
                    client.gatewayStatus = Status::DISCONNECTED;
                    return e_failure;
                }
            }
        }
    }
    break;

    case FUOTA_STATE::ERASE_FLASH:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing at Erased Old Firmware\n", client.gateway_id);

        if ((data[len - 2] == 0x00 && data[len - 4] == 0x05) && data[2] == 0x0A)
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 1 /*success*/, this->current_active_request_id.load());
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            this->fuota_retry_count = 0;
            use_alternate_fuota_route = false;
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER;
            // this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
        }
        else
        {
            // Handle different failure types with dedicated counters
            // 0x06 -> device timeout (pmesh timeout)
            // 0x07 -> device command in-progress
            // otherwise -> delayed/invalid response

            uint8_t failure_code = data[len - 1];

            if (failure_code == 0x06)
            {
                // Device timeout: use dedicated counter
                this->device_timeout_retry_count++;
                client.print_and_log("(%s) -> [ERASE_FLASH] Device timeout (0x06). Attempt %d/%d\n", client.gateway_id, this->device_timeout_retry_count, this->device_timeout_max_retries);

                if (this->device_timeout_retry_count < this->device_timeout_max_retries)
                {
                    this->waiting_for_response = true;
                    this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 1 /*retry*/, this->current_active_request_id.load());
                    this->advance_retry_counter(true);
                    this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
                }
                else
                {
                    client.print_and_log("(%s) -> [ERASE_FLASH] Device timeout retries exhausted, moving to network unsilence\n", client.gateway_id);
                    this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    cntx.retry_count = 0;
                    this->device_timeout_retry_count = 0;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            else if (failure_code == 0x07)
            {
                // Device still processing previous command: use in-progress counter
                this->device_inprogress_retry_count++;
                client.print_and_log("(%s) -> [ERASE_FLASH] Device in-progress (0x07). Attempt %d/%d - waiting 12s then retry\n", client.gateway_id, this->device_inprogress_retry_count, this->device_inprogress_max_retries);
                wait_after_flash(12, this->thread_run); // Wait 12 seconds before retrying
                if (this->device_inprogress_retry_count < this->device_inprogress_max_retries)
                {
                    this->waiting_for_response = true;
                    this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 1 /*retry*/, this->current_active_request_id.load());
                    this->advance_retry_counter(true);
                    this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
                }
                else
                {
                    client.print_and_log("(%s) -> [ERASE_FLASH] In-progress retries exhausted, moving to network unsilence\n", client.gateway_id);
                    this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    cntx.retry_count = 0;
                    this->device_inprogress_retry_count = 0;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            else
            {

                bool on_primary_path = !this->use_alternate_fuota_route;
                int current_retry_count = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
                int max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

                client.print_and_log("(%s) -> [ERASE_FLASH] Invalid/delayed response (0x%02X). Attempt %d/%d on %s path\n", client.gateway_id, failure_code, current_retry_count + 1, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");

                if (current_retry_count < max_retries)
                {
                    this->waiting_for_response = true;
                    this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 1 /*retry*/, this->current_active_request_id.load());
                    this->advance_retry_counter(on_primary_path);
                    this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
                }
                else
                {
                    client.print_and_log("(%s) -> [ERASE_FLASH] Max retry exceeded on %s path, moving to network unsilence\n", client.gateway_id, on_primary_path ? "PRIMARY" : "ALTERNATE");
                    this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    cntx.retry_count = 0;
                    this->stop_retry_context();
                    this->requeue_current_fuota_request_for_retry();
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
        }
    }
    break;

    case FUOTA_STATE::FW_IMAGE_TRANSFER:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing of Image tarnsfer\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::IMAGE_TRANSFER, 1 /*success*/, this->current_active_request_id.load());
        this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER;
    }
    break;

    case FUOTA_STATE::LAST_UPDATE_FWIMAGE_OF_SECTORCOUNT:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing of the last sector page read\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::GET_P_SUB_PAGE_COUNT, 1 /*success*/, this->current_active_request_id.load());
        if (data[len - 2] == 0x00 && data[2] == 0x0A)
        {
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            this->fuota_retry_count = 0;
            use_alternate_fuota_route = false;
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER;
        }
        else
        {
            // go for retry
            this->ondemand_fuota_state = FUOTA_STATE::LAST_UPDATE_FWIMAGE_OF_SECTORCOUNT;
        }
    }
    break;

    case FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER:
    { // 2F 04 08 01 3C
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processingof the endOf page transfer\n", client.gateway_id);

        if (data[2] == 0x0A && (data[len - 2] == 0x00 && data[len - 4] == 0x09))
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::ENDOF_IMAGE_TF, 1 /*success*/, this->current_active_request_id.load());
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            this->fuota_retry_count = 0;
            cntx.alternate_retry = 0;
            use_alternate_fuota_route = false;
            this->reset_crc(this->crc);        // To reset the crc upon success
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE;
        }
        else
        {
            client.print_and_log("(%s) -> Endof image Retry state\n", client.gateway_id);
            // go for retry
            if (cntx.retry_count < 2)
            {
                client.print_and_log("(%s) -> Retry count at endof page transfer: %d\n", client.gateway_id, cntx.retry_count);
                this->ondemand_fuota_update_status(FuotaProgStatus::ENDOF_IMAGE_TF, 1 /*success*/, this->current_active_request_id.load());
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER;
            }
            else
            {
                client.print_and_log("(%s) -> Endof image transfer failed after primary retries, checking alternate path\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::ENDOF_IMAGE_TF, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->fuota_retry_count = 0;
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion(); // go for check queue if empty network unsilence
                return e_success_0;
            }
        }
    }
    break;

    case FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> caculating of the firmware of latest upload\n", client.gateway_id);

        if ((data[len - 4] == 0x00 && data[len - 6] == 0x0B) && data[2] == 0x0A)
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::VERIFYIMAGE, 1 /*success*/, this->current_active_request_id.load());
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            this->rf_fuota_crc_calculated = false;
            this->reset_crc(this->crc);        // To reset the crc upon success
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::ACTIVATE_NEW_FWIMAGE;
            // wait for 30sec
        }
        else
        {
            {
                // ✅ CRC verify failed after primary retries - try alternate path or give up
                client.print_and_log("(%s) -> CRC verification failed \n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::VERIFYIMAGE, 0 /*Failure*/, this->current_active_request_id.load());
                this->reset_crc(this->crc);
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->stop_retry_context();
                this->handle_fuota_completion(); // go for check queue if empty network unsilence
            }
        }
    }
    break;

    case FUOTA_STATE::ACTIVATE_NEW_FWIMAGE:
    { // 2F 04 0E 01 42
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing of newly activated firmware image status\n", client.gateway_id);
        // 2D 05 0F 01 00 42
        if ((data[len - 2] == 0x00) && data[len - 4] == 0x0F && data[2] == 0x0A)
        {
            // success 01 failure ?
            this->ondemand_fuota_update_status(FuotaProgStatus::ACTIVATE_IMAGE, 1 /*success*/, this->current_active_request_id.load());
            client.print_and_log("(%s) -> Activate image status success, waiting to send activate command after 30sec..\n", client.gateway_id);
            this->wait_after_flash(30, this->thread_run);
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            this->fuota_retry_count = 0;
            use_alternate_fuota_route = false;
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::SEND_ACTIVATE_CMD;
        }
        else
        {
            client.print_and_log("(%s) -> Retry of activate image status:%d\n", client.gateway_id, cntx.retry_count);

            // go for retry
            if (cntx.retry_count < 2)
            {
                client.print_and_log("(%s) -> Retry count at activate new firmware image: %d\n", client.gateway_id, cntx.retry_count);
                this->ondemand_fuota_update_status(FuotaProgStatus::WAITING_OF_ACTIVATE_STS, 1 /*success*/, this->current_active_request_id.load());
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::ACTIVATE_NEW_FWIMAGE;
            }
            else
            {
                client.print_and_log("(%s) -> Max retry exceeded at activate new firmware image,Moving to network unsilence\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::WAITING_OF_ACTIVATE_STS, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->fuota_retry_count = 0;

                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion(); // go for check queue if empty network unsilence
            }
        }
    }
    break;

    case FUOTA_STATE::SEND_ACTIVATE_CMD:
    { // 2F 04 10 01 44
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing at activate firmware conformation state\n", client.gateway_id);

        if ((data[len - 2] == 0x00 /*|| data[len - 2] == 0x01*/) && data[len - 4] == 0x11 && data[2] == 0x0A)
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::GET_ACTIVATE_STS, 1 /*success*/, this->current_active_request_id.load());
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            use_alternate_fuota_route = false;
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->wait_after_flash(30, this->thread_run);
            this->ondemand_fuota_state = FUOTA_STATE::READ_AND_COMPARE_FW_VERSION;
        }
        else if (data[2] == 0x0A && data[len - 4] == 0x11 && data[len - 2] == 0x02) // 2D 05 11 01 02 46
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::GET_ACTIVATE_STS, 0 /*failure*/, this->current_active_request_id.load());
            client.print_and_log("(%s) -> activate image read status failure:%d\n", client.gateway_id, cntx.retry_count);
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            this->fuota_retry_count = 0;
            this->stop_retry_context();
            this->handle_fuota_completion();
        }
        else
        {
            // go for retry at activate image read state
            if (cntx.retry_count < 2)
            {
                client.print_and_log("(%s) -> Retry count at send activate command: %d\n", client.gateway_id, cntx.retry_count);
                this->ondemand_fuota_update_status(FuotaProgStatus::WAITING_OF_ACTIVATE_STS, 1 /*success*/, this->current_active_request_id.load());
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                // this->ondemand_fuota_state = FUOTA_STATE::ACTIVATE_NEW_FWIMAGE; // As per the flow diagram after sending activate command if we are not getting the response then we need to retry sending activate command for 3 times and if after 3 retries also we are not getting the response then we need to move to network unsilence state

                /*changed the flow after discussion on 24032026 to directly move to send activate command state
                 * If Failure go for check queue if empty network unsilence else dequeue next request without retrying activate command as the device is already flashed with new firmware and to avoid bricking of device
                 */
                this->ondemand_fuota_state = FUOTA_STATE::SEND_ACTIVATE_CMD;
            }
            else
            {
                client.print_and_log("(%s) -> Max retry exceeded at send activate command,Moving to network unsilence\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::GET_ACTIVATE_STS, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->fuota_retry_count = 0;
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion(); // go for check queue if empty network unsilence
            }
        }
    }
    break;

    case FUOTA_STATE::READ_AND_COMPARE_FW_VERSION:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing of the firmware comparision\n", client.gateway_id);

        if (data[2] == 0x04)
        {
            // this->ondemand_fuota_update_status(FuotaProgStatus::READ_FW_TARGET_NODE, 1 /*success*/, this->current_active_request_id.load());
            this->waiting_for_response = false;
            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            use_alternate_fuota_route = false;
            int compare_result = this->comparision_of_firmware_from_meterdetails_and_from_latest_uploaded_firmware(data);
            if (compare_result == 0)
            {
                this->ondemand_fuota_update_status(FuotaProgStatus::FUOTA_SUCCESS, 2 /*success*/, this->current_active_request_id.load());
            }

            // This ensures proper network cleanup before processing next request or rollback
            this->waiting_for_response = false;
            this->stop_retry_context();
            this->handle_fuota_completion(); // check for queue if empty network unsilence else dequeue next request
        }
        else
        {
            // go for retry
            if (cntx.retry_count < 2)
            {
                client.print_and_log("(%s) -> Retry count at read and compare firmware version: %d\n", client.gateway_id, cntx.retry_count);
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::READ_AND_COMPARE_FW_VERSION;
            }
            else
            {
                client.print_and_log("(%s) -> Max retry exceeded at read and compare firmware version,Moving to network unsilence\n", client.gateway_id);
                // Irrespective of the failure or success at firmware version comparision moving to network unsilence as the target node is already flashed with new firmware and to avoid bricking of device
                this->ondemand_fuota_update_status(FuotaProgStatus::FUOTA_SUCCESS, 5 /*future read & conform*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->stop_retry_context();
                this->handle_fuota_completion(); // go for check queue if empty network unsilence
            }
        }
    }
    break;

    case FUOTA_STATE::NETWORK_UNSILENCE:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing of the network unsilence state\n", client.gateway_id);

        // **Step 1: Validate packet type (source/destination)**
        if (data[2] != COMMISSION_RESP_PACKET_TYPE)
        {
            client.print_and_log("(%s) -> [RETRY] Network Unsilence - Invalid packet type: 0x%02X, expected 0x%02X. Attempt %d/%d\n",
                                 client.gateway_id, data[2], COMMISSION_RESP_PACKET_TYPE, cntx.retry_count, cntx.max_retries);

            // Invalid packet type - increment retry
            this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
            this->advance_retry_counter(true);

            if (cntx.retry_count >= cntx.max_retries)
            {
                client.print_and_log("(%s) -> [RETRY] Primary path retries exhausted (%d/%d), attempting alternate path\n",
                                     client.gateway_id, cntx.retry_count, cntx.max_retries);
                FuotaTimeoutResult retry_action = this->decide_timeout_action();
                if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                {
                    this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                    return e_success_0;
                }
                else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                {
                    client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate), checking queue\n", client.gateway_id);
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->handle_fuota_completion(); // Check queue or cleanup
                    return e_success_0;
                }
            }
            this->command_response_timeout_at_fuota();
            return e_success_0;
        }

        if (data[2] == COMMISSION_RESP_PACKET_TYPE && (data[len - 1] == 0x00 && data[len - 2] == 0x9B))
        {
            // **Step 2: Validate CRC/Status bytes**
            if (data[len - 1] != 0x00 || (data[len - 2] != 0x9B && data[len - 2] != 0x9D && data[len - 2] != 0x02 && data[len - 2] != 0x01))
            {
                client.print_and_log("(%s) -> [RETRY] Network Unsilence - Invalid CRC/Status: [len-2]=0x%02X, [len-1]=0x%02X. Attempt %d/%d\n", client.gateway_id, data[len - 2], data[len - 1], cntx.retry_count, cntx.max_retries);

                // CRC/Status mismatch - increment retry
                this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
                this->advance_retry_counter(true);

                if (cntx.retry_count >= cntx.max_retries)
                {
                    client.print_and_log("(%s) -> [RETRY] Primary path retries exhausted (%d/%d), attempting alternate path\n", client.gateway_id, cntx.retry_count, cntx.max_retries);
                    FuotaTimeoutResult retry_action = this->decide_timeout_action();
                    if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                    {
                        this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                        return e_success_0;
                    }
                    else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                    {
                        client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate), checking queue\n", client.gateway_id);
                        this->waiting_for_response = false;
                        this->stop_retry_context();
                        this->handle_fuota_completion(); // Check queue or cleanup
                        return e_success_0;
                    }
                }
                this->command_response_timeout_at_fuota();
                return e_success_0;
            }
        }
        // **Valid response - Success**
        client.print_and_log("(%s) -> ✓ Network Unsilence successful\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_UNSILENCE, 1 /*success*/, this->current_active_request_id.load());

        // Reset retry counters on success
        cntx.retry_count = 0;
        cntx.alternate_retry = 0;

        // After flash exit wait for particular period of time then move forward
        this->wait_after_flash(30, this->thread_run);
        if (this->router_path.hop_count > 0)
        {
            this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_UNSILENCE;
        }
        else
        {
            client.print_and_log("(%s) -> Network unsilence process state (no hops) → moving to ROLLBACK\n", client.gateway_id);
            this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
        }
        this->fuota_gateway_Unsilence_state = PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE;
    }
    break;

    case FUOTA_STATE::TARGET_NODE_UNSILENCE:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing of the target node unsilence state\n", client.gateway_id);

        // **Step 1: Validate packet type**
        if (data[2] != COMMISSION_RESP_PACKET_TYPE)
        {
            client.print_and_log("(%s) -> [RETRY] Target Node Unsilence - Invalid packet type: 0x%02X, expected 0x%02X. Attempt %d/%d\n",
                                 client.gateway_id, data[2], COMMISSION_RESP_PACKET_TYPE, cntx.retry_count + 1, cntx.max_retries);

            // Invalid packet type - increment retry
            this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_UNSILENCE;
            this->advance_retry_counter(true);

            if (cntx.retry_count >= cntx.max_retries)
            {
                client.print_and_log("(%s) -> [RETRY] Primary path retries exhausted (%d/%d), attempting alternate path\n",
                                     client.gateway_id, cntx.retry_count, cntx.max_retries);
                FuotaTimeoutResult retry_action = this->decide_timeout_action();
                if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                {
                    this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                    return e_success_0;
                }
                else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                {
                    client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate) at TARGET_NODE_UNSILENCE, checking queue\n", client.gateway_id);
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->handle_fuota_completion(); // Check queue or cleanup
                    return e_success_0;
                }
            }
            this->command_response_timeout_at_fuota();
            return e_success_0;
        }

        // **Step 2: Validate CRC/Status bytes**
        if (data[len - 1] != 0x00 || (data[len - 2] != 0x9B && data[len - 2] != 0x9D && data[len - 2] != 0x02 && data[len - 2] != 0x01))
        {
            client.print_and_log("(%s) -> [RETRY] Target Node Unsilence - Invalid CRC/Status: [len-2]=0x%02X, [len-1]=0x%02X. Attempt %d/%d\n", client.gateway_id, data[len - 2], data[len - 1], cntx.retry_count + 1, cntx.max_retries);

            // CRC/Status mismatch - increment retry
            this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_UNSILENCE;
            this->advance_retry_counter(true);

            if (cntx.retry_count >= cntx.max_retries)
            {
                client.print_and_log("(%s) -> [RETRY] Primary path retries exhausted (%d/%d), attempting alternate path\n",
                                     client.gateway_id, cntx.retry_count, cntx.max_retries);
                FuotaTimeoutResult retry_action = this->decide_timeout_action();
                if (retry_action == FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE)
                {
                    this->prepare_alternate_route_retry(this->client_tx_buffer, this->client_tx_buffer[1] + 1);
                    return e_success_0;
                }
                else if (retry_action == FuotaTimeoutResult::NEXT_FROM_QUEUE)
                {
                    client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate) at TARGET_NODE_UNSILENCE, checking queue\n", client.gateway_id);
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->handle_fuota_completion(); // Check queue or cleanup
                    return e_success_0;
                }
            }
            this->command_response_timeout_at_fuota();
            return e_success_0;
        }

        // **Valid response - Success**
        client.print_and_log("(%s) -> ✓ Target Node Unsilence successful\n", client.gateway_id);
        this->wait_after_flash(30, this->thread_run);

        // Reset retry counters on success
        cntx.retry_count = 0;
        cntx.alternate_retry = 0;

        if (this->router_path.hop_count > 0)
        {
            reset_response_failure_tracking(); // Reset per-response-type counters on success
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
        }
        else
        {
            client.print_and_log("(%s) -> Target node unsilence complete (no hops) → moving to ROLLBACK\n", client.gateway_id);
            this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
        }
        this->fuota_gateway_Unsilence_state = PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE;
    }
    break;

    case FUOTA_STATE::GATEWAY_PATH_UNSILENCE:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> Processing of the gateway network unsilence state\n", client.gateway_id);

        // **Step 1: Validate packet type**
        if (data[2] != COMMISSION_RESP_PACKET_TYPE)
        {
            client.print_and_log("(%s) -> [RETRY] Gateway Path Unsilence - Invalid packet type: 0x%02X, expected 0x%02X\n",
                                 client.gateway_id, data[2], COMMISSION_RESP_PACKET_TYPE);

            // Invalid packet type - track per-response-type counter
            track_response_failure("INVALID_RESPONSE");
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;

            if (has_response_type_exhausted())
            {
                client.print_and_log("(%s) -> [FAILURE] Gateway Path Unsilence: Invalid response type exhausted (3 retries), moving to next request\n", client.gateway_id);
                reset_response_failure_tracking();
                this->waiting_for_response = false;
                this->stop_retry_context();

                if (this->resume_fuota_flag || resume_post_initiation)
                {
                    client.print_and_log("(%s) -> Resume FUOTA retries exhausted at GATEWAY_PATH_UNSILENCE, performing rollback after gateway reconnection\n", client.gateway_id);
                    resume_post_initiation = false;
                    this->resume_fuota_flag = false;
                    client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

                    client.stateInfo.currentState = ClientCurrentState::IDLE;
                    client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                    // This instantly empties the queues without a loop
                    client.print_and_log("(%s) -> Clearing all stale requests from queues\n", client.gateway_id);
                    client.RF_RESUMEQUEUE = {};
                    client.RF_ONDEMANDQUEUE = {};

                    this->resume_rollback_fuota_after_gateway_reconnection();
                }
                else
                {
                    client.print_and_log("(%s) -> Non-resume: Invalid response type exhausted at GATEWAY_PATH_UNSILENCE, moving to ROLLBACK_TO_NORMAL_COMM_MODE\n", client.gateway_id);
                    this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
                }
                return e_success_0;
            }

            // this->advance_retry_counter(true);
            this->command_response_timeout_at_fuota();
            return e_success_0;
        }

        // **Step 2: Validate CRC/Status bytes**
        if (data[len - 1] != 0x00 || (data[len - 2] != 0x9B && data[len - 2] != 0x9D && data[len - 2] != 0x02 && data[len - 2] != 0x01))
        {
            client.print_and_log("(%s) -> [RETRY] Gateway Path Unsilence - Invalid CRC/Status: [len-2]=0x%02X, [len-1]=0x%02X\n",
                                 client.gateway_id, data[len - 2], data[len - 1]);

            // CRC/Status mismatch - track per-response-type counter
            track_response_failure("INVALID_RESPONSE");
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;

            if (has_response_type_exhausted())
            {
                client.print_and_log("(%s) -> [FAILURE] Gateway Path Unsilence: Invalid response type exhausted (3 retries), moving to next request\n", client.gateway_id);
                reset_response_failure_tracking();
                this->waiting_for_response = false;
                this->stop_retry_context();

                if (this->resume_fuota_flag || resume_post_initiation)
                {
                    client.print_and_log("(%s) -> Resume FUOTA retries exhausted at GATEWAY_PATH_UNSILENCE, performing rollback after gateway reconnection\n", client.gateway_id);
                    resume_post_initiation = false;
                    this->resume_fuota_flag = false;
                    client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
                    // This instantly empties the queues without a loop
                    client.print_and_log("(%s) -> Cleare stale requests from RFMeter queues\n", client.gateway_id);
                    client.RF_RESUMEQUEUE = {};
                    client.RF_ONDEMANDQUEUE = {};

                    client.stateInfo.currentState = ClientCurrentState::IDLE;
                    client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                    this->resume_rollback_fuota_after_gateway_reconnection();
                }
                else
                {
                    client.print_and_log("(%s) -> Non-resume: Invalid response type exhausted at GATEWAY_PATH_UNSILENCE, moving to ROLLBACK_TO_NORMAL_COMM_MODE\n", client.gateway_id);
                    this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
                }
                return e_success_0;
            }

            // this->advance_retry_counter(true);
            this->command_response_timeout_at_fuota();
            return e_success_0;
        }

        // **VALID RESPONSE - SUCCESS PATH**
        client.print_and_log("(%s) -> ✓ Gateway Path Unsilence successful, wait for 30 seconds\n", client.gateway_id);

        // ---------- STAGE 1: DATABASE & STATUS UPDATES ----------
        client.updatefuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)client.gateway_id, (unsigned char *)client.gateway_id, 0 /*gateway unsilenced*/);

        // ---------- STAGE 2: CRITICAL FLAGS & RESPONSE HANDLING ----------
        this->waiting_for_response = false;
        this->wait_after_flash(30, this->thread_run);

        // ---------- STAGE 3: RETRY CONTEXT & RESOURCE CLEANUP ----------
        cntx.retry_count = 0;
        cntx.alternate_retry = 0;
        this->fuota_retry_count = 0;
        use_alternate_fuota_route = false;

        // Stop retry context and cleanup resources
        this->stop_retry_context();
        if (this->fouta_read_fd != nullptr)
        {
            fclose(this->fouta_read_fd);
            this->fouta_read_fd = nullptr;
        }

        // ---------- STAGE 4: FUOTA SESSION CLEANUP ----------
        client.FUOTA_flag = 0;
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

        // ---------- STAGE 5: STATE TRANSITION ----------
        this->ondemand_fuota_state = FUOTA_STATE::IDLE;
        client.print_and_log("%s -> resume_fuota_flag:%d, resume_post_initiation:%d\n", client.gateway_id, this->resume_fuota_flag, resume_post_initiation);

        if (this->resume_fuota_flag || resume_post_initiation)
        {
            client.print_and_log("(%s) -> ✓ RESUME FUOTA completed at GATEWAY_PATH_UNSILENCE, executing post-resume rollback sequence\n", client.gateway_id);

            resume_post_initiation = false;
            this->resume_fuota_flag = false;
            // This instantly empties the queues without a loop
            client.print_and_log("(%s) -> Clearing stale requests from RFMeter queues\n", client.gateway_id);
            client.RF_RESUMEQUEUE = {};
            client.RF_ONDEMANDQUEUE = {};

            client.stateInfo.currentState = ClientCurrentState::IDLE;
            client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;

            this->resume_rollback_fuota_after_gateway_reconnection();
            client.print_and_log("(%s) -> ✓ Post-resume rollback sequence completed, client state reset to IDLE\n", client.gateway_id);
        }
        else
        {
            client.print_and_log("(%s) -> ✓ FUOTA DISABLE completed, clearing RF FUOTA FSM\n", client.gateway_id);
            this->waiting_for_response = false;
            // This instantly empties the queues without a loop
            client.print_and_log("(%s) -> Clearing all stale requests from RFMeter queues, next state:%d\n", client.gateway_id, this->ondemand_fuota_state);

            client.RF_RESUMEQUEUE = {};
            client.RF_ONDEMANDQUEUE = {};

            client.stateInfo.currentState = ClientCurrentState::IDLE;
            client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        }
    }
    break;

    case FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE:
    {
        handle_meter_fuota_cancel();
        client.print_and_log("(%s) -> [ROLLBACK] Transitioning to normal communication mode\n", client.gateway_id);

        // ---------- STAGE 1: FILE & RESOURCE CLEANUP ----------
        if (this->fouta_read_fd != nullptr)
        {
            fclose(this->fouta_read_fd);
            this->fouta_read_fd = nullptr;
        }

        // ---------- STAGE 2: RETRY CONTEXT CLEANUP ----------
        cntx.retry_count = 0;
        cntx.alternate_retry = 0;
        this->fuota_retry_count = 0;
        use_alternate_fuota_route = false;
        this->stop_retry_context();

        // ---------- STAGE 3: RESPONSE FLAG CLEANUP ----------
        this->waiting_for_response = false;
        this->ondemand_fuota_state = FUOTA_STATE::IDLE;
        // ---------- STAGE 4: HANDLE RESUME QUEUE (if applicable) ----------
        if (this->resume_fuota_flag)
        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            if (!client.RF_RESUMEQUEUE.empty())
            {
                client.print_and_log("(%s) -> [ROLLBACK] Resume FUOTA detected, dequeuing from RF_RESUMEQUEUE queue\n", client.gateway_id);
                client.RF_RESUMEQUEUE.pop();
            }
            // Clear resume flags
            this->resume_fuota_flag = false;
            resume_post_initiation = false;
            client.RF_RESUMEQUEUE = {};
            client.RF_ONDEMANDQUEUE = {};
            client.print_and_log("(%s) -> [ROLLBACK] Executing post-resume rollback sequence\n", client.gateway_id);
            this->resume_rollback_fuota_after_gateway_reconnection();
            return SUCCESS;
        }

        // ---------- STAGE 5: SESSION & STATE CLEANUP (normal flow) ----------
        client.FUOTA_flag = 0;
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

        // ---------- STAGE 6: CLIENT STATE RESET ----------
        // This instantly empties the queues without a loop
        client.print_and_log("(%s) -> Clearing all requests from RFMeter queues\n", client.gateway_id);
        client.RF_RESUMEQUEUE = {};
        client.RF_ONDEMANDQUEUE = {};

        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;

        // ---------- STAGE 7: FSM TRANSITION ----------

        client.print_and_log("(%s) -> [ROLLBACK] ✓ Back to IDLE state, ready for next request\n", client.gateway_id);
    }
    break;
    case FUOTA_STATE::IDLE:
        // Do nothing, wait for next FUOTA command
        break;

    default:
        break;
    }

    this->cansend_fuota_next_command();
    return SUCCESS;
}

void Fuota::reset_crc(unsigned short int &crc)
{
    crc = 0x0000;
    this->CRC = crc;
    this->rf_fuota_crc_calculated = false;
    client.print_and_log("(%s) -> [reset_crc] CRC reset to 0x0000\n", client.gateway_id);
}

uint16_t Fuota::crc16_update(const uint8_t *data, uint32_t len, uint16_t crc)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    for (uint32_t i = 0; i < len; i++)
    {
        crc = (crc >> 8) ^ crc_tab16[(crc ^ data[i]) & 0xFF];
    }
    client.print_and_log("(%s) -> Final CRC: %02X\n", client.gateway_id, crc);
    return crc;
}

void Fuota::init_crc16_tab(bool &crc_tab16_init, unsigned short int *crc_tab16)
{
    unsigned short int i, j, c, k;

    for (i = 0; i < 256; i++)
    {
        k = 0;
        c = i;
        for (j = 0; j < 8; j++)
        {

            if ((k ^ c) & 0x0001)
                k = (k >> 1) ^ 0xA001;
            else
                k = k >> 1;
            c = c >> 1;
        }

        crc_tab16[i] = k;
    }

    crc_tab16_init = true;

} /* init_crc16_tab */

void Fuota::ensure_crc_table()
{
    bool crc_tab16_init = false;

    if (!crc_tab16_init)
    {
        init_crc16_tab(crc_tab16_init, crc_tab16);
        client.print_and_log("(%s) -> [CRC] CRC16 table initialized\n", client.gateway_id);
    }
}

void Fuota::calculate_crc_for_target_node()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    ensure_crc_table();
    /* ---------- REUSE CRC IF AVAILABLE ---------- */
    if (this->rf_fuota_crc_calculated)
    {
        this->CRC = this->rf_fuota_crc_value;
        client.print_and_log("(%s) -> [CRC] Reusing cached CRC = 0x%04X\n", client.gateway_id, this->CRC);
        return;
    }

    /* ---------- VALIDATION ---------- */
    if (!this->fouta_read_fd || this->total_firmwaresize == 0)
    {
        client.print_and_log("(%s) -> [CRC][ERROR] Invalid file or size\n", client.gateway_id);
        return;
    }

    fseek(this->fouta_read_fd, 0, SEEK_SET);

    uint32_t remaining = this->total_firmwaresize;
    uint8_t buffer[this->sector_value];

    client.print_and_log("(%s) -> [CRC] Start FW size = %u sector = %u\n", client.gateway_id, remaining, this->sector_value);

    while (remaining > 0)
    {
        uint32_t chunk = (remaining > this->sector_value) ? this->sector_value : remaining;

        size_t readBytes = fread(buffer, 1, chunk, this->fouta_read_fd);

        if (readBytes == 0)
        {
            client.print_and_log("(%s) -> [CRC][ERROR] fread failed: %s\n", client.gateway_id, strerror(errno));
            client.print_and_log("(%s) -> [CRC][ERROR] fread failed: %s\n", client.gateway_id, strerror(errno));
            return;
        }

        crc = crc16_update(buffer, readBytes, crc);
        client.print_and_log("(%s) -> [CRC][DBG] chunk=%u crc=0x%04X\n", client.gateway_id, readBytes, crc);
        remaining -= readBytes;
    }

    /* ---------- STORE FOR RETRY / RESUME ---------- */
    this->CRC = crc;
    this->rf_fuota_crc_value = crc;
    this->rf_fuota_crc_calculated = true;

    client.print_and_log("(%s) -> [CRC][SUCCESS] RF FUOTA CRC = 0x%04X\n", client.gateway_id, this->CRC);
}

uint8_t Fuota::update_fuota_response_buff()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    int index = 0;

    if (this->client_tx_buffer[0] == 0)
    {
        int length = this->rf_fuota_expected_resp_header[1] + 1;
        client.print_and_log("(%s) -> [INFO] Expected response header length: %d\n", client.gateway_id, length);
        return length;
    }
    // Copy the fixed header (first 11 bytes)
    memcpy(this->rf_fuota_expected_resp_header, this->client_tx_buffer, 11);
    index = 11;

    // Read hop count from byte 12
    unsigned char hop_count = this->client_tx_buffer[12];

    // Copy the appropriate MAC
    if (hop_count == 0)
    {
        // Direct path — copy 4 bytes from offset 13
        memcpy(&this->rf_fuota_expected_resp_header[index], &this->client_tx_buffer[13], 4);
        index += 4;
    }
    else
    {
        // Multi-hop — copy last hop's 4 bytes
        int last_hop_offset = 13 + (hop_count - 1) * 4;
        memcpy(&this->rf_fuota_expected_resp_header[index], &this->client_tx_buffer[last_hop_offset], 4);
        index += 4;
    }

    client.print_and_log("(%s) -> -> Response data before append payload: ", client.gateway_id);
    for (int i = 0; i < index; i++)
        client.print_and_log("%02X", this->rf_fuota_expected_resp_header[i]);
    client.print_and_log("\n");

    return index;
}

uint8_t Fuota::update_fuota_image_transfer_tx_buff()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    // During resume, the image transfer header was already restored from the JSON snapshot.
    // Rebuilding it from client_tx_buffer would overwrite the persisted header with zeros.
    if ((this->resume_from_lastleft || this->resume_fuota_flag) && this->BASE_HDR_LEN > 0 && this->image_tf_command[0] == 0x2E)
    {
        client.print_and_log("(%s) -> [RESUME] Reusing restored image transfer header (%u bytes)\n", client.gateway_id, this->BASE_HDR_LEN);
        if (this->ondemand_fuota_state == FUOTA_STATE::FW_IMAGE_TRANSFER) // here got pkt type mismatch issue so added this check to ensure command byte is set correctly
        {
            /*
(3CC1F601A3535435) -> [CHECK BEFORE] ExpHdr[0]=2E Len=0E
(3CC1F601A3535435) -> Function: update_fuota_response_buff
(3CC1F601A3535435) -> -> Response data before append payload: 2E130300005435A3535435A3243607
(3CC1F601A3535435) -> [CHECK AFTER] ExpHdr[0]=2E Len=13
(3CC1F601A3535435) -> Function: update_fuota_image_transfer_tx_buff
(3CC1F601A3535435) -> [RESUME] Reusing restored image transfer header (17 bytes)
(3CC1F601A3535435) -> FUOTA Command header len: 17, BASE_HDR_LEN: 17
[HDR] TX Header Len=17 RX Header Len=15
Expected Resp: (2026-08-09 06:29:42.781) 2E130300005435A3535435A32436070000000000

            */
            client.print_and_log("(%s) -> [RESUME] Current state is IMAGE_TRANSFER\n", client.gateway_id);
            this->image_tf_command[2] = FUOTA_PKT_TYPE; // Ensure command byte is set correctly
        }
        return this->BASE_HDR_LEN;
    }

    int index = 0;
    for (int i = 0; i < this->client_tx_buffer[1] + 1; i++)
    {
        client.print_and_log("%02X", this->client_tx_buffer[i]);
    }
    client.print_and_log("\n");

    memcpy((unsigned char *)&this->image_tf_command[index], this->client_tx_buffer, 13);
    index += 13;
    int dest_len = this->client_tx_buffer[12] * 4;

    if (dest_len == 0)
    {
        memcpy((unsigned char *)&this->image_tf_command[index], &this->client_tx_buffer[13], 4);
        index += 4;
    }
    else
    {
        memcpy((unsigned char *)&this->image_tf_command[index], &this->client_tx_buffer[13], this->client_tx_buffer[12] * 4);
        index += dest_len;
    }

    return index;
}

unsigned char Fuota::calculate_checksum(unsigned char input_buff[], unsigned short buff_len)
{
    // client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    unsigned short check_sum_value = 0;

    for (unsigned short i = 0; i < buff_len; i++)
    {
        check_sum_value += input_buff[i];
    }
    return (unsigned char)check_sum_value;
}

/*
 *Reading of last sector/sub page status basedon that response frmae next page command
 */
void Fuota::fix_page_subpage_and_seek()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    int max_sub = this->get_max_sub_page_count(this->FUOTA_Cmd_Header_Len);

    client.print_and_log("(%s) -> max_sub: %d, subpage count: %d\n", client.gateway_id, max_sub, (int)subpage_count);
    // Changed back to >= max_sub to prevent premature page advancement during subpage mismatch recovery

    if (subpage_count >= max_sub)
    {
        subpage_count = 0;
        page_count++;
        client.print_and_log("(%s) -> Subpage count reached max, moving to next page. New page: %d, subpage reset to 0\n", client.gateway_id, page_count);
        client.print_Tx_Rx("(%s) -> Subpage count reached max, moving to next page. New page: %d, subpage reset to 0\n", client.gateway_id, page_count);
    }
    else
    {
        client.print_and_log("(%s) -> subpage_count: %d, page: %d\n", client.gateway_id, (int)subpage_count, page_count);
        client.print_Tx_Rx("(%s) -> subpage_count: %d, page: %d\n", client.gateway_id, (int)subpage_count, page_count);
    }

    long sector = this->sector_value;
    long payload = this->get_max_payload_size(this->FUOTA_Cmd_Header_Len);
    long long offset = (long long)page_count * sector + (long long)subpage_count * payload;

    if (this->fouta_read_fd)
    {
        if (fseeko(this->fouta_read_fd, offset, SEEK_SET) != 0)
        {
            client.print_and_log("(%s) -> fseeko failed: %s offset: %lld\n", client.gateway_id, strerror(errno), offset);
            client.print_Tx_Rx("(%s) -> fseeko failed: %s offset: %lld\n", client.gateway_id, strerror(errno), offset);
            // fallback: abort or continue with previous file pointer depending on your policy
            this->ondemand_fuota_update_status(FuotaProgStatus::IMAGE_TRANSFER, 0 /*success*/, this->current_active_request_id.load());
        }
        else
        {
            client.print_and_log("(%s) -> Gateway Seeked firmware file to offset: %lld (page %d, subpage %d)\n", client.gateway_id, offset, page_count, (int)subpage_count);
            client.print_Tx_Rx("(%s) -> Gateway Seeked firmware file to offset: %lld (page %d, subpage %d)\n", client.gateway_id, offset, page_count, (int)subpage_count);
            this->ondemand_fuota_update_status(FuotaProgStatus::IMAGE_TRANSFER, 1 /*success*/, this->current_active_request_id.load());
        }
    }
    else
    {
        client.print_and_log("(%s) -> Firmware filepointer null while trying to adjust after mismatch\n", client.gateway_id);
        client.print_Tx_Rx("(%s) -> Firmware filepointer null while trying to adjust after mismatch\n", client.gateway_id);
    }

    this->image_tf_command[FUOTA_Cmd_Header_Len + 4] = subpage_count;
    this->image_tf_command[FUOTA_Cmd_Header_Len + 5] = (page_count >> 8);
    this->image_tf_command[FUOTA_Cmd_Header_Len + 6] = (page_count & 0xFF);

    this->rf_fuota_expected_resp_header[FUOTA_Resp_Header_Len + 4] = subpage_count;
    this->rf_fuota_expected_resp_header[FUOTA_Resp_Header_Len + 5] = (page_count >> 8);
    this->rf_fuota_expected_resp_header[FUOTA_Resp_Header_Len + 6] = (page_count & 0xFF);

    memcpy(rf_fuota_expected_resp_header, temp_expect_buf, response_length);
}

/*
 * In the state of Fuota read failed exit from fuota state with updation of respective database statuses
 * While in the command in progress and timeout retry
 * During the page/subpage mismatch state read the last sector/subpage status and take appropriate action
 */
int Fuota::handle_fuota_post_read(int bytes_read)
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    /* ================= SUCCESS ================= */
    if (bytes_read <= 0)
    {
        client.print_and_log("(%s) -> Read Failed: %s\n", client.gateway_id, strerror(errno));
        client.print_Tx_Rx("(%s) -> Read Failed: %s\n", client.gateway_id, strerror(errno));
        // try alternate path
        this->fuota_imagetf_retry_count++;
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());

        return (this->fuota_imagetf_retry_count >= this->MAX_FUOTA_RETRIES) ? FuotaStatus::FUOTA_EXIT : FuotaStatus::FUOTA_RETRY;
    }

    // Guard against short or malformed reads before indexing into the response buffer.
    const size_t packet_len = static_cast<size_t>(bytes_read);
    if (packet_len < 3 || this->fuota_rbuf == nullptr)
    {
        client.print_and_log("(%s) -> FUOTA Invalid response length=%d, ignoring packet\n", client.gateway_id, bytes_read);
        client.print_Tx_Rx("(%s) -> FUOTA Invalid response length=%d, ignoring packet\n", client.gateway_id, bytes_read);
        return FuotaStatus::FUOTA_RETRY;
    }

    const size_t compare_len = std::min<size_t>(this->response_length, packet_len);
    if (compare_len > 0 && memcmp(this->fuota_rbuf, this->rf_fuota_expected_resp_header, compare_len) == 0 && packet_len >= compare_len)
    {
        client.print_and_log("(%s) -> [RX] Response matched\n", client.gateway_id);
        client.print_Tx_Rx("(%s) -> [RX] Response matched\n", client.gateway_id);
        cntx.alternate_retry = 0;
        this->fuota_imagetf_retry_count = 0;
        this->fuotaimagetf_alternate_count = 0;
        this->using_alternate_path = false;

        // ===== MULTI-GROUP FIX (11022026) =====
        // On success, reset poll timeout tracking
        this->fuota_poll_timeout_count = 0;
        this->last_error_was_poll_timeout = false;
        // =======================================

        // ===== DEVICE ERROR SEPARATION (13022026) =====
        // On success, reset device error retry counters
        this->device_timeout_retry_count = 0;
        this->device_inprogress_retry_count = 0;
        // =============================================

        // Reset consecutive page/subpage mismatch counter on successful response
        this->lastsector_page_mismatch_count = 0;

        return FuotaStatus::FUOTA_SUCCESS;
    }

    if (no_of_bytes_read_serial != 24 && no_of_bytes_read_serial != 129)
    {
        client.print_and_log("(%s) -> FUOTA Invalid response\n", client.gateway_id);
        client.print_Tx_Rx("(%s) -> FUOTA Invalid response\n", client.gateway_id);
        // this->wait_after_flash(12, this->thread_run); // wait for remaining response to arrive
    }

    /* ================= ERROR CLASSIFICATION ================= */
    // response_length to be used instead of no_of_bytes_read_serial
    const size_t last_index = packet_len - 1;
    const size_t second_last_index = (packet_len >= 2) ? packet_len - 2 : 0;
    bool timeout = (this->fuota_rbuf[2] == 0x09 && packet_len > 0 && this->fuota_rbuf[last_index] == 0x06);

    bool cmd_progress = (this->fuota_rbuf[2] == 0x09 && packet_len > 0 && this->fuota_rbuf[last_index] == 0x07);

    bool subpage_mismatch = (this->fuota_rbuf[2] == 0x0A && packet_len >= 2 && this->fuota_rbuf[second_last_index] == 0x02);

    bool page_mismatch = (this->fuota_rbuf[2] == 0x0A && packet_len >= 2 && this->fuota_rbuf[second_last_index] == 0x03);

    // Temporary storage failure is a special case that can occur due to transient issues with the device's storage subsystem so, retry the same page/subpage without classifying it as a mismatch. This is identified by a specific error code in the response (0x04) while the command indicates a storage issue (0x0A) on 24032026
    // 0x05 as external flash write failed, 0x04 as temporary storage buffer failure (internal flash write failed)
    bool temporary_storage_failure = (this->fuota_rbuf[2] == 0x0A && packet_len >= 2 && (this->fuota_rbuf[second_last_index] == 0x04 || this->fuota_rbuf[second_last_index] == 0x05));

    // Description: 0x06 as page correction  failed due external flash correput, fix exit from fuota state or move to next request in the queue on 16072026
    bool external_flash_error = (this->fuota_rbuf[2] == 0x0A && packet_len >= 2 && this->fuota_rbuf[second_last_index] == 0x06);

    /* ================= JUMP CASES (NO RETRY COUNT) ================= */
    client.print_and_log("(%s) -> FUOTA Response Error Classification: timeout=%d, cmd_progress=%d, page_mismatch=%d, subpage_mismatch = %d, temporary_storage_failure = %d, external_flash_error=%d\n", client.gateway_id, timeout, cmd_progress, page_mismatch, subpage_mismatch, temporary_storage_failure, external_flash_error);

    client.print_Tx_Rx("(%s) -> FUOTA Response Error Classification: timeout=%d, cmd_progress=%d, page_mismatch=%d, subpage_mismatch=%d, temporary_storage_failure=%d, external_flash_error=%d\n", client.gateway_id, timeout, cmd_progress, page_mismatch, subpage_mismatch, temporary_storage_failure, external_flash_error);

    if (external_flash_error)
    {
        // Handle external flash error exit & move to next request in the queue
        client.print_and_log("(%s) -> [EXTERNAL_FLASH_ERROR] Detected external flash error in FUOTA response, exiting current transfer and moving to next request\n", client.gateway_id);
        client.print_Tx_Rx("(%s) -> [EXTERNAL_FLASH_ERROR] Detected external flash error in FUOTA response, exiting current transfer and moving to next request\n", client.gateway_id);
        this->waiting_for_response = false;
        this->stop_retry_context();
        // this->ondemand_fuota_update_status(FuotaProgStatus::EXTERNAL_FLASH_ERROR, 0, this->current_active_request_id.load());
        return FuotaStatus::FUOTA_ABORT;
    }
    // Handle temporary storage failure: retry same page/subpage without last sector read or page/subpage change
    if (temporary_storage_failure)
    {
        if (!this->using_alternate_path)
        {
            this->fuota_imagetf_retry_count++;
            client.print_and_log("(%s) -> [RETRY] Temporary storage failure (primary) retry %d/3\n", client.gateway_id, this->fuota_imagetf_retry_count);
            client.print_Tx_Rx("(%s) -> [RETRY] Temporary storage failure (primary) retry %d/3\n", client.gateway_id, this->fuota_imagetf_retry_count);
            if (this->fuota_imagetf_retry_count < 3)
            {
                memcpy(this->rf_fuota_expected_resp_header, this->temp_expect_buf, this->response_length);
                return FuotaStatus::FUOTA_RETRY;
            }
            else
            {
                client.print_and_log("(%s) -> [RETRY] Primary path exhausted for temporary storage failure, switching to alternate path\n", client.gateway_id);
                client.print_Tx_Rx("(%s) -> [RETRY] Primary path exhausted for temporary storage failure, switching to alternate path\n", client.gateway_id);

                this->using_alternate_path = true;
                this->fuotaimagetf_alternate_count = 0;
                this->device_timeout_retry_count = 0;
                this->device_inprogress_retry_count = 0;
                this->fuota_imagetf_retry_count = 0;
                bool alternate_prepared = this->prepare_alternate_sameroute_retry(&this->image_tf_command[BASE_HDR_LEN], this->image_tf_command[BASE_HDR_LEN + 1]);
                if (!alternate_prepared)
                {
                    client.print_and_log("(%s) -> Alternate sameroute unavailable for image transfer → FUOTA ABORT\n", client.gateway_id);
                    this->waiting_for_response = false;
                    return FuotaStatus::FUOTA_ABORT;
                }
                return FuotaStatus::FUOTA_RETRY;
            }
        }
        else
        {
            this->fuotaimagetf_alternate_count++;
            client.print_and_log("(%s) -> [RETRY] Temporary storage failure (alternate) retry %d/3\n", client.gateway_id, this->fuotaimagetf_alternate_count);
            if (this->fuotaimagetf_alternate_count < 3)
            {
                memcpy(this->rf_fuota_expected_resp_header, this->temp_expect_buf, this->response_length);
                return FuotaStatus::FUOTA_RETRY;
            }
            else
            {
                client.print_and_log("(%s) -> Alternate path exhausted for temporary storage failure → FUOTA ABORT\n", client.gateway_id);
                this->waiting_for_response = false;
                this->stop_retry_context();
                return FuotaStatus::FUOTA_ABORT;
            }
        }
    }

    if (timeout)
    {
        client.print_and_log("(%s) -> Timeout Response:%d\n", client.gateway_id, timeout);
    }
    if (cmd_progress)
    {
        client.print_and_log("(%s) -> Command in progress:%d\n", client.gateway_id, cmd_progress);
        this->wait_after_flash(12, this->thread_run);
    }

    if (page_mismatch)
    {
        client.print_and_log("(%s) -> Page Mis-matched:%d\n", client.gateway_id, page_mismatch);
        LastSectorStatus st = this->rffuota_read_lastsector_page_and_subpage_status();

        if (!st.valid)
        {
            // If the lastsector read triggered a terminal FUOTA abort, propagate abort
            if (this->lastsector_triggered_fuota_abort)
            {
                this->lastsector_triggered_fuota_abort = false;
                return FuotaStatus::FUOTA_ABORT;
            }
            // Treat an invalid lastsector read as a retry without advancing mismatch count
            return FuotaStatus::FUOTA_RETRY;
        }

        this->lastsector_page_mismatch_count++;
        client.print_and_log("(%s) -> [LASTSECTOR_MISMATCH] Consecutive mismatch count: %d/%d\n", client.gateway_id, this->lastsector_page_mismatch_count, MAX_LASTSECTOR_MISMATCHES);

        if (this->lastsector_page_mismatch_count >= MAX_LASTSECTOR_MISMATCHES && (page_count == st.page && subpage_count == st.subpage + 1))
        {
            client.print_and_log("(%s) -> [LASTSECTOR_MISMATCH] Reached %d consecutive page mismatches, aborting FUOTA.\n", client.gateway_id, MAX_LASTSECTOR_MISMATCHES);

            this->ondemand_fuota_update_status(FuotaProgStatus::SUBPAGE_PAGE_MISMATCH, 0, this->current_active_request_id.load());
            return FuotaStatus::FUOTA_LASTSECTOR_PAGE_MISMATCH_ABORT;
        }

        page_count = st.page;
        subpage_count = page_mismatch ? st.subpage + 1 : st.subpage;

        this->fix_page_subpage_and_seek();

        this->fuota_imagetf_retry_count = 0;
        this->fuotaimagetf_alternate_count = 0;

        // ===== DEVICE ERROR SEPARATION (13022026) =====
        // Reset device error counters on page mismatch recovery
        this->device_timeout_retry_count = 0;
        this->device_inprogress_retry_count = 0;
        // =============================================

        return FuotaStatus::FUOTA_JUMP;
    }

    if (subpage_mismatch)
    {
        client.print_and_log("(%s) -> Subpage Mis-matched:%d\n", client.gateway_id, subpage_mismatch);
        LastSectorStatus st = this->rffuota_read_lastsector_page_and_subpage_status();

        if (!st.valid)
        {
            // If the lastsector read triggered a terminal FUOTA abort, propagate abort
            if (this->lastsector_triggered_fuota_abort)
            {
                this->lastsector_triggered_fuota_abort = false;
                return FuotaStatus::FUOTA_ABORT;
            }
            // Treat an invalid lastsector read as a retry without advancing mismatch count
            return FuotaStatus::FUOTA_RETRY;
        }

        this->lastsector_page_mismatch_count++;
        client.print_and_log("(%s) -> [LASTSECTOR_MISMATCH] Consecutive mismatch count: %d/%d\n", client.gateway_id, this->lastsector_page_mismatch_count, MAX_LASTSECTOR_MISMATCHES);

        if (this->lastsector_page_mismatch_count >= MAX_LASTSECTOR_MISMATCHES && (page_count == st.page && subpage_count == st.subpage + 1))
        {
            client.print_and_log("(%s) -> [LASTSECTOR_MISMATCH] Reached %d consecutive subpage mismatches, aborting FUOTA.\n", client.gateway_id, MAX_LASTSECTOR_MISMATCHES);
            this->ondemand_fuota_update_status(FuotaProgStatus::SUBPAGE_PAGE_MISMATCH, 0, this->current_active_request_id.load());
            return FuotaStatus::FUOTA_LASTSECTOR_SUBPAGE_MISMATCH_ABORT;
        }

        if (!st.valid)
            return FuotaStatus::FUOTA_RETRY;

        page_count = st.page;

        if (subpage_count < this->meter_max_sub_page_count)
        {
            subpage_count = st.subpage + 1; // resume at the next subpage after the last confirmed written subpage
        }
        else
        {
            client.print_and_log("(%s) -> Subpage count %d exceeded meter max %d, resetting to 0 and advancing page\n", client.gateway_id, (int)subpage_count, this->meter_max_sub_page_count);
            subpage_count = 0;
            page_count++;
        }

        this->fix_page_subpage_and_seek();

        this->fuota_imagetf_retry_count = 0;
        this->fuotaimagetf_alternate_count = 0;

        // ===== DEVICE ERROR SEPARATION (13022026) =====
        // Reset device error counters on subpage mismatch recovery
        this->device_timeout_retry_count = 0;
        this->device_inprogress_retry_count = 0;
        // =============================================

        return FuotaStatus::FUOTA_JUMP;
    }

    /* ================= RETRY HANDLING ================= */

    /* -------- PRIMARY PATH -------- */
    if (!this->using_alternate_path)
    {
        // ===== DEVICE ERROR SEPARATION (13022026) =====
        // Track 0x06 (timeout) and 0x07 (in-progress) separately
        if (timeout)
        {
            this->device_timeout_retry_count++;
            client.print_and_log("(%s) -> Primary path TIMEOUT retry %d/%d (0x06 error)\n", client.gateway_id, this->device_timeout_retry_count, this->device_timeout_max_retries);

            if (this->device_timeout_retry_count < this->device_timeout_max_retries)
            {
                memcpy(this->rf_fuota_expected_resp_header, this->temp_expect_buf, this->response_length);
                return FuotaStatus::FUOTA_RETRY;
            }
        }
        else if (cmd_progress)
        {
            this->device_inprogress_retry_count++;
            client.print_and_log("(%s) -> Primary path IN-PROGRESS retry %d/%d (0x07 error, waiting 12s)\n", client.gateway_id, this->device_inprogress_retry_count, this->device_inprogress_max_retries);

            if (this->device_inprogress_retry_count < this->device_inprogress_max_retries)
            {
                memcpy(this->rf_fuota_expected_resp_header, this->temp_expect_buf, this->response_length);
                return FuotaStatus::FUOTA_RETRY;
            }
        }
        else
        {
            // Other errors - use legacy counter
            this->fuota_imagetf_retry_count++;
            client.print_and_log("(%s) -> Primary path OTHER error retry %d/3\n", client.gateway_id, this->fuota_imagetf_retry_count);

            if (this->fuota_imagetf_retry_count < 3)
            {
                memcpy(this->rf_fuota_expected_resp_header, this->temp_expect_buf, this->response_length);
                return FuotaStatus::FUOTA_RETRY;
            }
        }

        // ===== COMBINED EXHAUSTION CHECK =====
        // If both timeout and in-progress retries are exhausted, switch to alternate
        if ((timeout && this->device_timeout_retry_count >= this->device_timeout_max_retries) ||
            (cmd_progress && this->device_inprogress_retry_count >= this->device_inprogress_max_retries) ||
            (!timeout && !cmd_progress && this->fuota_imagetf_retry_count >= 3))
        {
            /* Switch to alternate */
            client.print_and_log("(%s) -> Primary path exhausted → switching to alternate path\n", client.gateway_id);

            this->using_alternate_path = true;
            this->fuotaimagetf_alternate_count = 0;

            // Reset device error counters for alternate path
            this->device_timeout_retry_count = 0;
            this->device_inprogress_retry_count = 0;
            this->fuota_imagetf_retry_count = 0;

            // Ensure we rebuild the image transfer header from the new client_tx_buffer
            // rather than reusing a previously restored header.
            this->resume_from_lastleft = false; // 19082026

            bool alternate_prepared = this->prepare_alternate_sameroute_retry(&this->image_tf_command[BASE_HDR_LEN], this->image_tf_command[BASE_HDR_LEN + 1]);
            if (!alternate_prepared)
            {
                // No alternate available (router_count <= 1, no DB matches, etc)
                // Abort image transfer and move to next request
                client.print_and_log("(%s) -> Alternate sameroute unavailable for image transfer → FUOTA ABORT\n", client.gateway_id);
                this->waiting_for_response = false;
                this->resume_from_lastleft = true; // Set flag to resume from last left off point on current FUOTA re-attempt
                return FuotaStatus::FUOTA_ABORT;
            }
            return FuotaStatus::FUOTA_RETRY;
        }
        // =====================================

        // ===== MULTI-GROUP FIX (11022026) =====
        // Got a device response (not poll timeout), reset poll timeout tracking
        this->last_error_was_poll_timeout = false;
        // =======================================
    }

    /* -------- ALTERNATE PATH -------- */
    this->fuotaimagetf_alternate_count++;

    client.print_and_log("(%s) -> Alternate path retry %d/3\n", client.gateway_id, this->fuotaimagetf_alternate_count);

    if (this->fuotaimagetf_alternate_count < 3)
    {
        memcpy(this->rf_fuota_expected_resp_header, this->temp_expect_buf, this->response_length);

        return FuotaStatus::FUOTA_RETRY;
    }

    /* ================= FINAL ABORT ================= */
    client.print_and_log("(%s) -> Alternate path exhausted → FUOTA ABORT\n", client.gateway_id);

    // ===== MULTI-GROUP FIX (11022026) =====
    // Request is aborting (terminal state), clear waiting flag to allow next dequeue
    // If primary retries exhausted due to POLL TIMEOUT ONLY (no device response),
    // gateway will disconnect (handled in fuota_uploading_process max retries check)
    this->waiting_for_response = false;
    // =======================================

    return FuotaStatus::FUOTA_ABORT;
}

/*
 * Fetch and Transfering the file content to the Target device
 * Based on the responses move forward
 */
unsigned int Fuota::fuota_uploading_process()
{
    client.print_and_log("\n========== RF FUOTA IMAGE UPLOAD START ==========\n");

    char txd_time[26]{}, rxd_time[26]{};
    int millisec = 0;

    this->page_count = 0;
    this->subpage_count = 0;
    this->fuota_imagetf_retry_count = 0;

    // ===== MULTI-GROUP FIX (11022026) =====
    // Set flag to indicate we are waiting for device responses during image transfer
    // This prevents handle_fuota_completion() from dequeuing the next request prematurely
    this->waiting_for_response = true;
    // =======================================
    client.print_and_log("(%s) -> [CHECK BEFORE] ExpHdr[0]=%02X Len=%02X\n", client.gateway_id, this->rf_fuota_expected_resp_header[0],
                         this->rf_fuota_expected_resp_header[1]);
    /* ---------- BUILD RX HEADER TEMPLATE ---------- */
    this->FUOTA_Resp_Header_Len = update_fuota_response_buff();
    client.print_and_log("(%s) -> [CHECK AFTER] ExpHdr[0]=%02X Len=%02X\n", client.gateway_id, this->rf_fuota_expected_resp_header[0], this->rf_fuota_expected_resp_header[1]);

    /* ---------- BUILD TX HEADER TEMPLATE ---------- */
    this->FUOTA_Cmd_Header_Len = update_fuota_image_transfer_tx_buff();
    client.print_and_log("(%s) -> FUOTA Command header len: %d, BASE_HDR_LEN: %d\n", client.gateway_id, this->FUOTA_Cmd_Header_Len, this->BASE_HDR_LEN);
    this->BASE_HDR_LEN = this->FUOTA_Cmd_Header_Len;
    millisec = client_get_time(rxd_time);

    client.print_and_log("[HDR] TX Header Len=%d RX Header Len=%d\n", BASE_HDR_LEN, FUOTA_Resp_Header_Len);
    client.print_and_log("Expected Resp: (%s.%03d) ", rxd_time, millisec);

    for (int i = 0; i < this->rf_fuota_expected_resp_header[1] + 1; i++)
        client.print_and_log("%02X", this->rf_fuota_expected_resp_header[i]);

    client.print_and_log("\n");
    memcpy(&this->image_tf_command[BASE_HDR_LEN], this->image_transfer, sizeof(this->image_transfer));

    this->image_tf_command[1] += sizeof(this->image_transfer);

    fseek(this->fouta_read_fd, 0, SEEK_SET);

    /* ========================================================= */
    /* ===================== MAIN LOOP ========================= */
    /* ========================================================= */
    bool need_seek = false; // Flag to track if file pointer needs to be repositioned
    while (page_count < get_max_page_count(this->total_firmwaresize))
    {
        handle_meter_fuota_cancel();
        if (client.Meter_Fuota_flag == 1)
        {
            client.print_and_log(
                "⏹️ [RF FUOTA] 🔄 INTERRUPTING RF FUOTA | Processing CANCEL request at IMAGE TRANSFER for METER FUOTA\n");
            client.during_rfFuota_meterFuota_requestscancelled();
        }

        /* ---------- RESET TX LENGTH ---------- */
        this->image_tf_command[0] = 0x2E;
        this->image_tf_command[1] = BASE_HDR_LEN - 1;

        /* ---------- FILE READ ---------- */
        bool last_subpage = (subpage_count == get_max_sub_page_count(BASE_HDR_LEN) - 1);

        /* If we recovered from a page/subpage mismatch, seek to the correct position */
        if (need_seek)
        {
            client.print_and_log("(%s) -> Seeking to correct file position after mismatch recovery\n", client.gateway_id);
            long sector = this->sector_value;
            long payload = this->get_max_payload_size(this->FUOTA_Cmd_Header_Len);
            long long offset = (long long)page_count * sector + (long long)subpage_count * payload;
            if (fseeko(this->fouta_read_fd, offset, SEEK_SET) != 0)
            {
                client.print_and_log("(%s) -> fseeko failed during loop: %s, offset: %lld\n", client.gateway_id, strerror(errno), offset);
            }
            need_seek = false;
        }
        memset(ffile_rxdata, 0, sizeof(ffile_rxdata));

        payload_len = fread(ffile_rxdata, 1, last_subpage ? get_min_payload_size(BASE_HDR_LEN) : get_max_payload_size(BASE_HDR_LEN), this->fouta_read_fd);

        if (payload_len == 0)
        {
            client.print_and_log("[FILE] EOF reached\n");
            break;
        }
        // client.print_and_log("File pointer address after read: %ld\n", ftello(this->fouta_read_fd));

        client.print_and_log("(%s) -> Read RawPayload: ", client.gateway_id);
        for (int i = 0; i < payload_len; i++)
        {
            client.print_and_log("%02X ", ffile_rxdata[i]);
        }
        client.print_and_log("\n[FILE] Read %d bytes (Page = %d Sub = %d)\n", payload_len, page_count, subpage_count);

        /* ---------- SET PAGE / SUBPAGE ---------- */
        this->image_tf_command[BASE_HDR_LEN + 4] = subpage_count;
        this->image_tf_command[BASE_HDR_LEN + 6] = page_count;
        this->image_tf_command[BASE_HDR_LEN + 5] = page_count >> 8;

        /* ---------- APPEND PAYLOAD ---------- */
        memcpy(&this->image_tf_command[BASE_HDR_LEN + 7], ffile_rxdata, payload_len);
        this->image_tf_command[1] += payload_len;
        this->image_tf_command[BASE_HDR_LEN + 1] = (payload_len + 7);

        /* ---------- CHECKSUM TX ---------- */
        this->image_tf_command[BASE_HDR_LEN + 7 + payload_len] = this->calculate_checksum(&this->image_tf_command[BASE_HDR_LEN], this->image_tf_command[BASE_HDR_LEN + 1]);

        uint16_t total_len =
            2 +                  // start + len
            (BASE_HDR_LEN - 1) + // actual header
            7 +                  // image tf command
            payload_len;         // payload

        // client.print_and_log("this->image_tf_command[1] = %02X,total_len = %02X\n", this->image_tf_command[1], total_len);
        this->image_tf_command[1] = total_len - 1; // LEN excludes start
        // this->image_tf_command[1] += 1;            // include checksum in length//06052026 - correction for length field to include checksum byte
        this->command_length = total_len; // include checksum byte

        client.print_and_log("[CHK] TX checksum = %02X len = %d\n", this->image_tf_command[command_length - 1], command_length);

        /* ---------- BUILD EXPECTED RX ---------- */
        uint16_t exp_rx_len = this->build_image_tf_expected_rx(this->rf_fuota_expected_resp_header, FUOTA_Resp_Header_Len, page_count, subpage_count, last_subpage);

        if (exp_rx_len == 0)
        {
            client.print_and_log("Expected response len invalid\n");
        }
        client.print_and_log("(%s) -> Expected Response for Node: ", client.gateway_id);

        for (int i = 0; i < exp_rx_len; i++)
            client.print_and_log("%02X ", this->rf_fuota_expected_resp_header[i]);

        client.print_and_log("\n");

        /* ================================================= */
        /* ================= SEND + RETRY ================== */
        /* ================================================= */
        this->fuota_imagetf_retry_count = 0;
        int decision = FuotaStatus::FUOTA_INVALID; // Declared decision in outer scope for page advancement check

        // Save the expected response before entering retry loop (for restoration during retries)
        memcpy(this->temp_expect_buf, this->rf_fuota_expected_resp_header, exp_rx_len);

        while (this->fuota_imagetf_retry_count < MAX_FUOTA_RETRIES)
        {
            millisec = this->client_get_time(txd_time);

            int write_ret = write(client.get_client_socket(), this->image_tf_command, command_length);

            client.print_Tx_Rx("(%s) -> Sending image transfer command (attempt %d)\n", client.gateway_id, this->fuota_imagetf_retry_count + 1);

            client.print_and_log("TX(%s)->(%s.%03d) P = %d S = %d LEN = %d RETRY = %d\n", client.gateway_id, txd_time, millisec, page_count, subpage_count, command_length, this->fuota_imagetf_retry_count);

            client.print_and_log("TX(%s) -> [%s.%03d] = ", client.gateway_id, txd_time, millisec);
            client.print_Tx_Rx("(%s) -> TX [%s.%03d] = ", client.gateway_id, txd_time, millisec);

            for (int i = 0; i < write_ret; i++)
            {
                client.print_and_log("%02X ", this->image_tf_command[i]);
                client.print_Tx_Rx("%02X ", this->image_tf_command[i]);
            }

            client.print_and_log("\n");

            if (write_ret < 0)
            {
                client.print_and_log("(%s) -> WriteFailed: %d , (%s)\n", client.gateway_id, errno, strerror(errno));
                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());

                return e_failure;
            }
            struct pollfd pfd{client.get_client_socket(), POLLIN, 0};
            int poll_ret = poll(&pfd, 1, 12000);

            if (poll_ret == 0)
            {
                client.print_and_log("[POLL_TIMEOUT] No response within 12s\n");

                // ===== MULTI-GROUP FIX (11022026) =====
                // Track poll timeout separately from device errors
                this->fuota_poll_timeout_count++;
                this->last_error_was_poll_timeout = true;
                // =======================================

                this->fuota_imagetf_retry_count++;
                continue;
            }

            no_of_bytes_read_serial = read(client.get_client_socket(), this->fuota_rbuf, sizeof(this->fuota_rbuf));

            if (no_of_bytes_read_serial <= 0)
            {
                client.print_and_log("(%s) -> ReadFailed: %d , (%s), Retry = %d\n", client.gateway_id, errno, strerror(errno), this->fuota_imagetf_retry_count);
                client.print_Tx_Rx("(%s) -> ReadFailed: %d , (%s), RETRY = %d\n", client.gateway_id, errno, strerror(errno), this->fuota_imagetf_retry_count);

                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
                this->fuota_imagetf_retry_count++;
                continue;
            }

            millisec = this->client_get_time(rxd_time);
            client.print_and_log("[RX] (%s.%03d) LEN = %d\n", rxd_time, millisec, no_of_bytes_read_serial);
            client.print_and_log("RX(%s -> %s.%03d) = ", client.gateway_id, rxd_time, millisec);

            client.print_Tx_Rx("RX(%s -> %s.%03d) = ", client.gateway_id, rxd_time, millisec);
            for (unsigned int i = 0; i < no_of_bytes_read_serial; i++)
            {
                client.print_and_log("%02X ", this->fuota_rbuf[i]);
                client.print_Tx_Rx("%02X ", this->fuota_rbuf[i]);
            }

            client.print_and_log("\n");
            this->response_length = this->rf_fuota_expected_resp_header[1] + 1;

            /*
             * Going for response validation & retry
             * IMPORTANT: handle_fuota_post_read distinguishes between:
             *   - Device timeout response (0x06 in error code position)
             *   - Device command in progress (0x07 in error code position)
             *   - Other errors
             * These are tracked separately from poll timeouts
             */

            decision = this->handle_fuota_post_read(no_of_bytes_read_serial);

            if (decision == FuotaStatus::FUOTA_SUCCESS)
            {
                break;
            }

            if (decision == FuotaStatus::FUOTA_RETRY)
            {
                continue;
            }

            if (decision == FuotaStatus::FUOTA_JUMP)
            {
                // page/subpage already fixed in fix_page_subpage_and_seek()
                // Flag that file pointer needs to be repositioned on next loop iteration
                need_seek = true;
                break;
            }

            if (decision == FuotaStatus::FUOTA_INVALID)
            {
                // wait for actual response
                this->wait_after_flash(12, thread_run);
                continue;
            }
            // break; /*commented on 17022026*/

            if (decision == FuotaStatus::FUOTA_LASTSECTOR_PAGE_MISMATCH_ABORT || decision == FuotaStatus::FUOTA_LASTSECTOR_SUBPAGE_MISMATCH_ABORT)
            {
                client.print_and_log("(%s) -> Last-sector mismatch abort completed after database status update\n", client.gateway_id);

                // **CRITICAL**: Clear waiting_for_response before calling handle_fuota_completion()
                // Otherwise FSM protection guard will prevent dequeuing next request
                this->waiting_for_response = false; // 30052026

                client.print_and_log("(%s) -> [ABORT] Cleared waiting_for_response before handle_fuota_completion()\n", client.gateway_id);
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion();
                return e_success_1;
            }

            if (decision == FuotaStatus::FUOTA_ABORT)
            {
                client.print_and_log("(%s) -> [ABORT] FUOTA_ABORT detected, clearing waiting_for_response..\n", client.gateway_id);

                // **CRITICAL**: Clear waiting_for_response before calling handle_fuota_completion()
                this->waiting_for_response = false;
                this->ondemand_fuota_update_status(FuotaProgStatus::RE_ENQUEUE_REQUEST, 6, this->current_active_request_id.load());
                client.print_and_log("(%s) -> [ABORT] Invoking handle_fuota_completion() to dequeue next request\n", client.gateway_id);
                this->stop_retry_context();
                this->requeue_current_fuota_request_for_retry();
                this->handle_fuota_completion();
                return e_success_1;
            }
            if (decision == FuotaStatus::FUOTA_EXIT)
            {
                client.print_and_log("(%s) -> Invalid state from post-read handler\n", client.gateway_id);
                client.print_Tx_Rx("(%s) -> Invalid state from post-read handler\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
                client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
                client.gatewayStatus = Status::DISCONNECTED;
                return e_failure;
            }
        }

        if (this->fuota_imagetf_retry_count == MAX_FUOTA_RETRIES)
        {
            client.print_and_log("[ABORT] Max retries reached:%d\n", this->fuota_imagetf_retry_count);
            int length = this->rf_fuota_expected_resp_header[1] + 1;
            client.print_and_log("(%s) -> Expected Header RAW: ", client.gateway_id);
            for (int i = 0; i < length; i++)
            {
                printf("%02X ", this->rf_fuota_expected_resp_header[i]);
            }
            printf("\n");

            // No Alternate route check immediate exit from fuota state
            if (this->resume_fuota_flag)
            {
                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
            }
            else
            {
                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
            }
            // ===== MULTI-GROUP FIX (11022026) =====
            // CRITICAL: Distinguish between POLL TIMEOUT ONLY vs DEVICE ERRORS
            // If primary 3 retries exhausted due to POLL TIMEOUT ONLY (no device response),
            // gateway is unreachable → DISCONNECT
            // If device responded with errors (0x06, 0x07, mismatch) → check queue, maybe unsilence

            if (this->last_error_was_poll_timeout == true)
            {
                // Poll timeout only - no device response at all
                client.print_and_log("(%s) -> [POLL_TIMEOUT ONLY] Primary 3 retries exhausted with no device response → GATEWAY DISCONNECT\n", client.gateway_id);
                this->waiting_for_response = false;
                client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
                client.gatewayStatus = Status::DISCONNECTED;
                return e_failure;
            }
            else
            {
                // Device responded with errors - can attempt recovery
                client.print_and_log("(%s) -> [DEVICE ERROR] Primary 3 retries exhausted with device errors → check queue/unsilence\n", client.gateway_id);
                this->waiting_for_response = false;

                // Check queue and decide next action
                {
                    std::lock_guard<std::mutex> qlock(client.queue_mutex);
                    if (client.RF_ONDEMANDQUEUE.empty())
                    {
                        // Queue empty → go to NETWORK_UNSILENCE for cleanup
                        client.print_and_log("(%s) -> Queue empty after max retries → NETWORK_UNSILENCE\n", client.gateway_id);
                        this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
                        this->cansend_fuota_next_command();
                        return e_success_1;
                    }
                    else
                    {
                        // Queue not empty → let handle_fuota_completion dequeue next
                        client.print_and_log("(%s) -> Queue not empty after max retries → deferring to completion handler\n", client.gateway_id);
                        this->waiting_for_response = false;
                        this->stop_retry_context();
                        this->handle_fuota_completion();
                        return e_success_1;
                    }
                }
            }
            // =======================================
        }

        /* ---------- ADVANCE PAGE / SUBPAGE ---------- */
        /* NOTE: When decision == FUOTA_JUMP, page/subpage have already been fixed by fix_page_subpage_and_seek() */
        /* We must NOT increment them again, as they are already set to the correct values for the next iteration */
        if (this->fuota_imagetf_retry_count < MAX_FUOTA_RETRIES && decision != FuotaStatus::FUOTA_JUMP)
        {
            client.print_and_log("(%s) -> Advancing page/subpage for next transfer of lastpage status %d\n", client.gateway_id, last_subpage);

            if (!last_subpage)
                subpage_count++;
            else
            {
                subpage_count = 0;
                page_count++;
            }
            client.print_and_log("[PAGE] Next Page = %d Sub = %d\n", page_count, subpage_count);
        }
    }

    client.print_and_log("\n========== RF FUOTA IMAGE UPLOAD COMPLETED ==========\n");
    client.print_and_log("(%s) -> Fuota next state: ", client.gateway_id, this->ondemand_fuota_state);
    if (this->ondemand_fuota_state == FUOTA_STATE::FW_IMAGE_TRANSFER)
    {
        if (this->fuota_retry_count != 0)
            this->fuota_retry_count = 0;
        cntx.retry_count = 0;
        this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER;
    }

    // ===== MULTI-GROUP FIX (11022026) =====
    // IMPORTANT: DO NOT clear waiting_for_response yet!
    // Image transfer is complete, but FSM continues through multiple states:
    // FW_IMAGE_ENDOF_PAGE_TRANSFER -> CRC -> ACTIVATE -> READ_VERSION -> NETWORK_UNSILENCE
    // waiting_for_response stays TRUE throughout to prevent premature dequeue
    // Only clear when reaching terminal state (ROLLBACK or completion handler)
    // =======================================

    // return e_success_1;

    return this->prepare_and_get_the_endof_image_transfer();
}
uint16_t Fuota::build_image_tf_expected_rx(uint8_t *exp, uint16_t base_hdr_len, uint16_t page, uint8_t subpage, bool last_subpage)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    uint16_t idx = 0;
    if (exp == nullptr)
    {
        client.print_and_log("(%s) -> rf_fuota_expected_resp_header null\n", client.gateway_id);
    }
    if (base_hdr_len > 0)
    {
        client.print_and_log("(%s) -> base_hdr_len not null\n", client.gateway_id);
    }
    client.print_and_log("(%s) -> received P:%d, SP:%d, LP:%d\n", client.gateway_id, page, subpage, last_subpage);

    /* ---------- Mesh header (NO checksum) ---------- */
    exp[idx++] = 0x2E;
    exp[idx++] = 0x00; // LEN placeholder
    exp[idx++] = 0x0A; // Response type

    memcpy(&exp[idx], this->rf_fuota_expected_resp_header + 3, base_hdr_len - 3);
    idx += (base_hdr_len - 3);

    client.print_and_log("index: %02X, exp[idx]: %02X\n", idx, exp[idx]);
    uint16_t dlms_start = idx; // <-- CRITICAL

    /* ---------- DLMS Image TF response ---------- */
    exp[idx++] = 0x2D;
    exp[idx++] = 0x08;
    exp[idx++] = 0x07;
    exp[idx++] = 0x01;
    exp[idx++] = subpage;
    exp[idx++] = page >> 8;
    exp[idx++] = page & 0xFF;
    client.print_and_log("page: %02X, subpage: %02X, last_subpage:%02X\n", page, subpage, last_subpage);
    exp[idx++] = last_subpage ? 0x00 : 0x01;
    client.print_and_log("page: %02X, subpage: %02X, last_subpage:%02X\n", page, subpage, last_subpage);

    /* ---------- Final length ---------- */
    exp[1] = (idx - 2) + 1;

    /* ---------- CHECKSUM ONLY OVER DLMS ---------- */
    {
        uint16_t len_for_checksum = static_cast<uint16_t>(idx - dlms_start);
        exp[idx++] = calculate_checksum(&exp[dlms_start], len_for_checksum);
    }
    exp[1] = 0x17;
    return idx;
}

#if defined(__FUOTA_CPP__)

/**
 * Fetch meter list from existing DB API which populates a pan_list_ptr with
gate_node->meter_list(vector<meter_vital_info *>)
*We copy entries into a vector<meter_vital_info> and free original pointers and
*the temporary pan_list_ptr to avoid leaks.
*/

bool Fuota::fetch_and_copy_meter_list_from_db(std::vector<meter_vital_info> &out_meters)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    // Create temporary Fuota to getr DB API
    Fuota *pan_list_ptr = this;
    if (!pan_list_ptr)
    {
        client.print_and_log("(%s) -> fetch_and_copy_meter_list_from_db: new Fuota failed\n", client.gateway_id);
        return false;
    }

    // call existing DB function that populates pan_list_ptr->gate_node->meter_list
    if (client.get_the_gateway_undernodes_details_for_fuota((char *)client_query_buffer, (unsigned char *)client.gateway_id, pan_list_ptr) != e_success_0)
    {
        client.print_and_log("(%s) -> DB call failed inside fetch_and_copy_meter_list_from_db\n", client.gateway_id);
        // If DB call failed, clean up any meter pointers that may have been allocated
        if (pan_list_ptr->gate_node && pan_list_ptr->gate_node->meter_list)
        {
            // Do not delete pan_list_ptr itself (it's 'this'). Only clear the vector pointers
            for (auto p : *(pan_list_ptr->gate_node->meter_list))
            {
                if (p)
                    delete p;
            }
            pan_list_ptr->gate_node->meter_list->clear();
        }
        return false;
    }

    // If DB filled the meter_list, copy them into out_meters and free originals
    if (!pan_list_ptr->gate_node || !pan_list_ptr->gate_node->meter_list)
    {
        client.print_and_log("(%s) -> No meter list returned by DB for DCU: %s\n", client.gateway_id, client.gateway_id);
        return false;
    }

    for (auto pnode : *(pan_list_ptr->gate_node->meter_list))
    {
        if (!pnode)
            continue;

        // Copy struct contents to local vector (value copy)
        meter_vital_info local;
        memset(&local, 0, sizeof(local));
        memcpy(&local, pnode, sizeof(meter_vital_info)); // shallow copy; ensure struct has POD fields
        out_meters.push_back(local);

        // keep original DB-allocated pointer ownership intact; do not delete here
    }

    client.print_and_log("(%s) -> Fetched and copied %zu meter entries from DB\n", client.gateway_id, out_meters.size());
    return true;
}

/**
 * Build gateway_route_info from vector<meter_vital_info>.
 * Allocates route_entry objects, stores pointers in this->gateway_route_info.
 * Caller must call freegateway_route_info() to release memory.
 */
bool Fuota::build_gateway_route_info_from_meters(const std::vector<meter_vital_info> &meters)
{
    // free previous if any
    // if (this->gateway_route_info)
    // {
    //     this->free_gateway_route_info();
    // }
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    this->gateway_route_info = new std::vector<route_entry *>();
    if (!this->gateway_route_info)
    {
        client.print_and_log("(%s) -> Failed to allocate gateway_route_info vector\n", client.gateway_id);
        return false;
    }

    for (const auto &m : meters)
    {
        route_entry *entry = new (std::nothrow) route_entry();
        if (!entry)
        {
            client.print_and_log("(%s) -> Failed to allocate route_entry for meter\n", client.gateway_id);
            // cleanup already created entries
            this->free_gateway_route_info();
            return false;
        }
        memset(entry, 0, sizeof(route_entry));
        entry->hop_count = m.hop_count;
        memcpy(entry->target_mac, m.meter_mac_address, 8);
        // copy route path up to hop_count*4 bytes, ensure bounds
        if (m.hop_count > 0)
        {
            int bytes = m.hop_count * 4;
            if (bytes > (int)sizeof(entry->route_path))
                bytes = sizeof(entry->route_path);
            memcpy(entry->route_path, m.route_path, bytes);
        }
        this->gateway_route_info->push_back(entry);
    }

    client.print_and_log("(%s) -> Built gateway_route_info with %zu entries\n", client.gateway_id, this->gateway_route_info->size());
    return true;
}

/**
 * Free the gateway_route_info vector and its route_entry allocations.
 */
void Fuota::free_gateway_route_info()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    if (!this->gateway_route_info)
        return;
    for (auto e : *(this->gateway_route_info))
    {
        delete e;
    }
    delete this->gateway_route_info;
    this->gateway_route_info = nullptr;
}

/**
 * Identify leaf nodes (not referenced as a hop by any other node).
 * Input: meters (value copies). Return: vector of indices into meters that are leafs.
 */
std::vector<size_t> Fuota::detect_leaf_nodes(const std::vector<meter_vital_info> &meters)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    std::vector<size_t> leaf_indices;
    const size_t n = meters.size();

    for (size_t i = 0; i < n; ++i)
    {
        const auto &node = meters[i];
        bool is_used_as_hop = false;

        unsigned char *node_last4 = (unsigned char *)node.meter_mac_address + 4;

        for (size_t j = 0; j < n; ++j)
        {
            if (i == j)
                continue;
            const auto &other = meters[j];
            int route_len = other.hop_count * 4;
            for (int k = 0; k < route_len; k += 4)
            {
                if (memcmp(node_last4, other.route_path + k, 4) == 0)
                {
                    is_used_as_hop = true;
                    break;
                }
            }
            if (is_used_as_hop)
                break;
        }

        if (!is_used_as_hop)
        {
            leaf_indices.push_back(i);
        }
    }

    client.print_and_log("(%s) -> Detected %zu leaf nodes\n", client.gateway_id, leaf_indices.size());
    return leaf_indices;
}

/**
 * Filter leaf indices to exclude the on-demand (target) MAC.
 * NOTE: Updated logic - If the on-demand node is an end node (leaf), it should be silenced too.
 *       Only exclude if it's a relay/intermediate node, not an end node.
 */
std::vector<size_t> Fuota::filter_out_on_demand(const std::vector<size_t> &leaf_indices, const std::vector<meter_vital_info> &meters, const unsigned char *ondemand_mac)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    std::vector<size_t> filtered;
    for (auto idx : leaf_indices)
    {

        if (memcmp(meters[idx].meter_mac_address, ondemand_mac, 8) != 0)
        {
            filtered.push_back(idx);
        }
        else
        {
            client.print_and_log("Skipping on-demand node from leaf list: %s\n", Utility::mac_to_string(ondemand_mac).c_str());
        }

        // Include all leaf nodes, even if they are the on-demand target (end nodes should be silenced)
        // filtered.push_back(idx);
    }
    client.print_and_log("Filtered leaf nodes count (including on-demand if end node): %zu\n", filtered.size());
    return filtered;
}

/**
 * Helper function to get the correct route for a target node
 * Looks up from gateway_route_info database, with fallback to client.hop_count
 * Used by all FUOTA data query functions to ensure correct routing after silence/unsilence operations
 * @param target_mac: 8-byte target MAC address
 * @param out_route: output router_path_t struct to be populated
 */
void Fuota::get_target_node_route(unsigned char *target_mac, router_path_t *out_route)
{
    if (!out_route)
    {
        client.print_and_log("(%s) -> get_target_node_route: out_route is null\n", client.gateway_id);
        return;
    }

    if (!target_mac)
    {
        client.print_and_log("(%s) -> get_target_node_route: target_mac is null\n", client.gateway_id);
        memset(out_route, 0, sizeof(router_path_t));
        return;
    }

    memset(out_route, 0, sizeof(router_path_t));
    std::vector<route_entry *> *route_info_ptr = this->gateway_route_info;
    client.print_and_log("(%s) -> check routeinfo is empty or not:%d\n", client.gateway_id, route_info_ptr ? 0 : 1);

    auto route_matches_active_target = [&](const unsigned char *mac) -> bool
    {
        if (!mac)
            return false;
        if (memcmp(mac, this->ondemand_mac_addr, 8) == 0)
            return true;
        if (memcmp(mac, this->current_fuota_target_mac, 8) == 0)
            return true;
        return false;
    };

    if (!route_info_ptr || route_info_ptr->empty())
    {
        client.print_and_log("(%s) -> [ROUTE_LOOKUP] gateway_route_info is empty, using resume state only\n", client.gateway_id);
    }

    // Try to get the correct route from database for the actual target node.
    if (route_info_ptr && !route_info_ptr->empty())
    {
        for (auto &entry_ptr : *route_info_ptr)
        {
            if (!entry_ptr)
                continue;

            if (memcmp(entry_ptr->target_mac, target_mac, 8) == 0)
            {
                client.print_and_log("(%s) -> [ROUTE_LOOKUP] Found target MAC in DB: ", client.gateway_id);
                for (int i = 0; i < 8; ++i)
                    client.print_and_log("%02X ", entry_ptr->target_mac[i]);
                client.print_and_log("\n");
                client.print_and_log("(%s) -> [ROUTE_LOOKUP] Hop count from DB: %d\n", client.gateway_id, entry_ptr->hop_count);

                if (entry_ptr->hop_count > 0 && entry_ptr->hop_count <= MAX_ROUTE_HOPS)
                {
                    out_route->hop_count = entry_ptr->hop_count;
                    for (int i = 0; i < entry_ptr->hop_count && i < MAX_ROUTE_HOPS; ++i)
                    {
                        memcpy(out_route->paths[i], &entry_ptr->route_path[i * 4], 4);
                    }
                    client.print_and_log("(%s) -> [ROUTE_LOOKUP] Found target route in DB: hop_count=%d\n", client.gateway_id, out_route->hop_count);
                    return;
                }

                client.print_and_log("(%s) -> [ROUTE_LOOKUP] DB entry had invalid hop count %u, skipping\n", client.gateway_id, entry_ptr->hop_count);
            }
        }
    }

    /* need to confirm 24072026*/
    // router_path_t *resume_route = reinterpret_cast<router_path_t *>(this->current_fuota_route);
    // if (route_matches_active_target(target_mac) && has_valid_route(resume_route))
    // {
    //     memcpy(out_route, resume_route, sizeof(router_path_t));
    //     client.print_and_log("(%s) -> [ROUTE_LOOKUP] Using persisted current_fuota_route fallback for active target (hop_count=%u)\n",
    //                          client.gateway_id, out_route->hop_count);
    //     return;
    // }

    // Fallback to the persisted router_path member from resume JSON when it matches the active target.
    if (route_matches_active_target(target_mac) && this->router_path.hop_count > 0 && this->router_path.hop_count <= MAX_ROUTE_HOPS)
    {
        bool has_nonzero_bytes = false;
        for (int i = 0; i < this->router_path.hop_count && i < MAX_ROUTE_HOPS; ++i)
        {
            const unsigned char *p = &this->router_path.paths[i * 4];
            if (p[0] != 0x00 || p[1] != 0x00 || p[2] != 0x00 || p[3] != 0x00)
            {
                has_nonzero_bytes = true;
                break;
            }
        }

        if (has_nonzero_bytes)
        {
            out_route->hop_count = this->router_path.hop_count;
            for (int i = 0; i < this->router_path.hop_count && i < MAX_ROUTE_HOPS; ++i)
            {
                memcpy(out_route->paths[i], &this->router_path.paths[i * 4], 4);
            }
            client.print_and_log("(%s) -> [ROUTE_LOOKUP] Using restored router_path fallback for active target (hop_count=%u)\n",
                                 client.gateway_id, out_route->hop_count);
            return;
        }
    }

    // If DB lookup failed and restored route was not usable, attempt a route build from stored meter routing details.
    if (!out_route->hop_count && route_info_ptr && !route_info_ptr->empty())
    {
        client.print_and_log("(%s) -> [ROUTE_LOOKUP] DB route not found; attempting compute_router_path fallback\n", client.gateway_id);
        router_path_t computed_route;
        memset(&computed_route, 0, sizeof(computed_route));
        if (this->compute_router_path(target_mac, &computed_route) && computed_route.hop_count > 0)
        {
            memcpy(out_route, &computed_route, sizeof(router_path_t));
            client.print_and_log("(%s) -> [ROUTE_LOOKUP] Computed fallback route (hop_count=%u)\n", client.gateway_id, out_route->hop_count);
            return;
        }
    }

    // Final fallback: use a zero-hop route for gateway/self or a leaf-style route otherwise.
    if (memcmp(target_mac, client.gateway_id, 8) == 0)
    {
        out_route->hop_count = 0;
        client.print_and_log("(%s) -> [ROUTE_LOOKUP] Fallback: target is gateway/self, hop_count=0\n", client.gateway_id);
    }
    else
    {
        out_route->hop_count = 0; // default invalid value
        client.print_and_log("(%s) -> [ROUTE_LOOKUP] Fallback: target node as leaf node\n", client.gateway_id);
    }
}

#if 0
void Fuota::get_target_node_route(unsigned char *target_mac, router_path_t *out_route)
{
    if (!out_route)
    {
        client.print_and_log("(%s) -> get_target_node_route: out_route is null\n", client.gateway_id);
        return;
    }

    memset(out_route, 0, sizeof(router_path_t));
    client.print_and_log("(%s) -> check routeinfo is empty or not:%d\n", client.gateway_id, this->gateway_route_info ? 0 : 1);

    // Try to get the correct route from database for the actual target node
    if (this->gateway_route_info && !this->gateway_route_info->empty())
    {
        for (auto &entry : *(this->gateway_route_info))
        {
            if (memcmp(entry->target_mac, target_mac, 8) == 0)
            {
                client.print_and_log("(%s) -> [ROUTE_LOOKUP] Found target MAC in DB: ", client.gateway_id);
                for (int i = 0; i < 8; ++i)
                    client.print_and_log("%02X ", entry->target_mac[i]);
                client.print_and_log("\n");
                client.print_and_log("(%s) -> [ROUTE_LOOKUP] Hop count from DB: %d\n", client.gateway_id, entry->hop_count);

                out_route->hop_count = entry->hop_count;
                for (int i = 0; i < entry->hop_count && i < MAX_ROUTE_HOPS; ++i)
                {
                    memcpy(out_route->paths[i], &entry->route_path[i * 4], 4);
                }
                client.print_and_log("(%s) -> [ROUTE_LOOKUP] Found target route in DB: hop_count=%d\n", client.gateway_id, out_route->hop_count);
                return;
            }
        }
    }

    // Fallback: use client.hop_count if no DB route found
    // Fallback: only set hop_count=0 if target_mac is gateway (self), else extract from request
    if (memcmp(target_mac, client.gateway_id, 8) == 0)
    {
        out_route->hop_count = 0;
        client.print_and_log("(%s) -> [ROUTE_LOOKUP] Fallback: target is gateway/self, hop_count=0\n", client.gateway_id);
    }
    else
    {
        out_route->hop_count = 0; // default invalid value
        client.print_and_log("(%s) -> [ROUTE_LOOKUP] Fallback: target node as leaf node\n", client.gateway_id);
    }
}
#endif

bool Fuota::compute_router_path(unsigned char *target_mac, router_path_t *out_path)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (!this->gateway_route_info || this->gateway_route_info->empty())
    {
        client.print_and_log("(%s) = gateway_route_info is empty!\n", client.gateway_id);
        return false;
    }

    client.print_and_log("(%s) -> gateway_route_info size: %zu\n", client.gateway_id, this->gateway_route_info->size());
    for (auto &entry : *(this->gateway_route_info))
    {
        client.print_and_log("Route to MAC: ");
        for (int i = 0; i < 8; ++i)
            client.print_and_log("%02X ", entry->target_mac[i]);
        client.print_and_log(" | Hop Count: %d\n", (int)entry->hop_count);
    }

    for (auto &entry : *(this->gateway_route_info))
    {
        client.print_and_log("Checking route entry: ");
        for (int i = 0; i < 8; ++i)
            client.print_and_log("%02X ", entry->target_mac[i]);
        client.print_and_log("\t");

        client.print_and_log("Comparing to target_mac: ");
        for (int i = 0; i < 8; ++i)
            client.print_and_log("%02X ", target_mac[i]);
        client.print_and_log("\n\n");

        // Try full 8-byte comparison (if entry.target_mac is 8 bytes)
        if (memcmp(entry->target_mac, target_mac, 8) == 0)
        {
            client.print_and_log("(%s) -> Comparision done try to silence the node: %d\n", client.gateway_id, (int)entry->hop_count);
            // int hop_bytes = entry->hop_count * 4;
            for (int i = 0; i < entry->hop_count; i++)
            {
                memcpy(out_path->paths[i], &entry->route_path[i * 4], 4);
            }
            // client.print_and_log("(%s) -> Selected path out: ", client.gateway_id);
            for (int i = 0; i < out_path->hop_count; i++)
            {
                client.print_and_log("%02X %02X %02X %02X ", out_path->paths[i][0], out_path->paths[i][1], out_path->paths[i][2], out_path->paths[i][3]);
            }
            client.print_and_log("\n");
            out_path->hop_count = entry->hop_count;
            return true;
        }
    }

    client.print_and_log("(%s) = Route not found for MAC: ", client.gateway_id);
    for (int i = 0; i < 8; ++i)
        client.print_and_log("%02X ", target_mac[i]);
    client.print_and_log("\n");

    return false;
}

/**
 * Per-leaf operation:
 *  - set current target mac
 *  - compute router path into current_fuota_route
 *  - set use_alternate_fuota_route, call execute_fuotasequence()
 * Returns true if FUOTA ENABLE succeeded for this leaf.
 */
bool Fuota::send_fuota_enable_to_leaf(const meter_vital_info &leaf)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    // copy mac into current target
    memcpy(this->current_fuota_target_mac, leaf.meter_mac_address, 8);

    // compute router path (uses this->gateway_route_info internally)
    router_path_t tmp_route;
    memset(&tmp_route, 0, sizeof(tmp_route));

    if (!this->compute_router_path(this->current_fuota_target_mac, &tmp_route))
    {
        client.print_and_log("Route not found for leaf node: %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        return false;
    }

    // copy computed route into current_fuota_route for downstream functions that expect it
    memset(this->current_fuota_route, 0, sizeof(*((router_path_t *)this->current_fuota_route))); // ensure zeroing
    for (int i = 0; i < tmp_route.hop_count && i < MAX_ROUTE_HOPS; ++i)
    {
        memcpy(((router_path_t *)this->current_fuota_route)->paths[i], tmp_route.paths[i], 4);
    }
    ((router_path_t *)this->current_fuota_route)->hop_count = tmp_route.hop_count;

    // Perform one primary route execution. The internal wait loop handles
    // poll-timeout/device-timeout/in-progress/invalid-response retry behavior.
    bool success = false;
    int attempt_ret = e_failure;

    this->use_alternate_fuota_route = false;
    client.print_and_log("(%s) -> Attempting network silence for leaf node %s using primary route\n", client.gateway_id, Utility::mac_to_string(leaf.meter_mac_address).c_str());
    attempt_ret = this->execute_fuotasequence_to_silence_network();
    if (attempt_ret == e_success_1)
    {
        success = true;
    }
    else if (((router_path_t *)this->current_fuota_route)->hop_count > 1 && this->alternate_hop_count > 1)
    {
        client.print_and_log("(%s) -> Primary silence failed for leaf node %s, trying alternate route\n", client.gateway_id, Utility::mac_to_string(leaf.meter_mac_address).c_str());
        this->use_alternate_fuota_route = true;
        attempt_ret = this->execute_fuotasequence_to_silence_network();
        if (attempt_ret == e_success_1)
        {
            success = true;
        }
    }

    if (!success)
    {
        client.print_and_log("FUOTA ENABLE failed for leaf node: %s after primary and alternate execution\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        client.insert_fuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)leaf.meter_mac_address, /*leaf.meter_serial_number,*/ (unsigned char *)client.gateway_id, 0, leaf.hop_count);
    }
    else
    {
        client.print_and_log("FUOTA ENABLE succeeded for leaf node: %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        client.insert_fuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)leaf.meter_mac_address, /*leaf.meter_serial_number,*/ (unsigned char *)client.gateway_id, 1, leaf.hop_count);
    }

    // restore flag
    this->use_alternate_fuota_route = false;
    return success;
}

// ---------- Refactored sequence function --------------- //

int Fuota::process_rffuota_enable_sequence_refactored(unsigned char *ondemand_mac)
{
    std::string readable_mac = Utility::mac_to_string(ondemand_mac);
    client.print_and_log("\n(%s) -> Fuota: MultiHop RF FUOTA ENABLE (refactored)\n", client.gateway_id);
    client.print_and_log("(%s) -> On-demand FUOTA TargetMAC For Silence: %s\n", client.gateway_id, readable_mac.c_str());

    // 1) Fetch and copy meters from DB
    std::vector<meter_vital_info> meters;
    if (!this->fetch_and_copy_meter_list_from_db(meters))
    {
        client.print_and_log("(%s) -> Failed to fetch meter list from DB\n", client.gateway_id);
        return e_failure;
    }
    if (meters.empty())
    {
        client.print_and_log("(%s) -> PAN not found or meter list is empty for DCU: %s\n", client.gateway_id, client.gateway_id);
        return e_failure;
    }

    // 2) Build gateway route info (allocates this->gateway_route_info)
    if (!this->build_gateway_route_info_from_meters(meters))
    {
        client.print_and_log("(%s) -> Failed to build gateway_route_info\n", client.gateway_id);
        return e_failure;
    }

    // 3) Detect leaf nodes
    auto leaf_indices = this->detect_leaf_nodes(meters);

    // 4) Filter out on-demand target MAC (don't treat it as leaf)
    auto filtered_leaf_indices = this->filter_out_on_demand(leaf_indices, meters, ondemand_mac);

    // 5) Send FUOTA ENABLE to each filtered leaf
    for (auto idx : filtered_leaf_indices)
    {
        const auto &leaf = meters[idx];

        /* need to track gateway status */
        if (client.gatewayStatus == Status::DISCONNECTED)
        {
            client.print_and_log("(%s) -> Gateway already disconnected, aborting remaining targets\n", client.gateway_id);
            return e_failure;
        }

        // attempt per-leaf operation (this will compute route and call execute_fuotasequence)
        bool res = this->send_fuota_enable_to_leaf(leaf);

        // On success, you can optionally update silenced_nodes_for_fuota table here:
        if (res)
        {
            // Insert into DB table silenced_nodes_for_fuota: meter_serial_number,gateway_id,meter_mac_address,hop_count

            client.print_and_log("Update silenced_nodes_for_fuota for %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        }
        else
        {
            client.print_and_log("(%s) -> Leaf FUOTA enable failed for %s (will continue with next leaf)\n", client.gateway_id, Utility::mac_to_string(leaf.meter_mac_address).c_str());
        }
    }

    client.print_and_log("\n(%s) = RF FUOTA enable sequence (refactored) completed successfully\n", client.gateway_id);

    // 6) After finishing leaf enabling, prepare to transfer image to on-demand node
    client.print_and_log("\n(%s) -> Starting FUOTA imagetransfer state of on-demand node: %s\n", client.gateway_id, readable_mac.c_str());
    this->ondemand_fuota_state = FUOTA_STATE::PARENT_READ_TARGET_NODE;
    int retval = this->cansend_fuota_next_command(); // added on 05012026 for immediate start
    if (retval == -1)
    {
        client.print_and_log("(%s) -> Failed to start FUOTA image transfer for on-demand node: %s\n", client.gateway_id, readable_mac.c_str());
        return e_failure;
    }
    return e_success_1;
}

/*
 * For Pending re-queued requests, we need to silence the entire network including the target node. This function handles that scenario.
 */
int Fuota::process_rffuota_entire_network_silencesequence(unsigned char *ondemand_mac)
{
    std::string readable_mac = Utility::mac_to_string(ondemand_mac);
    client.print_and_log("(%s) -> Upon resume entire network silence include targetnode %s\n", client.gateway_id, readable_mac.c_str());

    // 1) Fetch and copy meters from DB
    std::vector<meter_vital_info> meters;
    if (!this->fetch_and_copy_meter_list_from_db(meters))
    {
        client.print_and_log("(%s) -> Failed to fetch meter list from DB\n", client.gateway_id);
        return e_failure;
    }
    if (meters.empty())
    {
        client.print_and_log("(%s) -> PAN not found or meter list is empty for DCU: %s\n", client.gateway_id, client.gateway_id);
        return e_failure;
    }

    // 2) Build gateway route info (allocates this->gateway_route_info)
    if (!this->build_gateway_route_info_from_meters(meters))
    {
        client.print_and_log("(%s) -> Failed to build gateway_route_info\n", client.gateway_id);
        return e_failure;
    }

    // 3) Detect leaf nodes
    auto leaf_indices = this->detect_leaf_nodes(meters);

    // 4) Filter out on-demand target MAC (don't treat it as leaf)
    // auto filtered_leaf_indices = this->filter_out_on_demand(leaf_indices, meters, ondemand_mac);

    // 5) Send FUOTA ENABLE to each filtered leaf include on-demand node as well for entire network silence
    for (auto idx : leaf_indices)
    {
        const auto &leaf = meters[idx];

        /* need to track gateway status */
        if (client.gatewayStatus == Status::DISCONNECTED)
        {
            client.print_and_log("(%s) -> Gateway already disconnected, aborting remaining targets\n", client.gateway_id);
            return e_failure;
        }

        // attempt per-leaf operation (this will compute route and call execute_fuotasequence)
        bool res = this->send_fuota_enable_to_leaf(leaf);

        // On success, you can optionally update silenced_nodes_for_fuota table here:
        if (res)
        {
            // Insert into DB table silenced_nodes_for_fuota: meter_serial_number,gateway_id,meter_mac_address,hop_count
            client.print_and_log("Update silenced_nodes_for_fuota for %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        }
        else
        {
            client.print_and_log("(%s) -> Leaf FUOTA enable failed for %s (will continue with next leaf)\n", client.gateway_id, Utility::mac_to_string(leaf.meter_mac_address).c_str());
        }
    }

    client.print_and_log("\n(%s) = RF FUOTA entire network silence sequence completed successfully\n", client.gateway_id);

    // 6) After finishing leaf enabling, prepare to transfer image to on-demand node
    client.print_and_log("\n(%s) -> Starting FUOTA imagetransfer state of on-demand node: %s\n", client.gateway_id, readable_mac.c_str());
    this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER;
    int retval = this->cansend_fuota_next_command();
    if (retval == -1)
    {
        client.print_and_log("(%s) -> Failed to start FUOTA image transfer for on-demand node: %s\n", client.gateway_id, readable_mac.c_str());
        return e_failure;
    }
    return e_success_1;
}

/*
 * Perform the Operations basedon the best routing path such as primary fails go for via alternate path of same hop count
 */

int Fuota::perform_fuota_sequence_with_paths(unsigned char *target_mac)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    if (!target_mac)
    {
        client.print_and_log("(%s) -> perform_fuotasequence_with_paths: invalid arguments\n", client.gateway_id);
        return e_failure;
    }

    client.print_and_log("(%s) -> Starting FUOTA sequence (primary path) for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());

    // 1) Build primary route and attempt
    if (this->build_primary_route(target_mac))
    {
        int rc = this->execute_fuotasequence_to_silence_network();
        if (rc == e_success_1)
        {
            client.print_and_log("(%s) -> FUOTA succeeded on PRIMARY path for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
            return e_success_1;
        }
        else
        {
            client.print_and_log("(%s) -> PRIMARY path attempt failed for %s (rc = %d)\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str(), rc);
        }
    }
    else
    {
        client.print_and_log("(%s) -> Failed to build PRIMARY route for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
    }

    // 2) Try alternate path(s) of same hopcount fetched from DB
    client.print_and_log("(%s) -> Attempting ALTERNATE routes for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
    if (this->build_alternate_route(target_mac))
    {
        int rc_alt = this->execute_fuotasequence_to_silence_network();
        if (rc_alt == e_success_1)
        {
            client.print_and_log("(%s) -> FUOTA succeeded on ALTERNATE path for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
            return e_success_1;
        }
        else
        {
            client.print_and_log("(%s) -> ALTERNATE path attempt failed for %s (rc = %d)\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str(), rc_alt);
        }
    }
    else
    {
        client.print_and_log("(%s) -> No ALTERNATE routes found for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
    }

    client.print_and_log("(%s) -> FUOTA failed on both PRIMARY and ALTERNATE paths for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
    return e_failure;
}

// ---------- buildprimaryroute ----------
bool Fuota::build_primary_route(unsigned char *target_mac)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    if (!target_mac)
        return false;

    // This function must populate gateway_route_info / current_fuota_route such that compute_routerpath() works.
    char qbuf[512] = {0};
    Fuota *tmp_pan = this; // used only to call DB function
    if (!tmp_pan)
        return false;

    int rc = client.get_the_gateway_undernodes_details_for_fuota(qbuf, (unsigned char *)client.gateway_id, tmp_pan);
    if (rc != e_success_0 && rc != 0)
    {
        client.print_and_log("(%s) -> DB call failed!\n", client.gateway_id);
        // DB call failed
        delete tmp_pan;
        return false;
    }

    this->gateway_route_info = new std::vector<route_entry *>();

    if (!tmp_pan->gate_node || !tmp_pan->gate_node->meter_list || !this->gateway_route_info)
    {
        delete tmp_pan;
        return false;
    }

    for (auto &m_ptr : *(tmp_pan->gate_node->meter_list))
    {
        if (!m_ptr)
            continue;
        route_entry *entry = new (std::nothrow) route_entry();
        if (!entry)
            continue;
        memset(entry, 0, sizeof(route_entry));
        entry->hop_count = m_ptr->hop_count;
        memcpy(entry->target_mac, m_ptr->meter_mac_address, 8);
        int bytes = std::min((int)sizeof(entry->route_path), m_ptr->hop_count * 4);
        if (bytes > 0)
            memcpy(entry->route_path, m_ptr->route_path, bytes);
        this->gateway_route_info->push_back(entry);
    }

    // Clean up tmp_pan memory (as your DB allocator pattern used new)
    for (auto &m_ptr : *(tmp_pan->gate_node->meter_list))
    {
        delete m_ptr;
    }
    delete tmp_pan->gate_node->meter_list;
    tmp_pan->gate_node->meter_list = nullptr;
    delete tmp_pan;

    // Now compute route for target_mac into this->current_fuota_route using your compute_routerpath()
    if (!this->compute_router_path(target_mac, (router_path_t *)this->current_fuota_route))
    {
        // No route found
        client.print_and_log("(%s) -> build_primaryroute: computerouter_path failed for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
        return false;
    }

    // copy target mac to current target
    memcpy(this->current_fuota_target_mac, target_mac, 8);

    client.print_and_log("(%s) -> build_primaryroute: primary route built for %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());
    return true;
}

// ---------- build_alternateroute ----------
bool Fuota::build_alternate_route(unsigned char *target_mac)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (!target_mac)
    {
        client.print_and_log("(%s) -> target_mac is NULL!", client.gateway_id);
        return false;
    }

    // char qbuf[1024] = {0};
    Fuota *pan_list_ptr = this;
    if (!pan_list_ptr)
    {
        client.print_and_log("(%s) -> Failed to allocate pmesh_pan!", client.gateway_id);
        return false;
    }
    client.print_and_log("(%s) -> Alternate hop count = %d and respected\n", client.gateway_id, this->alternate_hop_count);

    auto validate_request_alternate_route = [&](const uint8_t *route_bytes, uint8_t hop_count, const uint8_t *target_node_mac) -> bool
    {
        if (!route_bytes || !target_node_mac || hop_count <= 1 || hop_count * 4 > sizeof(this->alternate_path))
            return false;

        uint8_t target_node_addr[4] = {0};
        memcpy(target_node_addr, &target_node_mac[4], 4);

        uint8_t last_hop[4] = {0};
        memcpy(last_hop, &route_bytes[(hop_count - 1) * 4], 4);

        return memcmp(last_hop, target_node_addr, 4) == 0;
    };

    for (int attempt = 0; attempt < 8; ++attempt)
    {
        if (!this->select_next_alternate_route_for_retry())
        {
            client.print_and_log("(%s) -> No alternate route available for retry", client.gateway_id);
            return false;
        }

        if (validate_request_alternate_route(this->alternate_path, this->alternate_hop_count, target_mac))
        {
            router_path_t *dst = (router_path_t *)this->current_fuota_route;
            memset(dst, 0, sizeof(router_path_t));

            size_t bytes_to_copy = (size_t)this->alternate_hop_count * 4;
            if (bytes_to_copy > sizeof(dst->paths))
                bytes_to_copy = sizeof(dst->paths);

            memcpy(dst->paths, this->alternate_path, bytes_to_copy);
            dst->hop_count = this->alternate_hop_count;
            memcpy(this->current_fuota_target_mac, target_mac, 8);

            client.print_and_log("(%s) -> Using alternate path (hop_count = %d): ", client.gateway_id, (int)dst->hop_count);
            for (int i = 0; i < dst->hop_count; i++)
            {
                client.print_and_log("[%02X%02X%02X%02X] ", dst->paths[i][0], dst->paths[i][1], dst->paths[i][2], dst->paths[i][3]);
            }
            client.print_and_log("\n");
            return true;
        }

        client.print_and_log("(%s) -> Selected alternate path does not end at the target node; trying next alternate candidate.", client.gateway_id);
    }

    client.print_and_log("(%s) -> No alternate path candidate ended at the target node; rejecting retry.", client.gateway_id);
    return false;

    if (!this->alternatepaths)
    {
        client.print_and_log("(%s) -> No alternate paths found!", client.gateway_id);
        return false;
    }
    else
    {

        // -----------------------------
        // Step 1: Print all alternate paths
        // -----------------------------
        // cout << "Printing DB Alternate Paths " << endl;
        // pan_list_ptr->print_alternate_paths();

        // -----------------------------
        // Step 2: Determine primary hop_count
        // -----------------------------
        int primary_hop_count = 0;

        if (this->gateway_route_info && !this->gateway_route_info->empty())
        {
            for (auto &entry : *gateway_route_info)
            {
                client.print_and_log("(%s) -> Checking entry for target_mac %s\n", client.gateway_id, Utility::mac_to_string(entry->target_mac).c_str());
                client.print_and_log("(%s) -> requested targetmac %s\n", client.gateway_id, Utility::mac_to_string(target_mac).c_str());

                if (memcmp(entry->target_mac, target_mac, 8) == 0)
                {
                    primary_hop_count = entry->hop_count;
                    break;
                }
            }
        }
        client.print_and_log("(%s) -> Primary hop_count = %d\n", client.gateway_id, primary_hop_count);

        // For this on-demand FUOTA retry path, the request alternate route is authoritative.
        // We do not want to iterate the linked alternate-path list and pick an invalid path.
        // If the request route is absent or invalid, fail fast instead of trying a bad route.
        client.print_and_log("(%s) -> Using request-supplied alternate route only; linked alternate list is ignored for this retry.", client.gateway_id);
        return false;
    }
}

int Fuota::write_fuota_sequnce_of_commands()
{
    client.print_and_log("(%s) -> Writing FUOTA Sequence of command to Silence Network client socket\n", client.gateway_id);

    memcpy(this->nodeinfo_tx, this->client_tx_buffer, this->client_tx_buffer[1] + 1);
    ssize_t sent = client.write_to_client(this->nodeinfo_tx, this->nodeinfo_tx[1] + 1);
    if (sent < 0)
    {
        client.print_and_log("(%s) -> Error sending FUOTA command: %s\n", client.gateway_id, strerror(errno));
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*progress*/, this->current_active_request_id.load());
        client.gatewayStatus = Status::DISCONNECTED; // mark gateway as disconnected to trigger cleanup
        return e_failure;
    }
    return e_success_1;
}

// ---------- execute_fuotasequence (refined, uses wait_socket_response()) ----------
int Fuota::execute_fuotasequence_to_silence_network()
{
    client.print_and_log("(%s) -> Execute FUOTA Sequence for Silence Started\n", client.gateway_id);

    // single state  to be sent is it required vector
    std::vector<int> fuota_states{
        PATH_SILENCE_STATE::AT_FUOTA_ENABLE,
    };

    for (auto state : fuota_states)
    {
        this->network_silence_state = state;
        client.print_and_log("(%s) -> Network Silence State - Preparing FUOTA command\n", client.gateway_id);

        if (this->build_and_store_fuota_cmd() == -1)
        {
            if (client.gatewayStatus == Status::DISCONNECTED)
            {
                client.print_and_log("(%s) -> Gateway disconnected during FUOTA command send, aborting retries\n", client.gateway_id);
            }
            else
            {
                client.print_and_log("(%s) -> Write failed for state %d\n", client.gateway_id, state);
            }
            this->waiting_for_response = false;
            this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*progress*/, this->current_active_request_id.load());
            this->stop_retry_context();
            client.print_and_log("(%s) -> Cleared retry context after send failure\n", client.gateway_id);
            return e_failure;
        }

        if (!this->wait_for_socket_response(12))
        {
            client.print_and_log("(%s) -> FUOTA step %d failed after internal retries\n", client.gateway_id, state);
            this->waiting_for_response = false;
            this->stop_retry_context();
            client.print_and_log("(%s) -> Cleared retry context after receive failure\n", client.gateway_id);
            this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 1 /*progress*/, this->current_active_request_id.load());
            return e_failure;
        }
        client.print_and_log("(%s) -> FUOTA Silence step %d succeeded\n", client.gateway_id, state);
    }
    client.print_and_log("(%s) -> ✓ Execute FUOTA Sequence for Silence Completed Successfully\n", client.gateway_id);
    return e_success_1;
}

// ---------- wait_for_socketresponse (robust frame handling) ----------
// invalid/un-expected/delayed response: wait for resp for timeout_secs if valid consider else go for retry
bool Fuota::wait_for_socket_response(int timeout_secs)
{
    int sd = client.get_client_socket();
    if (sd < 0)
        return false;

    // Set the socket receive timeout
    client.set_recv_timeout_for_client(timeout_secs);

    client.print_and_log("(%s) -> Waiting for socket response (timeout %d seconds)\n", client.gateway_id, timeout_secs);

    const int RFMAX_RETRIES = 3;
    int poll_timeout_count = 0;
    int device_timeout_count = 0;
    int inprogress_count = 0;
    int invalid_response_count = 0;

    if (this->current_fuota_command == nullptr)
    {
        client.print_and_log("(%s) -> this->current_fuota_command null\n", client.gateway_id);
    }

    std::vector<unsigned char> recvbuf;
    recvbuf.reserve(2048);

    // Extract expected destination from TX buffer (dynamic based on hop count)
    unsigned char expected_dest_mac[4] = {0};
    int tx_len = this->client_tx_buffer[1] + 1;

    if (tx_len >= 13)
    {
        // Get hop count from position 12
        unsigned char hop_count = this->client_tx_buffer[12];

        if (hop_count == 0)
        {
            // Gateway node (hop=0): source is the destination (positions 5-8)
            memcpy(expected_dest_mac, &this->client_tx_buffer[5], 4);
        }
        else
        {
            // Leaf nodes (hop >= 1): destination at position 13 + (hop_count - 1) * 4
            int dest_offset = 13 + (hop_count - 1) * 4;
            if (dest_offset + 4 <= tx_len)
            {
                memcpy(expected_dest_mac, &this->client_tx_buffer[dest_offset], 4);
            }
        }
    }

    while (poll_timeout_count < RFMAX_RETRIES && device_timeout_count < RFMAX_RETRIES && inprogress_count < RFMAX_RETRIES &&
           invalid_response_count < RFMAX_RETRIES)
    {
        fd_set read_fds;
        struct timeval timeout;
        FD_ZERO(&read_fds);
        FD_SET(sd, &read_fds);

        timeout.tv_sec = timeout_secs;
        timeout.tv_usec = 0;

        int sel = select(sd + 1, &read_fds, NULL, NULL, &timeout);
        if (sel < 0)
        {
            perror("select");
            this->last_wait_result = WaitForSocketResult::WSR_SELECT_ERROR;
            return false;
        }
        else if (sel == 0)
        {
            std::string start_time;
            client.client_get_time(start_time, 1);
            // poll timeout - resend previous command if present
            poll_timeout_count++;
            client.print_and_log("(%s) -> [POLL TIMEOUT] Socket select timeout (%d/%d). Re-sending previous command\n", client.gateway_id, poll_timeout_count, RFMAX_RETRIES);

            ssize_t tosend = this->client_tx_buffer[1] + 1;
            if (tosend > 0)
            {
                ssize_t s = write(sd, this->client_tx_buffer, tosend);
                if (s < 0)
                {
                    client.print_and_log("(%s) -> [ERROR] Failed to re-send after polltimeout: %s\n", client.gateway_id, strerror(errno));
                    return false;
                }
                client.print_and_log("Tx:(%s -> %s) -> ", client.gateway_id, start_time.c_str(), poll_timeout_count, RFMAX_RETRIES);
                for (int i = 0; i < tosend; i++)
                {
                    client.print_and_log("%02X ", this->client_tx_buffer[i]);
                    client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
                }
                client.print_and_log("\n");
                client.print_Tx_Rx("\n");
            }

            if (poll_timeout_count >= RFMAX_RETRIES)
            {
                client.print_and_log("(%s) -> [POLL TIMEOUT] Max retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                // need to gateway reset or mark as disconnected changed on 14072026
                // this->last_wait_result = WaitForSocketResult::WSR_POLL_TIMEOUT;
                memset(&this->router_path, 0, sizeof(this->router_path)); // 14082026
                memset(this->current_fuota_route, 0, sizeof(*(router_path_t *)this->current_fuota_route));
                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
                client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
                client.gatewayStatus = Status::DISCONNECTED;
                break;
            }
            continue;
        }

        if (!FD_ISSET(sd, &read_fds))
            continue;

        unsigned char tmp[1024];
        ssize_t len = recv(sd, tmp, sizeof(tmp), 0);
        if (len <= 0)
        {
            if (len == 0)
                client.print_and_log("(%s) -> Peer closed socket\n", client.gateway_id);
            else
                client.print_and_log("(%s) -> recv error: %s\n", client.gateway_id, strerror(errno));
            this->last_wait_result = WaitForSocketResult::WSR_RECV_ERROR;
            return false;
        }
        std::string time_str;
        client.client_get_time(time_str, 1);

        client.print_and_log("Rx (%s -> %s): ", client.gateway_id, time_str.c_str());
        client.print_Tx_Rx("Rx (%s -> %s): ", client.gateway_id, time_str.c_str());
        for (int i = 0; i < tmp[1] + 1; i++)
        {
            client.print_and_log("%02X ", tmp[i]);
            client.print_Tx_Rx("%02X ", tmp[i]);
        }
        client.print_and_log("\n");
        client.print_Tx_Rx("\n");

        // append to buffer
        recvbuf.insert(recvbuf.end(), tmp, tmp + len);
        client.print_and_log("(%s) -> recvbuf size: %zu\n", client.gateway_id, recvbuf.size());

        // Attempt to parse one or more frames. Protocol: total_length = recvbuf[1] + 1
        while (recvbuf.size() >= 2)
        {
            std::string start_time;
            client.client_get_time(start_time, 1);

            size_t frame_len = static_cast<size_t>(recvbuf[1]) + 1;
            client.print_and_log("(%s) -> (Rx received silenced frame_len: %zu\n", client.gateway_id, frame_len);

            if (frame_len == 0 || frame_len > recvbuf.size())
                break; // wait for more data

            // we have a full frame in recvbuf[0..frame_len-1]
            unsigned char *frame = recvbuf.data();
            unsigned char code = frame[2];
            unsigned char status = frame[frame_len - 1];

            client.print_and_log("(%s) -> Pkt Type:%02X , Status/Failure Byte:%02X\n", client.gateway_id, code, status);

            // **LEAF NODE VALIDATION**: Extract response source MAC and validate destination
            if (frame_len >= 12)
            {
                unsigned char response_source_mac[4] = {0};
                memcpy(response_source_mac, &frame[11], 4); // Extract source MAC from response (RX format: start|len|pkttype|panid|src|dest|opcode|status, dest at pos 11-14)

                client.print_and_log("(%s) -> [RESPONSE SOURCE] %02X:%02X:%02X:%02X\n", client.gateway_id, response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);

                client.print_and_log("(%s) -> [EXPECTED DEST] %02X:%02X:%02X:%02X\n", client.gateway_id, expected_dest_mac[0], expected_dest_mac[1], expected_dest_mac[2], expected_dest_mac[3]);

                // Validate that response comes from expected destination node (skip for timeout/in-progress)
                if (status != 0x06 && status != 0x07 && memcmp(response_source_mac, expected_dest_mac, 4) != 0)
                {
                    invalid_response_count++;
                    client.print_and_log("(%s) -> [VALIDATIONFAILED] Response from wrong node - Expected %02X:%02X:%02X:%02X, got %02X:%02X:%02X:%02X (invalid attempt %d/%d)\n", client.gateway_id, expected_dest_mac[0], expected_dest_mac[1], expected_dest_mac[2], expected_dest_mac[3], response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3], invalid_response_count, RFMAX_RETRIES);

                    recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                    if (invalid_response_count >= RFMAX_RETRIES)
                    {
                        client.print_and_log("(%s) -> [VALIDATIONFAILED] Max invalid response retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                        this->last_wait_result = WaitForSocketResult::WSR_INVALID_RESPONSE;
                        return false;
                    }
                    continue;
                }
                else
                {
                    client.print_and_log("(%s) -> [VALIDATION OK] Response from correct destination node\n", client.gateway_id);
                }
            }

            // handle status-driven retry/validation with a switch-case
            switch (status)
            {
            case 0x06:
            { // PMESH timeout
                if (code == 0x09 || code == 0x03)
                {
                    device_timeout_count++;
                    client.print_and_log("(%s) -> [PMESH TIMEOUT] Received timeout (0x06). Retry %d/%d\n", client.gateway_id, device_timeout_count, RFMAX_RETRIES);
                    bool resend = device_timeout_count < RFMAX_RETRIES;
                    recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                    if (!resend)
                    {
                        client.print_and_log("(%s) -> [PMESH TIMEOUT] Max timeout retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                        this->last_wait_result = WaitForSocketResult::WSR_DEVICE_TIMEOUT;
                        return false;
                    }
                    ssize_t tosend = this->client_tx_buffer[1] + 1;
                    if (tosend > 0)
                    {
                        ssize_t s = write(sd, this->client_tx_buffer, tosend);
                        if (s < 0)
                        {
                            client.print_and_log("(%s) -> [ERROR] Failed to re-send: %s\n", client.gateway_id, strerror(errno));
                            return false;
                        }
                        client.print_and_log("Tx:(%s) -> %s): ", client.gateway_id, time_str.c_str());
                        client.print_Tx_Rx("Tx:(%s) -> %s): ", client.gateway_id, time_str.c_str());
                        for (int i = 0; i < tosend; i++)
                        {
                            client.print_and_log("%02X ", this->client_tx_buffer[i]);
                            client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
                        }
                        client.print_and_log("\n");
                        client.print_Tx_Rx("\n");
                    }
                    break;
                }
                invalid_response_count++;
                client.print_and_log("(%s) -> [INVALID RESPONSE] Unsupported timeout response code 0x%02X for status 0x06. Retry %d/%d\n", client.gateway_id, code, invalid_response_count, RFMAX_RETRIES);
                recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                if (invalid_response_count >= RFMAX_RETRIES)
                {
                    client.print_and_log("(%s) -> [INVALID RESPONSE] Max invalid response retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                    this->last_wait_result = WaitForSocketResult::WSR_INVALID_RESPONSE;
                    return false;
                }
                break;
            }
            case 0x07:
            { // In-progress
                if ((code == 0x09 || code == 0x03) && status == 0x07)
                {
                    inprogress_count++;
                    client.print_and_log("(%s) -> [IN_PROGRESS] Received in-progress (0x07) - wait 12s before retry. Retry %d/%d\n", client.gateway_id, inprogress_count, RFMAX_RETRIES);
                    bool resend = inprogress_count < RFMAX_RETRIES;
                    this->wait_after_flash(12, this->thread_run);
                    recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                    if (!resend)
                    {
                        client.print_and_log("(%s) -> [IN_PROGRESS] Max in-progress retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                        this->last_wait_result = WaitForSocketResult::WSR_IN_PROGRESS_EXHAUSTED;
                        return false;
                    }
                    ssize_t tosend = this->client_tx_buffer[1] + 1;
                    if (tosend > 0)
                    {
                        ssize_t s = write(sd, this->client_tx_buffer, tosend);
                        if (s < 0)
                        {
                            client.print_and_log("(%s) -> [ERROR] Failed to re-send: %s\n", client.gateway_id, strerror(errno));
                            return false;
                        }
                        client.print_and_log("Tx:(%s) -> %s): ", client.gateway_id, time_str.c_str());
                        client.print_Tx_Rx("Tx:(%s) -> %s): ", client.gateway_id, time_str.c_str());
                        for (int i = 0; i < tosend; i++)
                        {
                            client.print_and_log("%02X ", this->client_tx_buffer[i]);
                            client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
                        }
                        client.print_and_log("\n");
                        client.print_Tx_Rx("\n");
                    }
                    break;
                }
                invalid_response_count++;
                client.print_and_log("(%s) -> [INVALID RESPONSE] Unsupported in-progress response code 0x%02X for status 0x07. Retry %d/%d\n", client.gateway_id, code, invalid_response_count, RFMAX_RETRIES);
                recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                if (invalid_response_count >= RFMAX_RETRIES)
                {
                    client.print_and_log("(%s) -> [INVALID RESPONSE] Max invalid response retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                    return false;
                }
                break;
            }
            case 0x00:
            { // Success - validate response content}
                if (code == 0x04 || code == 0x82)
                {
                    client.print_and_log("(%s) -> [RESPONSE VALIDATION] Processing success response (framelen=%zu)\n", client.gateway_id, frame_len);
                    int cmd_len = this->client_tx_buffer[1] + 1;
                    int frame_len_int = static_cast<int>(frame_len);
                    if (frame_len_int >= 2 && cmd_len >= 2)
                    {
                        unsigned char last_byte = frame[frame_len - 1];
                        unsigned char cmd_opcode = this->client_tx_buffer[cmd_len - 2];
                        unsigned char resp_opcode = frame[frame_len - 2];
                        unsigned char serialcmdopcode = this->client_tx_buffer[cmd_len - 1];
                        client.print_and_log("(%s) -> [OPCODE VALIDATION] lastbyte:0x%02X, cmd_opcode:0x%02X, resp_opcode:0x%02X\n", client.gateway_id, last_byte, cmd_opcode, resp_opcode);
                        if (last_byte == 0x00 && (cmd_opcode == 0x9B || cmd_opcode == 0x9D))
                        {
                            client.print_and_log("(%s) -> ✓ [SUCCESS] Valid response with matching opcode (0x%02X)\n", client.gateway_id, cmd_opcode);
                            recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                            waiting_for_response = false; // Mark that we are no longer waiting for a response
                            this->last_wait_result = WaitForSocketResult::WSR_SUCCESS;
                            return true;
                        }
                        else if (last_byte == 0x00 && (resp_opcode == 0x02 || resp_opcode == 0x01) && (serialcmdopcode == 0x01 || serialcmdopcode == 0x02))
                        {
                            client.print_and_log("(%s) -> ✓ [SUCCESS] Valid response with matching serial opcode (0x%02X)\n", client.gateway_id, serialcmdopcode);
                            recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                            waiting_for_response = false; // Mark that we are no longer waiting for a response
                            this->last_wait_result = WaitForSocketResult::WSR_SUCCESS;
                            return true;
                        }
                    }
                    invalid_response_count++;
                    client.print_and_log("(%s) -> [VALIDATION FAILED] Response validation failed (invalid attempt %d/%d)\n", client.gateway_id, invalid_response_count, RFMAX_RETRIES);
                    recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                    if (invalid_response_count >= RFMAX_RETRIES)
                    {
                        client.print_and_log("(%s) -> [VALIDATION FAILED] Max invalid response retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                        this->last_wait_result = WaitForSocketResult::WSR_INVALID_RESPONSE;
                        return false;
                    }
                    break;
                }
                invalid_response_count++;
                client.print_and_log("(%s) -> [INVALID RESPONSE] Unsupported response code 0x%02X for expected success status 0x00. Retry %d/%d\n", client.gateway_id, code, invalid_response_count, RFMAX_RETRIES);
                recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                if (invalid_response_count >= RFMAX_RETRIES)
                {
                    client.print_and_log("(%s) -> [INVALID RESPONSE] Max invalid response retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                    return false;
                }
                break;
            }
            case 0x01 ... 0x05:
            { // Other known statuses (e.g., 0x01 = length error, 0x02 = pkttype, 0x03 = Invalid, 0x04 = Not Supported, 0x05=Timeout)
                invalid_response_count++;
                client.print_and_log("(%s) -> [INVALID RESPONSE] Received status 0x%02X with code 0x%02X. Retry %d/%d\n", client.gateway_id, status, code, invalid_response_count, RFMAX_RETRIES);
                recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                if (invalid_response_count >= RFMAX_RETRIES)
                {
                    client.print_and_log("(%s) -> [INVALID RESPONSE] Max invalid response retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                    return false;
                }
                break;
            }
            default:
                invalid_response_count++;
                client.print_and_log("(%s) -> [INVALID RESPONSE] Unexpected status 0x%02X / code 0x%02X. Retry %d/%d\n", client.gateway_id, status, code, invalid_response_count, RFMAX_RETRIES);
                recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
                if (invalid_response_count >= RFMAX_RETRIES)
                {
                    client.print_and_log("(%s) -> [INVALID RESPONSE] Max invalid response retries reached (%d)\n", client.gateway_id, RFMAX_RETRIES);
                    return false;
                }
                break;
            }
            continue;
        } // end while parse frames
    } // end while retry loop

    // ✅ TIMEOUT RECOVERY: Reset waiting_for_response flag to allow FSM to transition
    // This prevents infinite loops when socket times out
    this->waiting_for_response = false;
    if (poll_timeout_count >= RFMAX_RETRIES)
    {
        client.print_and_log("(%s) -> [TIMEOUT] Max poll timeout retries reached in wait_socket_response() - resetting waiting_for_response flag (count=%d, max=%d)\n", client.gateway_id, poll_timeout_count, RFMAX_RETRIES);
    }
    else if (device_timeout_count >= RFMAX_RETRIES)
    {
        client.print_and_log("(%s) -> [TIMEOUT] Max device timeout retries reached in wait_socket_response() - resetting waiting_for_response flag (count=%d, max=%d)\n", client.gateway_id, device_timeout_count, RFMAX_RETRIES);
    }
    else if (inprogress_count >= RFMAX_RETRIES)
    {
        client.print_and_log("(%s) -> [TIMEOUT] Max in-progress retries reached in wait_socket_response() - resetting waiting_for_response flag (count=%d, max=%d)\n", client.gateway_id, inprogress_count, RFMAX_RETRIES);
    }
    else if (invalid_response_count >= RFMAX_RETRIES)
    {
        client.print_and_log("(%s) -> [TIMEOUT] Max invalid-response retries reached in wait_socket_response() - resetting waiting_for_response flag (count=%d, max=%d)\n", client.gateway_id, invalid_response_count, RFMAX_RETRIES);
    }
    else
    {
        client.print_and_log("(%s) -> [TIMEOUT] wait_socket_response ended without valid response - resetting waiting_for_response flag\n", client.gateway_id);
    }
    return false;
}

// ---------- execute_fuota Unsilence sequence (refined, uses wait_socket_response()) ----------
int Fuota::execute_fuota_sequence_for_unsilence_network()
{
    client.print_and_log("(%s) -> Execute FUOTA Sequence For Unsilence Started\n", client.gateway_id);

    // Sequence states (substates to be sent)
    std::vector<int> fuota_states{
        PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE,
    };

    for (auto state : fuota_states)
    {
        this->network_silence_state = state;

        client.print_and_log("(%s) -> Sending command for FUOTA state %d\n", client.gateway_id, state);

        if (this->build_and_store_fuota_cmd() == -1)
        {
            if (client.gatewayStatus == Status::DISCONNECTED)
            {
                client.print_and_log("(%s) -> Gateway disconnected during FUOTA command send\n", client.gateway_id);
            }
            else
            {
                client.print_and_log("(%s) -> Write failed for state %d\n", client.gateway_id, state);
            }
            this->waiting_for_response = false;
            this->stop_retry_context();
            client.print_and_log("(%s) -> Cleared retry context after send failure\n", client.gateway_id);
            return e_failure;
        }

        if (!this->wait_for_socket_response(12))
        {
            client.print_and_log("(%s) -> FUOTA step %d failed after internal retries\n", client.gateway_id, state);
            this->waiting_for_response = false;
            this->stop_retry_context();
            client.print_and_log("(%s) -> Cleared retry context after receive failure\n", client.gateway_id);
            return e_failure;
        }
        client.print_and_log("(%s) -> FUOTA step %d completed successfully\n", client.gateway_id, state);
    }

    client.print_and_log("(%s) -> Execute FUOTA Sequence For Unsilnce Network Completed Successfully\n", client.gateway_id);
    return e_success_1;
}
#endif

/*
 * Unsilence the Network based on the max hop to least leaf node exclude intermediate nodes
 */
int Fuota::process_rffuota_disable_sequence(unsigned char *ondemand_mac)
{
    // Check if gateway is disconnected and abort if so
    if (client.gatewayStatus == Status::DISCONNECTED)
    {
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
        client.print_and_log("(%s) -> Gateway is disconnected, aborting RF FUOTA disable sequence\n", client.gateway_id);
        return e_failure;
    }

    std::string readable_mac = Utility::mac_to_string(ondemand_mac);

    client.print_and_log("\n(%s) -> MultiHop RF FUOTA DISABLE sequence\n", client.gateway_id);
    client.print_and_log("On-demand FUOTA Target MAC: %s\n", readable_mac.c_str());

    /* 1) Fetch meters */
    std::vector<meter_vital_info> meters;
    if (!this->fetch_and_copy_meter_list_from_db(meters))
    {
        client.print_and_log("Failed to fetch meter list from DB\n");
        return e_failure;
    }

    if (meters.empty())
    {
        client.print_and_log("Meter list empty for DCU: %s\n", client.gateway_id);
        return e_failure;
    }

    /* 2) Build gateway routing info */
    if (!this->build_gateway_route_info_from_meters(meters))
    {
        client.print_and_log("Failed to build gateway_route_info\n");
        return e_failure;
    }

    /* 3) Detect leaf nodes */
    auto leaf_indices = this->detect_leaf_nodes(meters);

    if (leaf_indices.empty())
    {
        client.print_and_log("No leaf nodes detected\n");
    }

    /* 4) Conditionally filter on-demand node */
    // std::vector<int> final_leaf_indices;
    std::vector<size_t> final_leaf_indices;

    if (enable_targetnode_unsilence == 1) // not yet decided need to take decision
    {
        client.print_and_log("Target-node unsilence ENABLED → excluding on-demand node\n");
        final_leaf_indices = this->filter_out_on_demand(leaf_indices, meters, ondemand_mac);
    }
    else
    {
        client.print_and_log("Target-node unsilence DISABLED → unsilencing ALL leaf nodes\n");
        final_leaf_indices = leaf_indices; // no filtering
    }

    /* 5) Send FUOTA DISABLE to selected leaf nodes */
    for (auto idx : final_leaf_indices)
    {
        const auto &leaf = meters[idx];

        bool res = this->send_fuota_disable_to_leaf_nodes(leaf);

        if (res)
        {
            client.print_and_log("Unsilence success for %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        }
        else
        {
            // client.updatefuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)leaf.meter_mac_address, (unsigned char *)client.gateway_id, leaf.hop_count);

            client.print_and_log("Unsilence FAILED for %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        }
    }
    client.print_and_log("\n(%s) -> RF FUOTA disable leaf sequence completed.\n", client.gateway_id);
    /* 6) Next: unsilence on-demand node only if enabled */
    if (enable_targetnode_unsilence != 1)
    {
        client.print_and_log("\nProceeding to FUOTA DISABLE for Gateway node: %s\n", readable_mac.c_str());

        this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
        cansend_fuota_next_command();
    }
    else
    {
        client.print_and_log("\nOn-demand node unsilence skipped (flag disabled)\n");
    }

    return e_success_1;
}

/**
 * Per-leaf operation:
 *  - set current target mac
 *  - compute router path into current_fuota_route
 *  - set use_alternate_fuota_route, call executefuota_sequence_Unsilence()
 * Returns true if FUOTA DISABLE succeeded for this leaf.
 */
bool Fuota::send_fuota_disable_to_leaf_nodes(const meter_vital_info &leaf)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    // copy mac into current target
    memcpy(this->current_fuota_target_mac, leaf.meter_mac_address, 8);

    memcpy(this->requested_target_mac, leaf.meter_mac_address, 8); // 02032026 for validation in response handling
    // compute router path (uses this->gateway_route_info internally)
    router_path_t tmp_route;
    memset(&tmp_route, 0, sizeof(tmp_route));

    if (!this->compute_router_path(this->current_fuota_target_mac, &tmp_route))
    {
        client.print_and_log("Route not found for leaf node: %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        return false;
    }

    // copy computed route into current_fuota_route for downstream functions that expect it
    memset(this->current_fuota_route, 0, sizeof(*((router_path_t *)this->current_fuota_route))); // ensure zeroing
    for (int i = 0; i < tmp_route.hop_count && i < MAX_ROUTE_HOPS; ++i)
    {
        memcpy(((router_path_t *)this->current_fuota_route)->paths[i], tmp_route.paths[i], 4);
    }
    ((router_path_t *)this->current_fuota_route)->hop_count = tmp_route.hop_count;

    // enable alternate route usage for leaf execution (preserves your previous behaviour)
    this->use_alternate_fuotaroute_disable = true;

    bool success = false;
    int attempt_ret = this->execute_fuota_sequence_for_unsilence_network(); // existing function handles the enable sequence
    success = (attempt_ret == e_success_1);

    char query_buf[512] = {0};
    if (!success)
    {
        client.print_and_log("FUOTA DISABLE failed for leaf node: %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        client.insert_fuota_Unsilenced_meter_details_in_db(
            query_buf,
            (unsigned char *)leaf.meter_mac_address,
            (unsigned char *)client.gateway_id,
            1, // Fuota_status=1 means still silenced / not successfully unsilenced
            leaf.hop_count);
    }
    else
    {
        client.print_and_log("FUOTA DISABLE succeeded for leaf node: %s\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        client.insert_fuota_Unsilenced_meter_details_in_db(
            query_buf,
            (unsigned char *)leaf.meter_mac_address,
            (unsigned char *)client.gateway_id,
            0, // Fuota_status=0 means unsilenced
            leaf.hop_count);
    }

    // restore flag
    this->use_alternate_fuotaroute_disable = false;
    return success;
}

/*
 * Fuota updation sequence statuses updating into database
 */
int Fuota::ondemand_fuota_update_status(int request_status, int error_code, int ondemand_request_id)
{
    static std::unordered_map<int, int> last_status_map;

    client.print_and_log("\n================ FUOTA STATUS UPDATE START ================\n");

    client.print_and_log("(%s) ReqID=%d | Incoming status=%d | error=%d\n", client.gateway_id, ondemand_request_id, request_status, error_code);

    // =====================================================
    // Get Previous Status
    // =====================================================
    int prev_status = -1;

    auto it = last_status_map.find(ondemand_request_id);
    if (it != last_status_map.end())
    {
        prev_status = it->second;
        client.print_and_log("(%s) Prev status = %d\n", client.gateway_id, prev_status);
    }
    else
    {
        client.print_and_log("(%s) No previous status found\n", client.gateway_id);
    }

    // =====================================================
    // Guard invalid request IDs
    // =====================================================
    if (ondemand_request_id < 0)
    {
        client.print_and_log("(%s) -> [WARNING] Skipping status update for invalid request_id=%d, status=%d error=%d\n", client.gateway_id, ondemand_request_id, request_status, error_code);
        return e_success_0;
    }

    // =====================================================
    // 1️⃣ Lock if already success
    // =====================================================
    if (prev_status == FuotaProgStatus::FUOTA_SUCCESS)
    {
        client.print_and_log("(%s) Already in FUOTA_SUCCESS. Ignoring update.\n", client.gateway_id);
        return e_success_0;
    }
    else if (request_status == FuotaProgStatus::READ_FW_TARGET_NODE && error_code == 0)
    {
        client.print_and_log("(%s) READ_FW_TARGET_NODE failed. Later we'll read and confirm state.\n", client.gateway_id);
        error_code = 5;                                  // indicates we need to read and confirm later
        request_status = FuotaProgStatus::FUOTA_SUCCESS; // Mark as Firmware success but confirmation needed to allow DB update
    }
    else if (request_status == FuotaProgStatus::RE_ENQUEUE_REQUEST && error_code == 0)
    {
        client.print_and_log("(%s) RE_ENQUEUE_REQUEST failed. Marking FUOTA_FAILED.\n", client.gateway_id);
        request_status = prev_status;
        error_code = 0;
    }
    // =====================================================
    // 2️⃣ Retry Failure Handling
    // If RETRY_VIA_AP fails → revert to previous non-retry state or mark final failure
    // =====================================================
    if (request_status == FuotaProgStatus::RETRY_VIA_AP && error_code == 0)
    {
        client.print_and_log("(%s) RETRY_VIA_AP FAILED\n", client.gateway_id);

        if (prev_status > 0 && prev_status != FuotaProgStatus::RETRY_VIA_AP)
        {
            client.print_and_log("(%s) Reverting to previous state = %d\n", client.gateway_id, prev_status);
            request_status = prev_status;
        }
        else
        {
            client.print_and_log("(%s) WARNING: No valid previous non-retry state. Marking FUOTA_FAILED\n", client.gateway_id);
            request_status = FuotaProgStatus::FUOTA_FAILED;
        }
        error_code = 0;
    }

    // =====================================================
    // 3️⃣ Other State Failure
    // Keep same state but error_code = 0
    // =====================================================
    else if (error_code == 0)
    {
        client.print_and_log("(%s) Normal failure at state %d. Retaining state.\n", client.gateway_id, request_status);
        // keep request_status unchanged
        error_code = 0;
    }

    // =====================================================
    // 4️⃣ Final Success Transition
    // 17 / 18 success → 21
    // =====================================================
    else if ((request_status == FuotaProgStatus::GET_ACTIVATE_STS ||
              request_status == FuotaProgStatus::READ_FW_TARGET_NODE) &&
             error_code == 1)
    {
        client.print_and_log("(%s) Activation complete. Marking FUOTA_SUCCESS (21)\n", client.gateway_id);
        request_status = FuotaProgStatus::FUOTA_SUCCESS;
        error_code = 2;
    }
    else if ((request_status == FuotaProgStatus::WAITING_OF_ACTIVATE_STS) && (error_code == 0))
    {
        client.print_and_log("(%s) Activation failed. Marking FUOTA_FAILED (17)\n", client.gateway_id);
        request_status = FuotaProgStatus::GET_ACTIVATE_STS;
        error_code = 0;
    }

    // =====================================================
    // 5️⃣ Final DB Update
    // =====================================================
    client.print_and_log("(%s) Final DB Update → status=%d | error=%d\n", client.gateway_id, request_status, error_code);

    // Persist minimal resume state when gateway disconnects so we can resume after reconnect
    if (request_status == FuotaProgStatus::GATEWAY_DISCONNECTED)
    {
        client.print_and_log("(%s) -> Persisting FUOTA resume state for ReqID=%d before gateway disconnect\n", client.gateway_id, ondemand_request_id);
        this->persist_fuota_resume_state(ondemand_request_id);
    }

    // 24032026 If entering alternate retry (status 22) and there is a valid previous status, update previous status with error_code=0
    if (request_status == FuotaProgStatus::RETRY_VIA_AP && error_code == 1)
    {
        client.print_and_log("(%s) Entering RETRY_VIA_AP with valid previous status. Updating previous status %d with error_code=0\n", client.gateway_id, prev_status);
        bzero(this->client_query_buffer, sizeof this->client_query_buffer);
        client.update_ondemand_RF_Fuota_upload_status((char *)this->client_query_buffer, ondemand_request_id, prev_status, error_code, true);
        client.print_and_log("(%s) Updated previous status %d with error_code=0 for ReqID=%d\n", client.gateway_id, prev_status, ondemand_request_id);
    }

    if (request_status == FuotaProgStatus::RETRY_VIA_AP && error_code == 0 && prev_status > 0)
    {
        client.print_and_log("(%s) Entering RETRY_VIA_AP with valid previous status. Updating previous status %d with error_code=0\n", client.gateway_id, prev_status);
        bzero(this->client_query_buffer, sizeof this->client_query_buffer);
        client.update_ondemand_RF_Fuota_upload_status((char *)this->client_query_buffer, ondemand_request_id, prev_status, 0, true);
        client.print_and_log("(%s) Updated previous status %d with error_code=0 for ReqID=%d\n", client.gateway_id, prev_status, ondemand_request_id);
    }

    if (!(request_status == FuotaProgStatus::RETRY_VIA_AP && error_code == 1))
    {
        bzero(this->client_query_buffer, sizeof this->client_query_buffer);
        client.print_and_log("(%s) Updating current status %d with error_code=%d for ReqID=%d\n", client.gateway_id, request_status, error_code, ondemand_request_id);
        client.update_ondemand_RF_Fuota_upload_status((char *)this->client_query_buffer, ondemand_request_id, request_status, error_code, true);
    }
    // Update memory AFTER DB success
    if (request_status == FuotaProgStatus::RETRY_VIA_AP && error_code == 1 && prev_status > 0)
    {
        // Preserve the true previous status so a later retry failure can restore it correctly.
        last_status_map[ondemand_request_id] = prev_status;
    }
    else
    {
        last_status_map[ondemand_request_id] = request_status;
    }

    client.print_and_log("(%s) Updated last_status_map[%d] = %d\n", client.gateway_id, ondemand_request_id, request_status);

    client.print_and_log("================ FUOTA STATUS UPDATE END =================\n\n");

    return e_success_0;
}

/*
 * Resume Fuota after Gateway Reconnection
 */
int Fuota::resume_rf_fuota_pending_state_process(unsigned char *dcuid, unsigned char *target_mac, int request_id, const std::string &resume_filepath, std::string &filename)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    int req_id = -1;

    client.print_and_log("(%s) -> fetching pending resume entry from DB for DCU %s\n", client.gateway_id, dcuid);

    // **Use the already-dequeued data passed from client.cpp (no need to dequeue again)**
    if (request_id < 0 || filename.empty() || resume_filepath.empty() || !target_mac)
    {
        client.print_and_log("(%s) -> [ERROR] Invalid resume parameters (req_id=%d, file=%s, path=%s, mac=%p)\n", client.gateway_id, request_id, filename.c_str(), resume_filepath.c_str(), target_mac);

        this->ondemand_fuota_update_status(FuotaProgStatus::RESUME_REQUEST_FAILED, 0, this->current_active_request_id.load());
        this->resume_fuota_flag = false;
        client.FUOTA_flag = 0;
        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        return e_success_0;
    }

    // **Extract and store the parameters**
    req_id = request_id;
    this->resume_fwpath = resume_filepath;
    this->resume_file_name = filename;
    client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE; // 21022026 set timeout for waiting for FUOTA response after resume

    auto is_nonzero_mac = [&](const unsigned char *mac, size_t len) -> bool
    {
        if (!mac)
            return false;
        for (size_t i = 0; i < len; ++i)
        {
            if (mac[i] != 0x00)
                return true;
        }
        return false;
    };

    // Prefer the provided target_mac parameter only when it contains a real MAC.
    if (target_mac != nullptr && is_nonzero_mac(target_mac, 8))
    {
        std::string mac_hex = Utility::mac_to_string_nocolon(target_mac);
        strncpy(reinterpret_cast<char *>(this->resumed_target_mac), mac_hex.c_str(), mac_hex.length());
        this->resumed_target_mac[mac_hex.length()] = '\0';
    }
    else if (this->current_target_route.route.hop_count > 0)
    {
        // Use the route-derived final hop if the caller did not provide an explicit target MAC.
        uint8_t final_hop_mac[4] = {0};
        memcpy(final_hop_mac, this->current_target_route.route.paths[this->current_target_route.route.hop_count - 1], 4);
        if (is_nonzero_mac(final_hop_mac, 4))
        {
            std::ostringstream ss;
            ss << std::hex << std::uppercase << std::setfill('0');
            for (int i = 0; i < 4; ++i)
                ss << std::setw(2) << (int)final_hop_mac[i];
            std::string mac_hex = ss.str();
            strncpy(reinterpret_cast<char *>(this->resumed_target_mac), mac_hex.c_str(), mac_hex.length());
            this->resumed_target_mac[mac_hex.length()] = '\0';
            client.print_and_log("(%s) -> [RESUME] Derived resumed_target_mac from current_target_route = %s\n", client.gateway_id, this->resumed_target_mac);
        }
    }

    if (this->resumed_target_mac[0] == '\0')
    {
        // Fallback: prefer the filename suffix that represents the target MAC.
        // For example: UT20..._00000002.bin -> use 00000002, not the date-like token 01082026.
        std::string base = this->resume_file_name;
        size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos)
            base = base.substr(slash + 1); // basename

        size_t dot = base.find_last_of('.');
        if (dot != std::string::npos)
            base = base.substr(0, dot); // strip extension

        std::string mac_candidate;
        size_t us = base.find_last_of('_');
        if (us != std::string::npos && us + 1 < base.size())
        {
            mac_candidate = base.substr(us + 1);
        }

        if (mac_candidate.size() != 8 || !std::all_of(mac_candidate.begin(), mac_candidate.end(), [](unsigned char c)
                                                      { return std::isxdigit(c) != 0; }))
        {
            mac_candidate.clear();
            for (size_t i = 0; i + 8 <= base.length(); ++i)
            {
                bool ok8 = true;
                for (size_t j = 0; j < 8; ++j)
                {
                    char c = base[i + j];
                    if (!std::isxdigit(static_cast<unsigned char>(c)))
                    {
                        ok8 = false;
                        break;
                    }
                }
                if (ok8)
                {
                    mac_candidate = base.substr(i, 8);
                    break;
                }
            }
        }

        if (!mac_candidate.empty())
        {
            strncpy(reinterpret_cast<char *>(this->resumed_target_mac), mac_candidate.c_str(), mac_candidate.length());
            this->resumed_target_mac[mac_candidate.length()] = '\0';
            client.print_and_log("(%s) -> [RESUME] Derived resumed_target_mac from filename fallback = %s\n", client.gateway_id, this->resumed_target_mac);
        }
        else
        {
            memset(this->resumed_target_mac, 0, sizeof(this->resumed_target_mac));
            client.print_and_log("(%s) -> [RESUME] resumed_target_mac could not be derived from route or filename\n", client.gateway_id);
        }
    }

    client.print_and_log(" (%s) Trigger FUOTA → MAC = %s req_id = %d\n ", client.gateway_id, this->resumed_target_mac, req_id);

    this->resume_fuota_flag = true;
    int ret = this->get_resumefuota_for_requestedfirmware_filepath(this->resumed_target_mac, this->resume_fwpath, req_id);
    if (ret == e_success_0)
    {
        // Set FSM entry state for resume processing
        client.print_and_log("(%s) -> resume fetch succeeded, FUOTA FSM ready\n", client.gateway_id);
        client.FUOTA_flag = 1; // Flag for processing by process_fuota_queue()
    }
    else
    {
        client.print_and_log("(%s) -> Resume fetch failed, will not start FSM\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::RESUME_REQUEST_FAILED, 0, this->current_active_request_id.load());
        this->resume_fuota_flag = false;
        if (client.FUOTA_flag == 1)
        {
            client.FUOTA_flag = 0;
        }
        client.RF_RESUMEQUEUE = {};
        client.RF_ONDEMANDQUEUE = {};
        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        this->resume_rollback_fuota_after_gateway_reconnection();
    }
    return e_success_0;
}

void Fuota::persist_fuota_resume_state(int ondemand_request_id)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    namespace fs = std::experimental::filesystem;
    try
    {
        std::string base = this->get_app_base_path();
        fs::path dir = fs::path(base) / "FUOTA" / "resume";
        fs::create_directories(dir);

        nlohmann::json j;
        j["gateway_id"] = std::string(client.gateway_id);
        j["request_id"] = ondemand_request_id;
        j["firmware_file"] = this->firmware_file;
        j["firmware_path"] = this->firmware_path;
        j["resume_file_name"] = this->resume_file_name;

        // ========== FSM State Information (CRITICAL for exact resumption) ==========
        j["ondemand_state"] = static_cast<int>(this->ondemand_fuota_state);
        j["state_name"] = std::to_string(this->ondemand_fuota_state); // For debugging

        client.print_and_log("(%s) -> Persisting FUOTA state %d (%s)\n", client.gateway_id, this->ondemand_fuota_state, j["state_name"].get<std::string>().c_str());

        time_t now = time(nullptr);
        char ts[30];
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
        j["persisted_at"] = std::string(ts);

        // ========== Last-Left Position Information (File pointer & page/subpage) ==========
        long pos = -1;
        if (this->fouta_read_fd)
        {
            pos = ftello(this->fouta_read_fd);
        }
        else
        {
            pos = this->saved_position;
        }
        j["saved_file_position"] = pos;

        // Page/subpage counters (critical for IMAGE_TRANSFER state resumption)
        j["current_page"] = static_cast<int>(this->page_count);
        j["current_subpage"] = static_cast<int>(this->subpage_count);
        j["total_pages"] = static_cast<int>(this->flash_page);
        j["total_subpages"] = static_cast<int>(this->flash_sub_page);

        // ========== Router Path Information ==========
        router_path_t effective_route;
        memset(&effective_route, 0, sizeof(effective_route));
        if (this->get_effective_route_info(effective_route))
        {
            this->router_path.hop_count = effective_route.hop_count;
            memset(this->router_path.paths, 0, sizeof(this->router_path.paths));
            memcpy(this->router_path.paths, effective_route.paths, sizeof(effective_route.paths));
            client.print_and_log("(%s) -> Persisting effective route with %d hops\n", client.gateway_id, this->router_path.hop_count);
        }
        else
        {
            this->router_path.hop_count = 0;
            memset(this->router_path.paths, 0, sizeof(this->router_path.paths));
            client.print_and_log("(%s) -> No effective route available for resume persistence; storing zero-hop route\n", client.gateway_id);
        }

        j["router_hop_count"] = this->router_path.hop_count;
        std::vector<std::string> hops;
        for (int i = 0; i < this->router_path.hop_count && (size_t)(i * 4 + 3) < sizeof(this->router_path.paths); ++i)
        {
            unsigned char *p = &this->router_path.paths[i * 4];
            std::ostringstream ss;
            ss << std::hex << std::uppercase << std::setfill('0') << std::setw(2) << (int)p[0] << std::setw(2) << (int)p[1] << std::setw(2) << (int)p[2] << std::setw(2) << (int)p[3];
            hops.push_back(ss.str());
        }
        j["router_paths"] = hops;

        // ========== Target MAC Addresses (uniquely identifies the meter) ==========
        std::string target_mac_str;
        {
            std::ostringstream ss;
            ss << std::hex << std::uppercase << std::setfill('0');
            for (int i = 0; i < 4; ++i)
                ss << std::setw(2) << (int)this->requested_target_device[i];
            target_mac_str = ss.str();
            j["requested_target_device"] = target_mac_str;
        }
        {
            std::ostringstream ss;
            ss << std::hex << std::uppercase << std::setfill('0');
            for (int i = 0; i < 8; ++i)
                ss << std::setw(2) << (int)this->ondemand_mac_addr[i];
            j["ondemand_mac_addr"] = ss.str();
        }

        // ========== Expected Response Header Snapshot ==========
        this->build_expected_response_header();
        uint16_t resp_len = this->rf_fuota_expected_resp_header[1] + 1;
        std::ostringstream hex_ss;
        hex_ss << std::hex << std::uppercase << std::setfill('0');

        for (int i = 0; i < resp_len; ++i)
        {
            hex_ss << std::setw(2) << (int)this->rf_fuota_expected_resp_header[i];
        }
        j["expected_resp_header_hex"] = hex_ss.str();

        // ========== Image Transfer Context (critical for exact resume) ==========
        j["image_tf_command_len_field"] = static_cast<int>(this->image_tf_command[1]);
        uint16_t img_tf_len = (uint16_t)(this->image_tf_command[1] + 1);
        std::ostringstream hex_tx;
        hex_tx << std::hex << std::uppercase << std::setfill('0');
        for (int i = 0; i < img_tf_len; ++i)
        {
            hex_tx << std::setw(2) << (int)this->image_tf_command[i];
        }
        j["image_tf_command_hex"] = hex_tx.str();

        j["command_length"] = static_cast<int>(this->command_length);
        j["total_firmware_size"] = static_cast<int>(this->total_firmwaresize);
        j["sector_value"] = static_cast<int>(this->sector_value);
        j["meter_max_sub_page_count"] = static_cast<int>(this->meter_max_sub_page_count);
        j["base_hdr_len"] = static_cast<int>(this->BASE_HDR_LEN);
        j["fuota_cmd_header_len"] = static_cast<int>(this->FUOTA_Cmd_Header_Len);
        j["fuota_resp_header_len"] = static_cast<int>(this->FUOTA_Resp_Header_Len);

        // ========== Retry Counters ==========
        j["fuota_imagetf_retry_count"] = this->fuota_imagetf_retry_count;
        j["using_alternate_path"] = this->using_alternate_path;

        // ========== Write JSON to file with meter serial/MAC in filename ==========
        // Filename format: <gateway>_<target_mac>_req_<requestid>.json
        // This ensures unique files per meter and allows easy lookup
        std::string fname = std::string(client.gateway_id) + "_" + target_mac_str + "_req_" + std::to_string(ondemand_request_id) + ".json";
        fs::path filep = dir / fname;
        std::ofstream ofs(filep.string());
        if (ofs)
        {
            ofs << j.dump(4);
            ofs.close();
            client.print_and_log("(%s) -> [PERSIST] Resume state saved: %s (state=%d, page=%d, subpage=%d, pos=%ld)\n",
                                 client.gateway_id, filep.c_str(), (int)this->ondemand_fuota_state,
                                 this->page_count, this->subpage_count, pos);
        }
        else
        {
            client.print_and_log("(%s) -> [ERROR] Failed to open resume file for writing: %s\n", client.gateway_id, filep.c_str());
        }
    }
    catch (const std::exception &ex)
    {
        client.print_and_log("(%s) -> [EXC] persist_fuota_resume_state failed: %s\n", client.gateway_id, ex.what());
    }
}

void Fuota::build_expected_response_header()
{
    memset(this->rf_fuota_expected_resp_header, 0, sizeof(this->rf_fuota_expected_resp_header));

    uint8_t *hdr = this->rf_fuota_expected_resp_header;

    // Fixed fields
    hdr[0] = 0x2E; // Start byte
    hdr[1] = 0x0E; // Length
    hdr[2] = 0x09; // Packet type
    hdr[3] = 0x00; // PAN ID
    hdr[4] = 0x00;

    // -------- Gateway ID parsing --------
    // gateway_id = "3CC1F601A3535435"

    std::string gw = client.gateway_id;

    auto hex_to_byte = [](const std::string &s)
    {
        return (uint8_t)strtol(s.c_str(), nullptr, 16);
    };

    // Last 2 bytes of gateway (positions 12-15)
    hdr[5] = hex_to_byte(gw.substr(12, 2));
    hdr[6] = hex_to_byte(gw.substr(14, 2));

    // Last 4 bytes of gateway (positions 8-15)
    for (int i = 0; i < 4; i++)
    {
        hdr[7 + i] = hex_to_byte(gw.substr(8 + (i * 2), 2));
    }

    // -------- Target Device --------
    for (int i = 0; i < 4; i++)
    {
        hdr[11 + i] = this->requested_target_device[i];
    }

    // Remaining bytes = 0 (already memset)
    // ✅ DEBUG HERE (BEST PLACE)
    std::ostringstream dbg;
    dbg << std::hex << std::uppercase << std::setfill('0');

    for (int i = 0; i < hdr[1] + 1; i++)
    {
        dbg << std::setw(2) << (int)hdr[i];
    }
    client.print_and_log("(%s) -> [DEBUG] Expected Resp Header Rebuilt: %s\n", client.gateway_id, dbg.str().c_str());
}

/*
 * Resume fuota invocation
 */
int Fuota::get_resumefuota_for_requestedfirmware_filepath(unsigned char *target_node, const std::string &fw_path, int reqid)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    namespace fs = std::experimental::filesystem;

    (void)target_node;
    (void)reqid;

    client.print_and_log("(%s) -> [RESUME] Firmware Path from DB: %s\n File from DB: %s\n", client.gateway_id, fw_path.c_str(), this->resume_file_name.c_str());

    std::string file_name = this->resume_file_name; // from DB
    if (file_name.empty())
    {
        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_SIZE_NULL, 0 /*success*/, reqid);
        client.print_and_log("(%s) -> [RESUME] No filename returned from DB!\n", client.gateway_id);
        this->waiting_for_response = false;
        this->stop_retry_context();
        this->handle_fuota_completion();
        return e_failure;
    }

    // Build DCU FUOTA folder path
    std::string base_dir = this->get_app_base_path();
    this->dcu_folder = base_dir + "/FUOTA/RF/" + client.gateway_id;
    client.print_and_log("(%s) -> Resume FUOTA folder: %s\n", client.gateway_id, this->dcu_folder.c_str());

    this->firmware_path.clear();

    fs::path candidate_path;
    if (!fw_path.empty())
    {
        candidate_path = fs::path(fw_path);
        if (candidate_path.is_relative())
        {
            candidate_path = fs::absolute(candidate_path);
        }
    }

    if (!candidate_path.empty() && fs::exists(candidate_path))
    {
        if (fs::is_regular_file(candidate_path))
        {
            this->firmware_path = candidate_path.string();
            this->resume_file_name = candidate_path.filename().string();
            client.print_and_log("(%s) -> [RESUME] Using provided fw_path as resume file: %s\n", client.gateway_id, this->firmware_path.c_str());
        }
        else if (fs::is_directory(candidate_path) && !file_name.empty())
        {
            fs::path fallback = candidate_path / file_name;
            if (fs::exists(fallback) && fs::is_regular_file(fallback))
            {
                this->firmware_path = fallback.string();
                client.print_and_log("(%s) -> [RESUME] Using provided fw_path directory with stored resume filename: %s\n", client.gateway_id, this->firmware_path.c_str());
            }
        }
    }

    if (this->firmware_path.empty())
    {
        // Build full firmware path from the stored resume file name
        this->firmware_path = this->dcu_folder + "/" + file_name;
        client.print_and_log("(%s) -> [RESUME] Using stored resume_file_name for resume file: %s\n", client.gateway_id, this->firmware_path.c_str());
    }

    // Validate existence
    if (!fs::exists(this->firmware_path))
    {
        client.print_and_log("(%s) -> [RESUME -> ERROR] Firmware not found: %s\n", client.gateway_id, this->firmware_path.c_str());
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*failure*/, reqid);
        // 06022026 - Marking resume request as failed
        client.FUOTA_flag = 0;
        this->resume_fuota_flag = false;
        // need to think about whether to mark as failure or just update status and exit gracefully without marking failure .
        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        this->resume_rollback_fuota_after_gateway_reconnection();
        return e_failure;
    }

    client.firmware_path = this->firmware_path;
    this->firmware_file = this->resume_file_name;

    auto has_valid_requested_target = [&]() -> bool
    {
        return requested_target_device[0] || requested_target_device[1] || requested_target_device[2] || requested_target_device[3];
    };

    auto parse_target_from_hex_string = [&](const std::string &hex) -> bool
    {
        std::string mac_hex = hex;
        if (mac_hex.length() == 16)
        {
            mac_hex = mac_hex.substr(8); // use last 4 bytes from an 8-byte MAC string
        }
        if (mac_hex.length() != 8)
            return false;

        unsigned char mac_bytes[4] = {0};
        Utility::ascii_hex_to_bin(mac_bytes, mac_hex.c_str(), mac_hex.length());
        if (mac_bytes[0] || mac_bytes[1] || mac_bytes[2] || mac_bytes[3])
        {
            memcpy(requested_target_device, mac_bytes, 4);
            return true;
        }
        return false;
    };

    bool route_target_used = false;
    if (this->current_target_route.route.hop_count > 0 && this->current_target_route.route.hop_count <= MAX_ROUTE_HOPS)
    {
        uint8_t path_target_mac[4] = {0};
        memcpy(path_target_mac, this->current_target_route.route.paths[this->current_target_route.route.hop_count - 1], 4);
        if (path_target_mac[0] || path_target_mac[1] || path_target_mac[2] || path_target_mac[3])
        {
            memcpy(requested_target_device, path_target_mac, 4);
            client.print_and_log("(%s) -> [RESUME] Target MAC set from current target route path = %02X:%02X:%02X:%02X\n",
                                 client.gateway_id,
                                 requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
            route_target_used = true;
        }
        else
        {
            client.print_and_log("(%s) -> [RESUME] Current route path invalid, unable to derive target MAC from route\n",
                                 client.gateway_id);
        }
    }

    if (!route_target_used && has_valid_requested_target())
    {
        client.print_and_log("(%s) -> [RESUME] Preserving requested_target_device from original command: %02X:%02X:%02X:%02X\n",
                             client.gateway_id,
                             requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
    }

    if (!route_target_used && !has_valid_requested_target() && this->resumed_target_mac[0] != '\0')
    {
        std::string resumed_hex(reinterpret_cast<char *>(this->resumed_target_mac));
        if (parse_target_from_hex_string(resumed_hex))
        {
            client.print_and_log("(%s) -> [RESUME] Target MAC restored from resumed_target_mac = %02X:%02X:%02X:%02X\n",
                                 client.gateway_id,
                                 requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
        }
        else
        {
            client.print_and_log("(%s) -> [RESUME] resumed_target_mac string invalid for target extraction: %s\n",
                                 client.gateway_id, resumed_hex.c_str());
        }
    }

    if (!route_target_used && !has_valid_requested_target())
    {
        // Extract target MAC from firmware filename only as a last resort.
        size_t us = this->firmware_file.find_last_of('_');
        size_t dot = this->firmware_file.find_last_of('.');
        if (us != std::string::npos && dot != std::string::npos && dot > us)
        {
            std::string mac_str = this->firmware_file.substr(us + 1, dot - us - 1);
            if (mac_str.length() == 8)
            {
                memset(requested_target_device, 0, 4);
                Utility::ascii_hex_to_bin(requested_target_device, mac_str.c_str(), mac_str.length());
                client.print_and_log("(%s) -> [RESUME] Resume fallback target MAC from filename = %02X:%02X:%02X:%02X\n",
                                     client.gateway_id,
                                     requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
            }
            else
            {
                client.print_and_log("(%s) -> [ERROR] Invalid MAC length in resume firmware filename: %s\n", client.gateway_id, mac_str.c_str());
            }
        }
        else
        {
            client.print_and_log("(%s) -> [ERROR-RESUME] Unable to extract target MAC from resume firmware filename\n", client.gateway_id);
        }
    }

    // Close previous file if any
    if (this->fouta_read_fd != nullptr)
    {
        fclose(this->fouta_read_fd);
        this->fouta_read_fd = nullptr;
    }

    // Open BIN file
    client.print_and_log("(%s) -> Opening firmware file for RESUME FUOTA: %s\n", client.gateway_id, this->firmware_path.c_str());
    this->fouta_read_fd = fopen(this->firmware_path.c_str(), "rb");
    if (!this->fouta_read_fd)
    {
        client.print_and_log("(%s) -> [RESUME -> FUOTA] Failed to open file:%d\n", client.gateway_id, strerror(errno));
        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_OPEN_FAILED, 0 /*failure*/, reqid);
        return e_failure;
    }
    else
    {
        client.print_and_log("(%s) -> Firmware file opened successfully for RESUME FUOTA\n", client.gateway_id);
        this->set_latest_firmware_path(this->firmware_path);
        this->total_firmwaresize = this->get_fw_size(this->firmware_path);

        client.print_and_log("(%s) -> Resume FUOTA %s → File Ready: %d bytes\n ", client.gateway_id, this->firmware_path.c_str(), this->total_firmwaresize);
        if (client.FUOTA_flag == 0)
        {
            client.FUOTA_flag = 1;
        }

        bool loaded_resume = this->load_persisted_fuota_resume_state(reqid);
        if (!loaded_resume)
        {
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
            client.print_and_log("(%s) -> [RESUME] No persisted resume state found; defaulting to GATEWAY_PATH_SILENCE\n", client.gateway_id);
            this->cansend_fuota_next_command(); // Start the FUOTA sequence from the beginning
        }
        else
        {
            client.print_and_log("(%s) -> [RESUME] Persisted FUOTA state restored; will continue from state=%u\n", client.gateway_id, this->ondemand_fuota_state);

            switch (this->ondemand_fuota_state)
            {
            case FUOTA_STATE::GATEWAY_PATH_SILENCE:
                client.print_and_log("(%s) -> [RESUME] Resuming from GATEWAY_PATH_SILENCE\n", client.gateway_id);
                break;
            case FUOTA_STATE::TARGET_NODE_SILENCE:
                client.print_and_log("(%s) -> [RESUME] Resuming from TARGET_NODE_SILENCE\n", client.gateway_id);
                break;
            case FUOTA_STATE::PARENT_READ_TARGET_NODE:
                client.print_and_log("(%s) -> [RESUME] Resuming from PARENT_READ_TARGET_NODE\n", client.gateway_id);
                break;
            case FUOTA_STATE::PARENT_SET_TARGET_NODE:
                client.print_and_log("(%s) -> [RESUME] Resuming from PARENT_SET_TARGET_NODE\n", client.gateway_id);
                break;
            case FUOTA_STATE::NETWORK_SILENCE:
                client.print_and_log("(%s) -> [RESUME] Resuming from NETWORK_SILENCE\n", client.gateway_id);
                break;
            case FUOTA_STATE::SECTOR_READ:
                client.print_and_log("(%s) -> [RESUME] Resuming from SECTOR_READ\n", client.gateway_id);
                break;
            case FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT:
                client.print_and_log("(%s) -> [RESUME] Resuming from FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);
                break;
            case FUOTA_STATE::ERASE_FLASH:
                client.print_and_log("(%s) -> [RESUME] Resuming from ERASE_FLASH\n", client.gateway_id);
                break;
            case FUOTA_STATE::FW_IMAGE_TRANSFER:
                client.print_and_log("(%s) -> [RESUME] Resuming from IMAGE_TRANSFER (page=%d, subpage=%d)\n", client.gateway_id, this->page_count, this->subpage_count);
                break;

            case FUOTA_STATE::LAST_UPDATE_FWIMAGE_OF_SECTORCOUNT:
                client.print_and_log("(%s) -> [RESUME] Resuming from LAST_UPDATE_FWIMAGE_OF_SECTORCOUNT\n", client.gateway_id);
                break;
            case FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER:
                client.print_and_log("(%s) -> [RESUME] Resuming from FW_IMAGE_ENDOF_PAGE_TRANSFER\n", client.gateway_id);
                break;
            case FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE:
                client.print_and_log("(%s) -> [RESUME] Resuming from NEW_FWIMAGE_CRC_CALCULATE\n", client.gateway_id);
                break;
            case FUOTA_STATE::ACTIVATE_NEW_FWIMAGE:
                client.print_and_log("(%s) -> [RESUME] Resuming from ACTIVATE_NEW_FWIMAGE\n", client.gateway_id);
                break;
            case FUOTA_STATE::SEND_ACTIVATE_CMD:
                client.print_and_log("(%s) -> [RESUME] Resuming from SEND_ACTIVATE_CMD\n", client.gateway_id);
                break;
            default:
                client.print_and_log("(%s) -> [RESUME] Unexpected state=%u\n", client.gateway_id, this->ondemand_fuota_state);
                break;
            }
            this->cansend_fuota_next_command(); // Continue the FUOTA sequence from the restored state
        }
    }
    return e_success_0;
}

/*
 *
 */
bool Fuota::load_persisted_fuota_resume_state(int request_id)
{
    client.print_and_log("(%s) -> Function: %s request_id=%d\n", client.gateway_id, __FUNCTION__, request_id);
    namespace fs = std::experimental::filesystem;

    if (request_id < 0)
    {
        client.print_and_log("(%s) -> [RESUME] Invalid request_id=%d\n", client.gateway_id, request_id);
        return false;
    }

    std::string base = this->get_app_base_path();
    fs::path dir = fs::path(base) / "FUOTA" / "resume";
    if (!fs::exists(dir) || !fs::is_directory(dir))
    {
        client.print_and_log("(%s) -> [RESUME] Resume directory missing: %s\n", client.gateway_id, dir.c_str());
        return false;
    }

    auto find_resume_file = [&](fs::path &out_path) -> bool
    {
        if (!this->resume_file_name.empty())
        {
            std::string target_mac;
            size_t us = this->resume_file_name.find_last_of('_');
            size_t dot = this->resume_file_name.find_last_of('.');
            if (us != std::string::npos && dot != std::string::npos && dot > us)
            {
                target_mac = this->resume_file_name.substr(us + 1, dot - us - 1);
            }
            if (!target_mac.empty())
            {
                std::string file_name = std::string(client.gateway_id) + "_" + target_mac + "_req_" + std::to_string(request_id) + ".json";
                fs::path candidate = dir / file_name;
                if (fs::exists(candidate) && fs::is_regular_file(candidate))
                {
                    out_path = candidate;
                    return true;
                }
            }
        }

        std::string suffix = "_req_" + std::to_string(request_id) + ".json";
        for (auto &entry : fs::directory_iterator(dir))
        {
            std::error_code ec;
            if (!fs::is_regular_file(entry.path(), ec) || ec)
                continue;
            std::string filename = entry.path().filename().string();
            if (filename.find(suffix) != std::string::npos && filename.rfind(std::string(client.gateway_id) + "_", 0) == 0)
            {
                out_path = entry.path();
                return true;
            }
        }
        return false;
    };

    fs::path json_path;
    if (!find_resume_file(json_path))
    { // normal case, we should not find a matching resume JSON file for the given request_id not a rf device timeout resume operation
        client.print_and_log("(%s) -> [RESUME] No matching resume JSON file found for request %d\n", client.gateway_id, request_id);
        return false;
    }

    std::ifstream ifs(json_path.string());
    if (!ifs)
    {
        client.print_and_log("(%s) -> [RESUME] Failed to open resume JSON: %s\n", client.gateway_id, json_path.c_str());
        return false;
    }

    nlohmann::json j;
    try
    {
        ifs >> j;
    }
    catch (const std::exception &ex)
    {
        client.print_and_log("(%s) -> [RESUME] JSON parse error: %s\n", client.gateway_id, ex.what());
        return false;
    }

    this->ondemand_fuota_state = static_cast<unsigned int>(j.value("ondemand_state", static_cast<int>(FUOTA_STATE::GATEWAY_PATH_SILENCE)));
    int loaded_resume_state = this->ondemand_fuota_state;

    client.print_and_log("(%s) -> [RESUME] Restored ondemand_fuota_state = %d, resume state: %s\n", client.gateway_id, this->ondemand_fuota_state, this->resume_fuota_flag == 0 ? "Pending" : "resume");

    // 09082026 - If the persisted resume is being loaded for a requeued request,
    // route through Gateway Silence and Entire Network Silence when the saved
    // state is already in FW_IMAGE_TRANSFER or beyond.
    if (!this->resume_fuota_flag)
    {
        if (loaded_resume_state >= FUOTA_STATE::FW_IMAGE_TRANSFER)
        {
            client.print_and_log("(%s) -> [RESUME] Re-enqueued request loaded from saved state %d >= FW_IMAGE_TRANSFER; enabling entire-network-silence resume path\n", client.gateway_id, loaded_resume_state);
            this->rfdevicetimeout_resume = true;
        }
        else
        {
            client.print_and_log("(%s) -> [RESUME] Re-enqueued request loaded from saved state %d; using normal gateway-silence resume path\n", client.gateway_id, loaded_resume_state);
            this->rfdevicetimeout_resume = false;
        }
        this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
    }

    this->page_count = j.value("current_page", this->page_count);
    this->subpage_count = j.value("current_subpage", this->subpage_count);
    this->flash_page = j.value("total_pages", this->flash_page);
    this->flash_sub_page = j.value("total_subpages", this->flash_sub_page);

    long long saved_pos = j.value("saved_file_position", -1LL);
    if (saved_pos >= 0)
    {
        this->saved_position = static_cast<long>(saved_pos);
        this->resume_from_lastleft = true;
        if (this->fouta_read_fd)
        {
            if (fseeko(this->fouta_read_fd, this->saved_position, SEEK_SET) == 0)
            {
                client.print_and_log("(%s) -> [RESUME] Seeked firmware file to persisted position: %ld\n", client.gateway_id, this->saved_position);
            }
            else
            {
                client.print_and_log("(%s) -> [RESUME] Failed to seek firmware file: %s\n", client.gateway_id, strerror(errno));
            }
        }
    }

    if (j.contains("router_hop_count") && j["router_hop_count"].is_number_integer())
    {
        int hopcnt = j["router_hop_count"].get<int>();
        this->router_path.hop_count = static_cast<unsigned char>(hopcnt);
        client.print_and_log("(%s) -> [RESUME] Restored router_hop_count = %d, copied from JSON:%d\n", client.gateway_id, this->router_path.hop_count, hopcnt);
        if (j.contains("router_paths") && j["router_paths"].is_array())
        {
            size_t idx = 0;
            for (auto &item : j["router_paths"])
            {
                if (!item.is_string() || idx >= sizeof(this->router_path.paths))
                    break;
                std::string hex = item.get<std::string>();
                if (hex.length() != 8)
                    continue;
                for (int b = 0; b < 4; ++b)
                {
                    unsigned int value = 0;
                    std::stringstream ss;
                    ss << std::hex << hex.substr(b * 2, 2);
                    ss >> value;
                    this->router_path.paths[idx++] = static_cast<unsigned char>(value);
                }
            }
        }

        bool has_valid_route = false;
        for (int i = 0; i < this->router_path.hop_count && i < MAX_ROUTE_HOPS; ++i)
        {
            unsigned char *p = &this->router_path.paths[i * 4];
            const bool has_nonzero_bytes = (p[0] != 0x00 || p[1] != 0x00 || p[2] != 0x00 || p[3] != 0x00);
            if (has_nonzero_bytes)
            {
                has_valid_route = true;
                break;
            }
        }
        if (!has_valid_route)
        {
            client.print_and_log("(%s) -> [RESUME] Restored route is invalid or missing; clearing restored router path\n", client.gateway_id);
            this->router_path.hop_count = 0;
            memset(this->router_path.paths, 0, sizeof(this->router_path.paths));
        }

        router_path_t *resume_route = reinterpret_cast<router_path_t *>(this->current_fuota_route);
        memset(resume_route, 0, sizeof(router_path_t));
        if (this->router_path.hop_count > 0)
        {
            for (int i = 0; i < this->router_path.hop_count && i < MAX_ROUTE_HOPS; ++i)
            {
                memcpy(resume_route->paths[i], &this->router_path.paths[i * 4], 4);
            }
            resume_route->hop_count = this->router_path.hop_count;
            client.print_and_log("(%s) -> [RESUME] Copied restored route into current_fuota_route (hop_count=%u)\n",
                                 client.gateway_id, resume_route->hop_count);
        }
    }

    if (j.contains("requested_target_device") && j["requested_target_device"].is_string())
    {
        std::string mac = j["requested_target_device"].get<std::string>();
        if (mac.length() == 8)
        {
            for (int i = 0; i < 4; ++i)
            {
                unsigned int byte = 0;
                std::stringstream ss;
                ss << std::hex << mac.substr(i * 2, 2);
                ss >> byte;
                this->requested_target_device[i] = static_cast<unsigned char>(byte);
            }
        }
    }

    if (j.contains("ondemand_mac_addr") && j["ondemand_mac_addr"].is_string())
    {
        std::string mac = j["ondemand_mac_addr"].get<std::string>();
        size_t expected = sizeof(this->ondemand_mac_addr);
        if (mac.length() == expected * 2)
        {
            for (size_t i = 0; i < expected; ++i)
            {
                unsigned int byte = 0;
                std::stringstream ss;
                ss << std::hex << mac.substr(i * 2, 2);
                ss >> byte;
                this->ondemand_mac_addr[i] = static_cast<unsigned char>(byte);
            }
        }
    }

    this->build_expected_response_header();

    if (j.contains("image_tf_command_hex") && j["image_tf_command_hex"].is_string())
    {
        std::string hex = j["image_tf_command_hex"].get<std::string>();
        size_t byte_count = hex.length() / 2;
        size_t max_bytes = std::min(byte_count, sizeof(this->image_tf_command));

        for (size_t i = 0; i < max_bytes; ++i)
        {
            unsigned int byte = 0;
            std::stringstream ss;
            ss << std::hex << hex.substr(i * 2, 2);
            ss >> byte;
            this->image_tf_command[i] = static_cast<unsigned char>(byte);
        }

        // Clamp the restored length field to the valid command buffer size.
        if (this->image_tf_command[1] > static_cast<unsigned char>(sizeof(this->image_tf_command) - 1))
        {
            client.print_and_log("(%s) -> [WARN] Restored image_tf_command length field overflow (%d), clamping to %zu\n",
                                 client.gateway_id, this->image_tf_command[1], sizeof(this->image_tf_command) - 1);
            this->image_tf_command[1] = static_cast<unsigned char>(sizeof(this->image_tf_command) - 1);
        }

        // Clear any leftover tail bytes to avoid stale data in the buffer.
        if (max_bytes < sizeof(this->image_tf_command))
            memset(&this->image_tf_command[max_bytes], 0, sizeof(this->image_tf_command) - max_bytes);

        client.print_and_log("(%s) -> [DEBUG] image_tf_command restored (%zu bytes), reported len=%d\n", client.gateway_id, max_bytes, this->image_tf_command[1]);
    }

    std::ostringstream dbg;
    dbg << std::hex << std::uppercase << std::setfill('0');
    size_t dbg_print = std::min<size_t>(17, sizeof(this->image_tf_command));
    for (size_t i = 0; i < dbg_print; ++i)
    {
        dbg << std::setw(2) << (int)this->image_tf_command[i];
    }
    client.print_and_log("(%s) -> [DEBUG] image_tf_command (first %zuB): %s\n", client.gateway_id, dbg_print, dbg.str().c_str());

    if (j.contains("command_length") && j["command_length"].is_number_integer())
    {
        this->command_length = static_cast<unsigned char>(j["command_length"].get<int>());
        client.print_and_log("(%s) -> [DEBUG] command_length restored: %u\n", client.gateway_id, this->command_length);
    }

    if (j.contains("total_firmware_size") && j["total_firmware_size"].is_number_integer())
    {
        this->total_firmwaresize = static_cast<unsigned int>(j["total_firmware_size"].get<int>());
        client.print_and_log("(%s) -> [DEBUG] total_firmwaresize restored: %u\n", client.gateway_id, this->total_firmwaresize);
    }

    if (j.contains("sector_value") && j["sector_value"].is_number_integer())
    {
        this->sector_value = static_cast<unsigned int>(j["sector_value"].get<int>());
        client.print_and_log("(%s) -> [DEBUG] sector_value restored: %u\n", client.gateway_id, this->sector_value);
    }

    if (j.contains("meter_max_sub_page_count") && j["meter_max_sub_page_count"].is_number_integer())
    {
        this->meter_max_sub_page_count = static_cast<unsigned int>(j["meter_max_sub_page_count"].get<int>());
        client.print_and_log("(%s) -> [DEBUG] meter_max_sub_page_count restored: %u\n", client.gateway_id, this->meter_max_sub_page_count);
    }

    if (j.contains("base_hdr_len") && j["base_hdr_len"].is_number_integer())
    {
        this->BASE_HDR_LEN = static_cast<uint8_t>(j["base_hdr_len"].get<int>());
        client.print_and_log("(%s) -> [DEBUG] BASE_HDR_LEN restored: %u\n", client.gateway_id, this->BASE_HDR_LEN);
    }

    if (j.contains("fuota_cmd_header_len") && j["fuota_cmd_header_len"].is_number_integer())
    {
        this->FUOTA_Cmd_Header_Len = static_cast<unsigned char>(j["fuota_cmd_header_len"].get<int>());
        client.print_and_log("(%s) -> [DEBUG] FUOTA_Cmd_Header_Len restored: %u\n", client.gateway_id, this->FUOTA_Cmd_Header_Len);
    }

    if (j.contains("fuota_resp_header_len") && j["fuota_resp_header_len"].is_number_integer())
    {
        this->FUOTA_Resp_Header_Len = static_cast<unsigned char>(j["fuota_resp_header_len"].get<int>());
        client.print_and_log("(%s) -> [DEBUG] FUOTA_Resp_Header_Len restored: %u\n", client.gateway_id, this->FUOTA_Resp_Header_Len);
    }

    if (j.contains("fuota_imagetf_retry_count") && j["fuota_imagetf_retry_count"].is_number_integer())
    {
        this->fuota_imagetf_retry_count = j["fuota_imagetf_retry_count"].get<int>();
        client.print_and_log("(%s) -> [DEBUG] fuota_imagetf_retry_count restored: %d\n", client.gateway_id, this->fuota_imagetf_retry_count);
    }
    if (j.contains("using_alternate_path") && j["using_alternate_path"].is_boolean())
    {
        this->using_alternate_path = j["using_alternate_path"].get<bool>();
        client.print_and_log("(%s) -> [DEBUG] using_alternate_path restored: %s\n", client.gateway_id, this->using_alternate_path ? "true" : "false");
    }

    client.print_and_log("(%s) -> [RESUME] Loaded resume JSON: %s state=%u page=%d subpage=%d pos=%lld\n", client.gateway_id, json_path.c_str(), this->ondemand_fuota_state, this->page_count, this->subpage_count, saved_pos);
    return true;
}

int Fuota::comparision_of_firmware_from_meterdetails_and_from_latest_uploaded_firmware(unsigned char *data)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    unsigned char query_buff[1024] = {0};
    unsigned char old_firmware_read[200] = {0};
    unsigned char latest_firmware_read[200] = {0};

    this->target_node_mac_address();
    memcpy(this->current_fuota_target_mac, this->ondemand_mac_addr, 8);

    client.print_and_log("(%s) -> target Mac address: ", client.gateway_id);
    for (int i = 0; i < 8; i++)
    {
        client.print_and_log("%02X ", this->current_fuota_target_mac[i]);
    }
    client.print_and_log("\n");

    memset(&old_firmware_read[0], 0, sizeof(old_firmware_read));
    client.get_rf_internal_firmware_version_from_meter_details((char *)query_buff, (unsigned char *)client.gateway_id, this->current_fuota_target_mac, (char *)old_firmware_read);
    int length = data[1];
    if (length < 0)
    {
        return e_failure;
    }
    if (client.hop_count == 0)
    {
        client.hop_count = 1; // for self node hop index 00
    }

    int offset = 10 /*st,len,pkttype,src*/ + (client.hop_count * 4) + 2 /*success byte*/;

    int fw_newlen = length - (offset - 1);
    client.print_and_log("(%s) -> fw_newlen: %d\n", client.gateway_id, fw_newlen);
    if (fw_newlen <= 0)
    {
        return e_failure;
    }
    memcpy(&latest_firmware_read[0], data + offset, fw_newlen);

    int j = 0;
    for (int i = 0; i < fw_newlen; i++)
    {
        if (isprint(data[offset + i]))
        {
            latest_firmware_read[j++] = data[offset + i];
        }
    }
    latest_firmware_read[j] = '\0';

    if (strcmp((char *)old_firmware_read, (char *)latest_firmware_read) != 0)
    {
        client.print_and_log("(%s) -> Uploaded Firmware is Different\n", client.gateway_id);
        client.print_and_log("(%s) -> NEW FIRMWARE: %s\n", client.gateway_id, latest_firmware_read);

        // Update DB with latest firmware
        client.update_rf_internal_firmwareversion_to_meterdetails_upon_fuota((char *)query_buff, (unsigned char *)client.gateway_id, this->current_fuota_target_mac, (char *)latest_firmware_read);
    }
    else
    {
        client.print_and_log("(%s) -> Uploaded Firmware is SAME as existing version\n", client.gateway_id);
    }

    return e_success_0;
}

/*
 * Trying of alternate route with same hop at fuota image transfer state
 */

bool Fuota::prepare_alternate_sameroute_retry(uint8_t *payload, uint16_t payload_len)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (!payload || payload_len == 0)
    {
        client.print_and_log("(%s) -> ERROR: Empty payload for alternate retry\n", client.gateway_id);
        return false;
    }

    cntx.retry_count = 0;

    this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 1, this->current_active_request_id.load());

    /* Extract router count from current TX frame */
    uint8_t router_count = this->client_tx_buffer[12];

    if (router_count == 0 || router_count == 1) // 03022026
    {
        client.print_and_log("(%s) -> No routers in current path (router_count=%d), skipping alternate retry\n", client.gateway_id, router_count);
        client.print_Tx_Rx("Current TX buffer for reference", this->client_tx_buffer, payload_len);
        // Return false to signal alternate not available
        // Caller will handle abort/completion
        return false;
    }

    /* Extract LAST router MAC (4 bytes) */
    size_t offset = 13;
    unsigned char last_router_mac[4] = {0};

    for (uint8_t i = 0; i < router_count; i++)
    {
        memcpy(last_router_mac, &this->client_tx_buffer[offset], 4);
        offset += 4;
    }

    client.print_and_log("(%s) -> Last Router MAC = %02X%02X%02X%02X\n", client.gateway_id, last_router_mac[0], last_router_mac[1], last_router_mac[2], last_router_mac[3]);
    client.print_Tx_Rx("Current TX buffer for reference", this->client_tx_buffer, payload_len);

    /* Build target MAC (DCU + last router) */
    this->target_node_mac_address();

    /* Build alternate route ONLY if same hop_count exists */
    if (!this->build_alternateroute_image_transfer(ondemand_mac_addr, router_count))
    {
        client.print_and_log("(%s) -> Alternate sameroute not found\n", client.gateway_id);
        // Return false to signal alternate not available
        // Caller will handle abort/completion
        return false;
    }

    /* Rebuild TX buffer using SAME payload */
    const uint8_t *inner_payload2 = nullptr;
    int inner_len2 = 0;
    if (payload_len > 13 && payload[0] == HES_START_BYTE)
    {
        if (!this->extract_payload_from_tx(payload, payload_len, (uint8_t **)&inner_payload2, (uint16_t *)&inner_len2))
        {
            client.print_and_log("(%s) -> ERROR: failed to extract inner payload from PMESH frame for same-route\n", client.gateway_id);
            return false;
        }
        client.print_and_log("(%s) -> Extracted inner payload (len=%d) for same-route alternate retry\n", client.gateway_id, inner_len2);
    }
    else
    {
        inner_payload2 = payload;
        inner_len2 = payload_len;
        inner_len2 += 1; // 07052026 Include checksum to match primary extraction
    }

    uint8_t pkt_type2 = FUOTA_DATA_QUERY;
    if (payload_len > 2 && payload[0] == HES_START_BYTE)
    {
        pkt_type2 = payload[2];
    }
    else if (inner_len2 > 2)
    {
        pkt_type2 = FUOTA_DATA_QUERY;
    }

    std::vector<uint8_t> inner_copy2(inner_payload2, inner_payload2 + inner_len2);
    int len = this->update_client_tx_buffer_with_route(this->client_tx_buffer, inner_copy2.data(), inner_len2, pkt_type2);

    // 28042026 Update image_tf_command with the new alternate route header
    this->update_fuota_image_transfer_tx_buff();

    memcpy(this->current_fuota_command, this->client_tx_buffer, len);
    for (int i = 0; i < len; i++)
    {
        client.print_and_log("%02X ", this->client_tx_buffer[i]);
    }
    client.print_and_log("\n");
    for (int i = 0; i < len; i++)
    {
        client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
    }
    client.print_Tx_Rx("\n");

    client.print_and_log("(%s) -> Alternate FUOTA route prepared (len = %d, alt_retry = %d)\n", client.gateway_id, len, cntx.alternate_retry);
    return true;
}

bool Fuota::build_alternateroute_image_transfer(unsigned char *target_mac, uint8_t router_count)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (!target_mac)
        return false;

    char qbuf[1024] = {0};
    char target_mac_hex[17] = {0};

    /* Convert binary target_mac (8 bytes) to hex string (16 chars) for DB query */
    snprintf(target_mac_hex, sizeof(target_mac_hex), "%02X%02X%02X%02X%02X%02X%02X%02X",
             target_mac[0], target_mac[1], target_mac[2], target_mac[3],
             target_mac[4], target_mac[5], target_mac[6], target_mac[7]);

    client.print_and_log("(%s) -> Querying alternate routes for target_mac: %s\n", client.gateway_id, target_mac_hex);

    this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 1 /*success*/, this->current_active_request_id.load());

    int rc = client.getalternate_source_route_network_from_db(qbuf, (unsigned char *)client.gateway_id, (unsigned char *)target_mac_hex, this);

    if (rc != SUCCESS && rc != e_success_0 && rc != 0)
    {
        client.print_and_log("(%s) -> ERROR: getalternate_source_route_network_from_db returned %d\n", client.gateway_id, rc);
        this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0 /*failure*/, this->current_active_request_id.load());
        return false;
    }

    if (!this->alternatepaths)
    {
        client.print_and_log("(%s) -> No alternate paths in DB\n", client.gateway_id);
        cntx.alternate_retry = cntx.alternate_maxcnt; // Mark alternate exhausted
        cntx.retry_count = cntx.max_retries;          // Mark primary exhausted
        return false;
    }

    /* Select alternate path with SAME hop_count */
    alternate_path_info *cur = this->alternatepaths.get();
    alternate_path_info *chosen = nullptr;

    auto build_route_key = [&](const alternate_path_info *path_info)
    {
        std::vector<uint8_t> key;
        key.reserve(1 + path_info->hop_count * 4);
        key.push_back(path_info->hop_count);
        key.insert(key.end(), path_info->route_path, path_info->route_path + path_info->hop_count * 4);
        client.print_and_log("(%s) -> Built route key for hop_count=%d: ", client.gateway_id, path_info->hop_count);
        for (const auto &byte : key)
        {
            client.print_and_log("%02X", byte);
        }
        client.print_and_log("\n");
        return key;
    };

    auto is_route_used = [&](const std::vector<uint8_t> &key)
    {
        for (const auto &used_key : this->cntx.alternate_route_keys)
        {
            if (used_key == key)
                return true;
        }
        return false;
    };

    while (cur)
    {
        if (cur->hop_count == router_count)
        {
            std::vector<uint8_t> candidate_key = build_route_key(cur);
            if (is_route_used(candidate_key))
            {
                client.print_and_log("(%s) -> Skipping already attempted alternate path with hop_count=%d\n", client.gateway_id, router_count);
                cur = cur->next.get();
                continue;
            }
            chosen = cur;
            this->cntx.alternate_route_keys.push_back(std::move(candidate_key));
            this->cntx.alternate_route_retry++;
            break;
        }
        cur = cur->next.get();
    }

    if (!chosen)
    {
        client.print_and_log("(%s) -> No new alternate path with hop_count=%d\n", client.gateway_id, router_count);
        return false;
    }

    /* Copy chosen route */
    router_path_t *dst = (router_path_t *)this->current_fuota_route;
    memset(dst, 0, sizeof(router_path_t));

    size_t bytes_to_copy = chosen->hop_count * 4;
    if (bytes_to_copy > sizeof(dst->paths))
        bytes_to_copy = sizeof(dst->paths);

    memcpy(dst->paths, chosen->route_path, bytes_to_copy);
    dst->hop_count = chosen->hop_count;

    memcpy(this->current_fuota_target_mac, chosen->meter_mac_address, 8);

    /* Debug print */
    client.print_and_log("(%s) -> Selected alternate path: ", client.gateway_id);
    for (int i = 0; i < dst->hop_count; i++)
    {
        client.print_and_log("[%02X%02X%02X%02X] ",
                             dst->paths[i][0],
                             dst->paths[i][1],
                             dst->paths[i][2],
                             dst->paths[i][3]);
    }
    client.print_and_log("\n");

    client.print_Tx_Rx("(%s) -> Selected alternate path: ", client.gateway_id);
    for (int i = 0; i < dst->hop_count; i++)
    {
        client.print_Tx_Rx("[%02X%02X%02X%02X] ",
                           dst->paths[i][0],
                           dst->paths[i][1],
                           dst->paths[i][2],
                           dst->paths[i][3]);
    }
    client.print_Tx_Rx("\n");
    return true;
}

//---------not using to decide silenceing nodes 70% then only fuota update else drop out the request--

StepStat Fuota::execute_silence_state_for_all_nodes(int state)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    StepStat stat{};
    stat.total = node_list.size();

    for (auto &node : node_list)
    {
        (void)node;
        bool node_ok = false;

        for (int attempt = 1; attempt <= MAX_NODE_RETRIES; attempt++)
        {
            // set_current_target_node(node);
            network_silence_state = state;

            //  client.print_and_log("(%s) State %d → Node %s (Attempt %d)\n", client.gateway_id, state, node.node_id.c_str(), attempt);

            if (build_and_store_fuota_cmd() < 0)
                continue;

            bool wsr = wait_for_socket_response(12);
            if (wsr)
            {
                node_ok = true;
                reset_response_failure_tracking(); // Reset counters on success
                break;
            }
            else
            {
                client.print_and_log("(%s) -> wait_for_socket_response failed with result %d\n", client.gateway_id, static_cast<int>(this->last_wait_result));
                switch (this->last_wait_result)
                {
                case WaitForSocketResult::WSR_POLL_TIMEOUT:
                    // Retryable: allow next attempt immediately
                    track_response_failure("POLL_TIMEOUT");
                    client.print_and_log("(%s) -> Retryable wait result (POLL_TIMEOUT), will retry (attempt %d)\n", client.gateway_id, attempt + 1);
                    continue;
                case WaitForSocketResult::WSR_DEVICE_TIMEOUT:
                    // Retryable: allow next attempt immediately
                    track_response_failure("DEVICE_TIMEOUT");
                    client.print_and_log("(%s) -> Retryable wait result (DEVICE_TIMEOUT), will retry (attempt %d)\n", client.gateway_id, attempt + 1);
                    continue;
                case WaitForSocketResult::WSR_IN_PROGRESS_EXHAUSTED:
                    // Retryable: allow next attempt immediately
                    track_response_failure("IN_PROGRESS");
                    client.print_and_log("(%s) -> Retryable wait result (IN_PROGRESS_EXHAUSTED), will retry (attempt %d)\n", client.gateway_id, attempt + 1);
                    continue;
                default:
                    // Non-retryable: stop retrying this node and move to next
                    track_response_failure("INVALID_RESPONSE");
                    client.print_and_log("(%s) -> Non-retryable wait result, skipping further attempts for this node\n", client.gateway_id);
                    break;
                }
            }
        }

        if (node_ok)
            stat.success++;
    }
    return stat;
}

//--------- not using to decide silenceing nodes 70% then only fuota update else drop out the request--
int Fuota::execute_fuotasequence_to_silencenetwork()
{
    client.print_and_log("(%s) → Execute FUOTA Silence Sequence START\n", client.gateway_id);

    std::vector<int> fuota_states =
        {
            PATH_SILENCE_STATE::AT_FUOTA_ENABLE,
        };

    for (auto state : fuota_states)
    {
        client.print_and_log("[FUOTA] Executing silence state %d\n", state);

        StepStat stat = execute_silence_state_for_all_nodes(state);

        float percent = (stat.total == 0) ? 0.0f : (stat.success * 100.0f) / stat.total;

        client.print_and_log("[FUOTA] State %d result: %d/%d (%.2f%%)\n", state, stat.success, stat.total, percent);

        if (percent < MIN_SUCCESS_PERCENT)
        {
            client.print_and_log("[FUOTA][ABORT] State %d failed (%.2f%% < %.2f%%)\n", state, percent, MIN_SUCCESS_PERCENT);

            ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
            return e_failure;
        }

        client.print_and_log("[FUOTA] State %d PASSED — continuing\n", state);
    }

    client.print_and_log("(%s) → FUOTA Silence Sequence COMPLETED\n", client.gateway_id);

    return e_success_1;
}

int Fuota::resume_rollback_fuota_after_gateway_reconnection()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (client.fetch_path_record_from_src_route_network_db(client.gateway_id) == FAILURE)
    {
        client.print_and_log("(%s) -> Failed to fetch path record from src route network db\n", client.gateway_id);
    }

    if (client.check_for_unsilenced_nodes(client.gateway_id) == SUCCESS)
    {
        if (client.unsilence_network() == (bool)FAILURE) // Read NP data from DB at initial connection
        {
            client.insert_update_hes_nms_sync_time(client.gateway_id, 0);
            return FAILURE;
        }
    }
    if (client.is_NP_data_available(client.gateway_id) == SUCCESS)
    {
        if (client.pull_NP_at_init_con() == FAILURE) // Read NP data from DB at initial connection
        {
            client.insert_update_hes_nms_sync_time(client.gateway_id, 0);
            return FAILURE;
        }
    }
    if (client.check_for_scalar_profile(client.gateway_id))
    {
        if (client.pull_scalar_profile() == FAILURE)
        {
            client.insert_update_hes_nms_sync_time(client.gateway_id, 0);
            return FAILURE;
        }
    }

    client.create_mqtt_client();
    return SUCCESS;
}

// Helper for validating target node silence response
bool Fuota::validate_target_node_silence_response(const uint8_t *response, const router_path_t *route, const uint8_t *requested_target_device)
{
    // Extract source MAC from response (bytes 7-10)
    uint8_t response_source_mac[4];
    memcpy(response_source_mac, &response[7], 4);
    client.print_and_log("(%s) -> Validating silence response: source MAC = %02X%02X%02X%02X\n", client.gateway_id, response_source_mac[0], response_source_mac[1], response_source_mac[2], response_source_mac[3]);

    // Extract destination MAC from response (bytes 11-14)
    uint8_t response_dest_mac[4];
    memcpy(response_dest_mac, &response[11], 4);
    client.print_and_log("(%s) -> Validating silence response: dest MAC = %02X%02X%02X%02X\n", client.gateway_id, response_dest_mac[0], response_dest_mac[1], response_dest_mac[2], response_dest_mac[3]);

    // Use the remembered requested_target_mac for comparison
    const uint8_t *authoritative_target_mac = this->requested_target_mac;

    // Validate route and expected MAC
    if (route && route->hop_count > 0)
    {
        uint8_t expected_last_router_mac[4] = {0};
        memset(expected_last_router_mac, 0, sizeof(expected_last_router_mac));

        memcpy(expected_last_router_mac, route->paths[route->hop_count - 1], 4);
        // If route final hop does not match authoritative target, correct it
        if (memcmp(expected_last_router_mac, authoritative_target_mac, 4) != 0)
        {
            memcpy(expected_last_router_mac, authoritative_target_mac, 4);
        }
        client.print_and_log("(%s) -> Validating silence response: expected last router MAC = %02X%02X%02X%02X\n", client.gateway_id, expected_last_router_mac[0], expected_last_router_mac[1], expected_last_router_mac[2], expected_last_router_mac[3]);

        // Accept if response source matches expected last router MAC
        if (memcmp(response_source_mac, expected_last_router_mac, 4) == 0 && memcmp(this->addr_check_buffer, expected_last_router_mac, 4) == 0)
        {
            client.print_and_log("(%s) -> Silence response VALIDATED successfully\n", client.gateway_id);
            return true;
        }
    }
    // Accept direct gateway path (hop_count==0) or fallback
    return false;
}

// Categorize target node silence response failures (05052026)
ResponseFailureType Fuota::categorize_silence_response_failure(const uint8_t *response, int response_len, uint8_t expected_pkt_type, bool socket_timeout)
{
    client.print_and_log("(%s) -> Function: %s (socket_timeout=%d, response_len=%d)\n",
                         client.gateway_id, __FUNCTION__, socket_timeout ? 1 : 0, response_len);

    // Case 1: Explicit socket timeout flag from write_to_client
    if (socket_timeout)
    {
        client.print_and_log("(%s) -> [FAILURE_TYPE] NO_RESPONSE - Explicit socket timeout\n", client.gateway_id);
        return ResponseFailureType::NO_RESPONSE;
    }

    // Case 2: No response data received (implicit timeout)
    if (response == nullptr || response_len == 0)
    {
        client.print_and_log("(%s) -> [FAILURE_TYPE] NO_RESPONSE - Empty/null response (implicit timeout)\n", client.gateway_id);
        return ResponseFailureType::NO_RESPONSE;
    }

    // Case 3: Length validation error (too short for valid response)
    if (response_len < 17) // Minimum expected length for silence response (start_byte + len + pkt_type + headers + data)
    {
        client.print_and_log("(%s) -> [FAILURE_TYPE] VALIDATION_FAILED - Length error (len=%d, expected>=17)\n", client.gateway_id, response_len);
        return ResponseFailureType::VALIDATION_FAILED;
    }

    // Case 4: Check for device timeout error code (0x06 in last byte)
    // This indicates the target device timed out processing the command
    uint8_t error_code = response[response_len - 1];
    if (error_code == 0x06)
    {
        client.print_and_log("(%s) -> [FAILURE_TYPE] DEVICE_TIMEOUT - Device error code 0x06 detected\n", client.gateway_id);
        return ResponseFailureType::DEVICE_TIMEOUT;
    }

    // Case 5: Packet type mismatch (invalid response structure)
    uint8_t rx_pkt_type = response[2];
    if (rx_pkt_type != expected_pkt_type)
    {
        if (is_delayed_fuota_packet_type(rx_pkt_type))
        {
            client.print_and_log("(%s) -> [FAILURE_TYPE] DELAYED_RESPONSE - Packet type indicates delayed/command-echo response (rx=0x%02X, expected=0x%02X)\n",
                                 client.gateway_id, rx_pkt_type, expected_pkt_type);
            return ResponseFailureType::DELAYED_RESPONSE;
        }
        client.print_and_log("(%s) -> [FAILURE_TYPE] VALIDATION_FAILED - Packet type mismatch (rx=0x%02X, expected=0x%02X)\n",
                             client.gateway_id, rx_pkt_type, expected_pkt_type);
        return ResponseFailureType::VALIDATION_FAILED;
    }

    // Case 6: MAC address validation or other validation failure
    // This is typically detected by validate_fuota_response_from_target() before we get here
    // But if we end up here with a valid packet structure, treat it as validation failed
    client.print_and_log("(%s) -> [FAILURE_TYPE] VALIDATION_FAILED - MAC/source validation or other error\n", client.gateway_id);
    return ResponseFailureType::VALIDATION_FAILED;
}

// primary route for ondemand queue processing and building the target node mesh frame
bool Fuota::update_primary_route(const std::string &gateway_hex, const std::vector<uint8_t> &primary_path_vector, int hop_count)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (hop_count <= 0 || hop_count > MAX_ROUTE_HOPS)
        return false;

    std::lock_guard<std::mutex> lock(target_route_mutex);

    // ---- Source Address (last 4 bytes of gateway)
    std::vector<uint8_t> gw_bin(8);
    Utility::ascii_hex_to_bin(gw_bin.data(), gateway_hex.c_str(), 16);
    memcpy(current_target_route.src_addr, &gw_bin[4], 4);

    // ---- PAN ID (00 00 + last 2 bytes)
    current_target_route.pan_id[0] = 0x00;
    current_target_route.pan_id[1] = 0x00;
    current_target_route.pan_id[2] = gw_bin[6];
    current_target_route.pan_id[3] = gw_bin[7];

    // ---- Route Info
    current_target_route.route.route_index = 0x00;
    current_target_route.route.hop_count = hop_count;

    for (int i = 0; i < hop_count; ++i)
    {
        // Skip gateway (first 8 bytes)
        size_t offset = ((size_t)(i + 1) * 8) + 4;

        memcpy(current_target_route.route.paths[i], &primary_path_vector[offset], 4);
    }
    return true;
}

void Fuota::build_targetnode_mesh_tx_frame(uint8_t pkt_type, const std::vector<uint8_t> &payload)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    std::vector<uint8_t> tx;
    TargetRouteContext local_route;

    {
        std::lock_guard<std::mutex> lock(target_route_mutex);
        local_route = current_target_route;
    }

    uint8_t start_byte = 0x2E;

    tx.push_back(start_byte);
    tx.push_back(0x00); // length placeholder
    tx.push_back(pkt_type);

    // PAN ID
    // local_route.pan_id[0] = 0x00;
    // local_route.pan_id[1] = 0x00;
    tx.insert(tx.end(), local_route.pan_id, local_route.pan_id + 4);

    // Source
    tx.insert(tx.end(), local_route.src_addr, local_route.src_addr + 4);

    // Route index
    tx.push_back(local_route.route.route_index);
    client.print_and_log("(%s) -> Building TX pmesh frame PAN ID = %02X%02X%02X%02X, SRC = %02X%02X%02X%02X, route_index = %d,hop = %d\n", client.gateway_id,
                         local_route.pan_id[0], local_route.pan_id[1], local_route.pan_id[2], local_route.pan_id[3],
                         local_route.src_addr[0], local_route.src_addr[1], local_route.src_addr[2], local_route.src_addr[3],
                         local_route.route.route_index, local_route.route.hop_count);
    // Hop count
    uint8_t hop = local_route.route.hop_count;
    // enforce bounds to avoid buffer overruns
    if (hop > MAX_ROUTE_HOPS)
    {
        client.print_and_log("(%s) -> [ERROR] hop_count %d exceeds MAX_ROUTE_HOPS (%d), clamping\n", client.gateway_id, hop, MAX_ROUTE_HOPS);
        hop = MAX_ROUTE_HOPS;
    }
    tx.push_back(hop);
    client.print_and_log("(%s) -> pkt_type = %02X, hop_count = %d\n", client.gateway_id, pkt_type, hop);

    // Path / Dest
    if (hop == 0)
    {
        client.print_and_log("(%s) -> No hops in route, using source as destination\n", client.gateway_id);
        tx.insert(tx.end(), local_route.src_addr, local_route.src_addr + 4);
    }
    else
    {
        for (int i = 0; i < hop; ++i)
        {
            tx.insert(tx.end(), local_route.route.paths[i], local_route.route.paths[i] + 4);
        }
        client.print_and_log("(%s) -> Route paths in TX frame: ", client.gateway_id);
        for (int i = 0; i < hop; ++i)
        {
            client.print_and_log("[%02X%02X%02X%02X] ",
                                 local_route.route.paths[i][0],
                                 local_route.route.paths[i][1],
                                 local_route.route.paths[i][2],
                                 local_route.route.paths[i][3]);
        }
        client.print_and_log("\n");
    }

    // ---- Append Payload
    tx.insert(tx.end(), payload.begin(), payload.end());

    // ---- Update Length (exclude start)
    tx[1] = tx.size() - 1;

    // -------- SAFE COPY INTO ARRAY --------
    if (tx.size() > sizeof(client_tx_buffer))
    {
        client.print_and_log("(%s) -> TX frame too large!\n", client.gateway_id);
        this->client_tx_len = 0;
        return;
    }

    memcpy(this->client_tx_buffer, tx.data(), tx.size());
    this->client_tx_len = tx.size();

    // Debug print
    client.print_and_log("(%s) -> FINAL TX FRAME: ", client.gateway_id);
    for (size_t i = 0; i < client_tx_len; ++i)
        client.print_and_log("%02X ", client_tx_buffer[i]);
    client.print_and_log("\n");
}

bool Fuota::ensure_target_route_ready()
{
    std::lock_guard<std::mutex> lock(this->target_route_mutex);

    if (this->current_target_route.route.hop_count > 0)
        return true;

    client.print_and_log("(%s) -> Route not ready. Preparing from primary path.\n", client.gateway_id);

    // Release lock before rebuilding
    lock.~lock_guard();

    this->prepare_target_route_from_primary();

    std::lock_guard<std::mutex> lock2(this->target_route_mutex);
    return (this->current_target_route.route.hop_count > 0);
}
// Build the initial target route from the primary path info provided by the gateway at connection time(i.e. resume pending request queue)
void Fuota::prepare_target_route_from_primary()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    std::lock_guard<std::mutex> lock(client.path_mutex);

    if (client.primary_path.empty() || client.hop_count <= 0)
        return;

    std::vector<uint8_t> bytes(client.primary_path.length() / 2);
    Utility::ascii_hex_to_bin(bytes.data(),
                              client.primary_path.c_str(),
                              client.primary_path.length());

    TargetRouteContext route_ctx{};
    route_ctx.route.route_index = 0;
    route_ctx.route.hop_count = (uint8_t)client.hop_count;
    this->primary_hop_count = client.hop_count;

    // ---- PAN ID: 0x00 0x00 + last 2 bytes from gateway (same format for on-demand and resume) ----
    route_ctx.pan_id[0] = 0x00;
    route_ctx.pan_id[1] = 0x00;
    route_ctx.pan_id[2] = bytes[6];
    route_ctx.pan_id[3] = bytes[7];

    // ---- SRC from gateway (last 4 bytes) ----
    memcpy(route_ctx.src_addr, &bytes[4], 4);

    // ---- Extract hops ----
    for (int i = 0; i < client.hop_count; ++i)
    {
        size_t offset = (size_t)(i + 1) * 8 + 4;
        if (offset + 4 <= bytes.size())
        {
            memcpy(route_ctx.route.paths[i], &bytes[offset], 4);

            client.print_and_log("(%s) Hop[%d] = %02X %02X %02X %02X\n",
                                 client.gateway_id, i,
                                 bytes[offset], bytes[offset + 1],
                                 bytes[offset + 2], bytes[offset + 3]);
        }
    }

    {
        std::lock_guard<std::mutex> lock2(this->target_route_mutex);
        this->current_target_route = route_ctx;
    }

    client.print_and_log("(%s) -> Target route prepared (hop=%d)\n", client.gateway_id, route_ctx.route.hop_count);
}

bool Fuota::post_fuota_update_route_from_path_string(const std::string &gateway_hex, const std::string &path_string)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (path_string.empty())
        return false;

    size_t dot_pos = path_string.find('.');
    if (dot_pos == std::string::npos)
        return false;

    int hop_count = std::stoi(path_string.substr(0, dot_pos));
    client.print_and_log("(%s) -> Extracted hop_count = %d from path string\n", client.gateway_id, hop_count);
    std::string hex_path = path_string.substr(dot_pos + 1);

    if (hop_count < 0 || hop_count > MAX_ROUTE_HOPS)
        return false;

    if (hex_path.length() % 2 != 0)
        return false;

    std::vector<uint8_t> bytes(hex_path.length() / 2);
    Utility::ascii_hex_to_bin(bytes.data(), hex_path.c_str(), hex_path.length());

    TargetRouteContext new_ctx{};

    // ---- SOURCE from gateway ----
    std::vector<uint8_t> gw_bin(8);
    Utility::ascii_hex_to_bin(gw_bin.data(), gateway_hex.c_str(), 16);

    memcpy(new_ctx.src_addr, &gw_bin[4], 4);

    new_ctx.pan_id[0] = 0x00;
    new_ctx.pan_id[1] = 0x00;
    new_ctx.pan_id[2] = gw_bin[6];
    new_ctx.pan_id[3] = gw_bin[7];

    new_ctx.route.route_index = 0;
    new_ctx.route.hop_count = hop_count;

    // ---- Extract hops (skip gateway 8 bytes) ----
    for (int i = 0; i < hop_count; ++i)
    {
        size_t offset = ((size_t)(i + 1) * 8) + 4;

        if (offset + 4 <= bytes.size())
        {
            memcpy(new_ctx.route.paths[i], &bytes[offset], 4);
        }
    }

    {
        std::lock_guard<std::mutex> lock(target_route_mutex);
        current_target_route = new_ctx;
        route_from_post_dequeue = true; // 🔴 mark route as updated
    }

    client.print_and_log("(%s) -> Route updated (hop=%d, from_post_dequeue=%d)\n", client.gateway_id, hop_count, route_from_post_dequeue);

    return true;
}

void Fuota::read_destination_from_tx_buffer(uint8_t *tx_buffer)
{
    header_struct *header = reinterpret_cast<header_struct *>(tx_buffer);
    if (header->start_byte == HES_START_BYTE)
    {
        const uint8_t *destination_mac = nullptr;
        if (header->cmd_type == FUOTA_DATA_QUERY || header->cmd_type == MESH_COMMISSION_PACKET_TYPE)
        {
            client.print_and_log("(%s) -> [COMMAND TYPE] = 0x%02X\n", client.gateway_id, header->cmd_type);
            if (header->no_of_routers == 0x00)
            {
                destination_mac = header->data;
            }
            else
            {
                destination_mac = header->data + ((header->no_of_routers - 1) * 4);
            }

            if (destination_mac != nullptr)
            {
                memcpy(this->addr_check_buffer, destination_mac, 4);
                // this->need_to_validate_src_addr = true;
                client.print_and_log("(%s) -> [DEST ADDRESS]: ", client.gateway_id);
                client.print_data_in_hex(this->addr_check_buffer, 4);
            }
        }
    }
    this->waiting_for_response = false;
}

void Fuota::handle_unsilencefailure_fuotaCompletion_backtonormal()
{
    client.print_and_log("(%s) -> [FUOTA] Handling unsilence failure completion\n", client.gateway_id);
    // ---------- STAGE 1: DATABASE & STATUS UPDATES ----------
    client.updatefuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)client.gateway_id, (unsigned char *)client.gateway_id, 0 /*gateway unsilenced*/);

    // ---------- STAGE 2: CRITICAL FLAGS & RESPONSE HANDLING ----------
    this->waiting_for_response = false;

    // ---------- STAGE 3: RETRY CONTEXT & RESOURCE CLEANUP ----------
    cntx.retry_count = 0;
    cntx.alternate_retry = 0;
    this->fuota_retry_count = 0;
    use_alternate_fuota_route = false;
    reset_response_failure_tracking(); // Reset per-response-type counters on success

    // Stop retry context and cleanup resources
    this->stop_retry_context();
    if (this->fouta_read_fd != nullptr)
    {
        fclose(this->fouta_read_fd);
        this->fouta_read_fd = nullptr;
    }

    // ---------- STAGE 4: FUOTA SESSION CLEANUP ----------
    client.FUOTA_flag = 0;
    client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

    // ---------- STAGE 5: STATE TRANSITION ----------
    this->ondemand_fuota_state = FUOTA_STATE::IDLE;

    if (this->resume_fuota_flag || resume_post_initiation)
    {
        client.print_and_log("(%s) -> ✓ RESUME FUOTA completed at GATEWAY_PATH_UNSILENCE, executing post-resume rollback sequence\n", client.gateway_id);

        resume_post_initiation = false;
        this->resume_fuota_flag = false;
        client.RF_RESUMEQUEUE = {};
        client.RF_ONDEMANDQUEUE = {};

        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;

        this->resume_rollback_fuota_after_gateway_reconnection();
        client.print_and_log("(%s) -> ✓ Post-resume rollback sequence completed, client state reset to IDLE\n", client.gateway_id);
    }
    else
    {
        client.RF_RESUMEQUEUE = {};
        client.RF_ONDEMANDQUEUE = {};

        client.print_and_log("(%s) -> ✓ FUOTA DISABLE completed, clearing RF FUOTA FSM\n", client.gateway_id);
        this->waiting_for_response = false;

        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
    }
}

//================================= RF Fuota Handlers =================================
/*
 * Parent Read for Target Node to verify the hop count and parent before starting the FUOTA process.
 * This function constructs and sends a Hop/Parent Read command to the target node using the current route information. It builds the PrettyMesh packet with the appropriate headers and payload, then copies it into the client transmission buffer for sending. The function also includes detailed logging for debugging purposes.
 */
int Fuota::parent_read_for_targetnode_at_rf_fuota_state(uint8_t *buf, int &len)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    auto abort_if_terminal = [this]() -> bool
    {
        if (this->ondemand_fuota_state == FUOTA_STATE::IDLE ||
            this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
        {
            bool pending_work = !this->cmd_bytes.empty() || !client.RF_ONDEMANDQUEUE.empty() || !client.RF_RESUMEQUEUE.empty();
            if (!pending_work)
            {
                client.print_and_log("(%s) -> [ABORT] Parent read skipped because FUOTA FSM is idle/terminal (state=%d)\n",
                                     client.gateway_id, (int)this->ondemand_fuota_state);
                this->waiting_for_response = false;
                client.stateInfo.currentState = ClientCurrentState::IDLE;
                client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                return true;
            }
        }
        return false;
    };

    if (abort_if_terminal())
    {
        return -2;
    }

    // If there's no active request, abort immediately to prevent orphaned parent-read loops
    int active_id = this->current_active_request_id.load();
    if (active_id < 0)
    {
        client.print_and_log("(%s) -> [ABORT] No active FUOTA request (active_id=%d)\n", client.gateway_id, active_id);
        this->waiting_for_response = false;
        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        return FAILURE;
    }

    if (this->ondemand_fuota_state == FUOTA_STATE::IDLE || this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
    {
        bool pending_work = !this->cmd_bytes.empty() /*|| this->resume_fuota_flag || resume_post_initiation*/ || !client.RF_ONDEMANDQUEUE.empty() || !client.RF_RESUMEQUEUE.empty();

        client.print_and_log("(%s) -> [INFO] FUOTA FSM is idle/terminal (state = %d), pending_work = %s, MQTT Queue = %d, Resume Queue = %d\n", client.gateway_id, (int)this->ondemand_fuota_state, pending_work ? "true" : "false", client.RF_ONDEMANDQUEUE.size(), client.RF_RESUMEQUEUE.size());

        if (!pending_work)
        {
            client.print_and_log("(%s) -> [ABORT] Parent read skipped because no pending FUOTA work (state = %d)\n", client.gateway_id, (int)this->ondemand_fuota_state);
            this->waiting_for_response = false;
            /* -------------- Added on 28082026 -----------*/
            client.stateInfo.currentState = ClientCurrentState::IDLE;
            client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
            return -2; // Indicate no action taken due to idle state
        }
    }

    this->target_node_mac_address();

    std::vector<uint8_t> tx;
    TargetRouteContext local_route;

    {
        std::lock_guard<std::mutex> lock(target_route_mutex);
        local_route = current_target_route;
    }

    const uint8_t start_byte = 0x2E;
    const uint8_t pkt_type = 0x03; // Hop/Parent Read packet type

    tx.push_back(start_byte);
    tx.push_back(0x00); // length placeholder
    tx.push_back(pkt_type);

    // PAN ID
    // local_route.pan_id[0] = 0x00;
    // local_route.pan_id[1] = 0x00;
    tx.insert(tx.end(), local_route.pan_id, local_route.pan_id + 4);

    // Source
    tx.insert(tx.end(), local_route.src_addr, local_route.src_addr + 4);
    // Route index
    tx.push_back(local_route.route.route_index); // router index (always 0)
    // Hop count
    uint8_t hop = local_route.route.hop_count;
    // enforce bounds to avoid buffer overruns
    if (hop > MAX_ROUTE_HOPS)
    {
        client.print_and_log("(%s) -> [ERROR] hop_count %d exceeds MAX_ROUTE_HOPS (%d), clamping\n", client.gateway_id, hop, MAX_ROUTE_HOPS);
        hop = MAX_ROUTE_HOPS;
    }
    tx.push_back(hop);
    client.print_and_log("(%s) -> Building TX for parent frame: pkt_type = %02X, hop_count = %d\n", client.gateway_id, pkt_type, hop);

    // Path / Dest
    if (hop == 0)
    {
        client.print_and_log("(%s) -> No hops in route, using source as destination\n", client.gateway_id);
        tx.insert(tx.end(), local_route.src_addr, local_route.src_addr + 4);
    }
    else
    {
        for (int i = 0; i < hop; ++i)
        {
            tx.insert(tx.end(), local_route.route.paths[i], local_route.route.paths[i] + 4);
        }
        client.print_and_log("(%s) -> Route paths in TX frame: ", client.gateway_id);
        for (int i = 0; i < hop; ++i)
        {
            client.print_and_log("[%02X%02X%02X%02X] ",
                                 local_route.route.paths[i][0],
                                 local_route.route.paths[i][1],
                                 local_route.route.paths[i][2],
                                 local_route.route.paths[i][3]);
        }
        client.print_and_log("\n");
    }
    std::vector<uint8_t> payload = {0x00, 0x1F}; // Hop/Parent Read payload
    // ---- Append Payload
    tx.insert(tx.end(), payload.begin(), payload.end());

    // ---- Update Length (exclude start)
    tx[1] = tx.size() - 1;

    // -------- SAFE COPY INTO ARRAY --------
    if (tx.size() > sizeof(this->client_tx_buffer))
    {
        client.print_and_log("(%s) -> TX frame too large!\n", client.gateway_id);
        this->client_tx_len = 0;
        return FAILURE;
    }

    // Copy into internal tx buffer and also into caller-provided buffer if available
    memcpy(this->client_tx_buffer, tx.data(), tx.size());
    this->client_tx_len = (int)tx.size();
    if (buf && len >= (int)tx.size())
    {
        memcpy(buf, tx.data(), tx.size());
        len = (int)tx.size();
    }

    client.print_and_log("(%s) -> Built Hop/Parent Read packet, length = %zu\n", client.gateway_id, tx.size());

    client.set_recv_timeout_for_client(12);
    client.poll_timeout = 12;
    this->waiting_for_response = true;

    if (client.write_to_client(this->client_tx_buffer, this->client_tx_len) != SUCCESS)
    {
        client.print_and_log("(%s) -> [ERROR] Failed to send Hop/Parent Read command\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_READ_FAILED, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
        return FAILURE;
    }

    // Record the exact hop count used for this parent read command so response validation uses the correct route length.
    this->last_sent_hop_count = hop;

    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t timeout_retry = 1;
    int rxLen = 0;

    bool done = false;

    while (!done)
    {
        client.buffer_rx_length = 0;
        rxLen = client.receive_data1(client.client_rx_buffer, sizeof(client.client_rx_buffer), client.endtime);
        if (rxLen > 0)
        {
            client.buffer_rx_length = static_cast<uint32_t>(rxLen);
        }
        else if (rxLen == 0)
        {
            client.print_and_log("(%s) -> [ERROR] Client disconnected while waiting for parent read response\n", client.gateway_id);
            this->waiting_for_response = false;
            return FAILURE;
        }

        int ret = (rxLen < 0) ? POLL_TIMEOUT : client.fuota_resp_validate(client.client_rx_buffer, client.buffer_rx_length);
        client.print_and_log("(%s) -> FUOTA response validation result = %d\n", client.gateway_id, ret);
        switch (ret)
        {
        case SUCCESS:
        case e_success_1:
        {
            if (ret == e_success_1)
            {
                client.print_and_log("(%s) -> [INFO] FUOTA response processed by RF FUOTA state machine in parent read loop\n", client.gateway_id);
                this->waiting_for_response = false;
                return e_success_1; // Return e_success_1 so caller knows state machine handled it
            }

            // Validate RX frame structure
            // Expected: [start=0x2E] [len] [pkt_type=0x04] [panid(4)] [src(4)] [dest(*)] [cmd=0x1F] [status] [hopcount] [parent(4)]
            if (client.buffer_rx_length < 15)
            {
                client.print_and_log("(%s) -> [ERROR] RX too short for frame structure = %d\n", client.gateway_id, client.buffer_rx_length);
                ret = INVALID_RESPONSE;
                break;
            }

            // Validate response packet type (should be 0x04)
            uint8_t rx_pkt_type = client.client_rx_buffer[2];
            if (rx_pkt_type == 0x12)
            {
                client.print_and_log("(%s) -> [INFO] Parent-write ACK already handled by FUOTA state machine; skipping local hop/parent read parse.\n", client.gateway_id);
                return e_success_1;
            }
            if (rx_pkt_type == 0x11)
            {
                client.print_and_log("(%s) -> [INFO] Received parent set command response as invalid go for retry.\n", client.gateway_id);

                if (client.client_rx_buffer[client.buffer_rx_length - 1] == 0x06 || client.client_rx_buffer[client.buffer_rx_length - 1] == 0x0C || client.client_rx_buffer[client.buffer_rx_length - 1] == 0x01)
                {
                    if (pmesh_retry)
                    {
                        pmesh_retry++;
                        this->waiting_for_response = false;
                        client.poll_timeout = 12;
                        client.set_recv_timeout_for_client(12);
                        client.print_and_log("(%s) -> [INFO] Received parent set response with status %02X, retrying parent write\n", client.gateway_id, client.client_rx_buffer[client.buffer_rx_length - 1]);

                        client.print_and_log("\n");
                        client.write_to_client(this->client_tx_buffer, this->client_tx_len);
                        this->waiting_for_response = true;
                        break;
                    }
                    done = true;
                    break;
                }
                else if (client.client_rx_buffer[client.buffer_rx_length - 1] == 0x07)
                {
                    client.print_and_log("(%s) -> [INFO] Received parent set response with status %02X, retrying parent write\n", client.gateway_id, client.client_rx_buffer[client.buffer_rx_length - 1]);
                    if (pmesh_retry)
                    {
                        pmesh_retry++;

                        this->waiting_for_response = false;
                        client.poll_timeout = 12;
                        client.set_recv_timeout_for_client(12);

                        client.print_and_log("\n");
                        client.write_to_client(this->client_tx_buffer, this->client_tx_len);
                        this->waiting_for_response = true;
                        break;
                    }
                    done = true;
                    break;
                }
            }
            if (rx_pkt_type != 0x04)
            {
                client.print_and_log("(%s) -> [ERROR] Invalid RX pkt_type=%02X (expected 0x04)\n", client.gateway_id, rx_pkt_type);
                ret = INVALID_RESPONSE;
                break;
            }

            // Validate PAN ID (bytes 3-6)
            bool pan_match = (memcmp(&client.client_rx_buffer[3], local_route.pan_id, 4) == 0);
            if (!pan_match)
            {
                client.print_and_log("(%s) -> [ERROR] RX PAN ID mismatch\n", client.gateway_id);
                ret = INVALID_RESPONSE;
                break;
            }

            // Validate Source (bytes 7-10)
            bool src_match = (memcmp(&client.client_rx_buffer[7], local_route.src_addr, 4) == 0);
            if (!src_match)
            {
                client.print_and_log("(%s) -> [ERROR] RX Source address mismatch\n", client.gateway_id);
                ret = INVALID_RESPONSE;
                break;
            }

            // Parse command fields from tail: [cmd, status, hopcount, parent(4)]
            if (client.buffer_rx_length < 7)
            {
                client.print_and_log("(%s) -> [ERROR] RX too short for parsing tail fields\n", client.gateway_id);
                ret = INVALID_RESPONSE;
                break;
            }

            uint8_t cmd = client.client_rx_buffer[client.buffer_rx_length - 7];
            uint8_t status = client.client_rx_buffer[client.buffer_rx_length - 6];
            uint8_t rx_hop_count = client.client_rx_buffer[client.buffer_rx_length - 5];

            if (cmd != 0x1F)
            {
                client.print_and_log("(%s) -> [ERROR] InvalidCMD received = %02X\n", client.gateway_id, cmd);
                this->waiting_for_response = false;
                ret = INVALID_RESPONSE;
                this->reset_response_failure_tracking();
                break;
            }

            if (status != 0x00)
            {
                client.print_and_log("(%s) -> [ERROR] Hop/Parent ReadFailed | status = %02X\n", client.gateway_id, status);
                this->waiting_for_response = false;
                this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_READ_FAILED, 0 /*failure*/, this->current_active_request_id.load());
                return FAILURE;
            }

            client.print_and_log("(%s) -> [PARENT_READ] TX hop = %d RX hop = %d PAN/SRC/DST validated\n", client.gateway_id, hop, rx_hop_count);

            // Hop count matches -> success
            int expected_hop_local = (this->last_sent_hop_count > 0) ? this->last_sent_hop_count : hop;
            if (expected_hop_local == rx_hop_count)
            {
                client.print_and_log("(%s) -> [✅HOP COUNT MATCHED]\n", client.gateway_id);
                this->waiting_for_response = false;
                return SUCCESS;
            }
            else
            {
                client.print_and_log("(%s) -> [❌HOP COUNT MISMATCH] expected = %d rx = %d -> sending parent write\n", client.gateway_id, expected_hop_local, rx_hop_count);
                this->waiting_for_response = false;
                this->ondemand_fuota_state = FUOTA_STATE::PARENT_SET_TARGET_NODE;
                done = true;
                return prepare_parent_set_target_node_cmd();
            }
            break;
        }

        case POLL_TIMEOUT:
        {
            if (poll_retry < 3)
            {
                client.print_and_log("(%s) -> [POLLTIMEOUT] Retry %d/3\n", client.gateway_id, poll_retry);
                poll_retry++;
                this->waiting_for_response = false;
                client.poll_timeout = 12;
                client.set_recv_timeout_for_client(12);
                client.write_to_client(this->client_tx_buffer, this->client_tx_len);
                this->waiting_for_response = true;
                break;
            }
            client.print_and_log("(%s) -> [POLLTIMEOUT] Retry limit reached\n", client.gateway_id);
            done = true;
            break;
        }

        case PMESH_ERROR:
        {
            if (pmesh_retry < 3)
            {
                client.print_and_log("(%s) -> [PMESH_ERROR] Retry %d/3\n", client.gateway_id, pmesh_retry);
                pmesh_retry++;
                this->waiting_for_response = false;
                client.poll_timeout = 12;
                client.set_recv_timeout_for_client(12);
                client.write_to_client(this->client_tx_buffer, this->client_tx_len);
                this->waiting_for_response = true;
                break;
            }
            client.print_and_log("(%s) -> [PMESH_ERROR] Retry limit reached\n", client.gateway_id);
            done = true;
            break;
        }

        case TIMEOUT_RECEIVED:
        {
            if (timeout_retry < 3)
            {
                client.print_and_log("(%s) -> [TIMEOUT] Retry %d/3\n", client.gateway_id, timeout_retry);
                timeout_retry++;
                this->waiting_for_response = false;
                client.poll_timeout = 12;
                client.set_recv_timeout_for_client(12);
                client.write_to_client(this->client_tx_buffer, this->client_tx_len);
                this->waiting_for_response = true;
                break;
            }
            client.print_and_log("(%s) -> [TIMEOUT] Retry limit reached\n", client.gateway_id);
            done = true;
            break;
        }

        case INVALID_RESPONSE:
        case FUOTA_CMD_IN_PROG:
        {
            client.need_to_validate_src_addr = true;
            client.print_and_log("(%s) -> [INFO] Waiting for valid response (invalid/command-in-progress)\n", client.gateway_id);
            break;
        }

        default:
        {
            client.print_and_log("(%s) -> [WARNING] Unknown response received = %d\n", client.gateway_id, ret);
            done = true;
            if (client.gatewayStatus != Status::CONNECTED)
            {
                client.print_and_log("(%s) -> [ERROR] Gateway disconnected during parent read\n", client.gateway_id);
                this->waiting_for_response = false;
                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*further attempts*/, this->current_active_request_id.load());
                this->stop_retry_context();
                client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

                client.gatewayStatus = Status::DISCONNECTED;
                return FAILURE;
            }
            break;
        }
        }
    }

    client.print_and_log("(%s) -> [ERROR] Hop/Parent Read failed on all attempts\n", client.gateway_id);
    this->waiting_for_response = false;
    return FAILURE;
}

int Fuota::parent_write_for_target_node_for_rf_fuota(uint8_t *buf, int &len, const uint8_t *payload, int payload_len)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    auto abort_if_terminal = [this]() -> bool
    {
        if (this->ondemand_fuota_state == FUOTA_STATE::IDLE ||
            this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
        {
            bool pending_work = !this->cmd_bytes.empty() || !client.RF_ONDEMANDQUEUE.empty() || !client.RF_RESUMEQUEUE.empty();
            if (!pending_work)
            {
                client.print_and_log("(%s) -> [ABORT] Parent write skipped because FUOTA FSM is idle/terminal (state = %d)\n", client.gateway_id, (int)this->ondemand_fuota_state);
                this->waiting_for_response = false;
                client.stateInfo.currentState = ClientCurrentState::IDLE;
                client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                return true;
            }
        }
        return false;
    };

    if (abort_if_terminal())
    {
        return -2;
    }

    if (!payload || payload_len <= 0)
    {
        client.print_and_log("(%s) -> [ERROR] Invalid payload\n", client.gateway_id);
        return FAILURE;
    }
    this->target_node_mac_address();

    std::vector<uint8_t> tx;
    TargetRouteContext local_route;
    {
        std::lock_guard<std::mutex> lock(this->target_route_mutex);
        local_route = this->current_target_route;
    }

    uint8_t hop = local_route.route.hop_count;
    if (hop > MAX_ROUTE_HOPS)
        hop = MAX_ROUTE_HOPS;

    client.print_and_log("(%s) -> Parent write: hop_count=%d payload_len=%d\n", client.gateway_id, hop, payload_len);

    // Build dest_mac string (concatenate hop 4-byte entries as hex)
    std::string dest_mac;
    char tmp[9] = {0};
    if (hop == 0)
    {
        snprintf(tmp, sizeof(tmp), "%02X%02X%02X%02X", local_route.src_addr[0], local_route.src_addr[1], local_route.src_addr[2], local_route.src_addr[3]);
        dest_mac = tmp;
    }
    else
    {
        for (int i = 0; i < hop; ++i)
        {
            snprintf(tmp, sizeof(tmp), "%02X%02X%02X%02X", local_route.route.paths[i][0], local_route.route.paths[i][1], local_route.route.paths[i][2], local_route.route.paths[i][3]);
            dest_mac += tmp;
        }
    }

    // Use start byte 0x2A and parent-set packet type 0x05
    const uint8_t start_byte = 0x2E;
    const uint8_t pkt_type = 0x11;

    tx.push_back(start_byte);
    tx.push_back(0x00); // length placeholder
    tx.push_back(pkt_type);

    tx.insert(tx.end(), local_route.pan_id, local_route.pan_id + 4);

    // Source
    tx.insert(tx.end(), local_route.src_addr, local_route.src_addr + 4);
    // Route index
    tx.push_back(local_route.route.route_index);
    tx.push_back(hop);

    if (hop == 0)
    {
        client.print_and_log("(%s) No hops in route, using source as destination\n", client.gateway_id);
        tx.insert(tx.end(), local_route.src_addr, local_route.src_addr + 4);
    }
    else
    {
        for (int i = 0; i < hop; ++i)
        {
            tx.insert(tx.end(), local_route.route.paths[i], local_route.route.paths[i] + 4);
        }
        client.print_and_log("(%s) Write Route paths in TX frame: ", client.gateway_id);
        for (int i = 0; i < hop; ++i)
        {
            client.print_and_log("[%02X%02X%02X%02X] ",
                                 local_route.route.paths[i][0],
                                 local_route.route.paths[i][1],
                                 local_route.route.paths[i][2],
                                 local_route.route.paths[i][3]);
        }
        client.print_and_log("\n");
    }

    tx.push_back(0x00); // Placeholder for command in payload
    tx[1] = tx.size() - 1;

    if (tx.size() > sizeof(this->client_tx_buffer))
    {
        client.print_and_log("TX frame too large!\n");
        this->client_tx_len = 0;
        return FAILURE;
    }

    // Copy into internal tx buffer and also into caller-provided buffer if available
    memcpy(this->client_tx_buffer, tx.data(), tx.size());
    this->client_tx_len = (int)tx.size();
    if (buf && len >= (int)tx.size())
    {
        memcpy(buf, tx.data(), tx.size());
        len = (int)tx.size();
    }

    client.set_recv_timeout_for_client(12);
    client.poll_timeout = 12;
    this->waiting_for_response = true;

    if (client.write_to_client(this->client_tx_buffer, this->client_tx_len) != SUCCESS)
    {
        client.print_and_log("(%s) -> [ERROR] Failed initial write for parent write\n", client.gateway_id);
        this->waiting_for_response = false;
        return FAILURE;
    }

    // Record the exact hop count used for this parent write command.
    this->last_sent_hop_count = hop; // 05082026

    // Validate response with retries for different failure states
    const int MAX_RETRIES = 3;
    int poll_retry = 0, pmesh_retry = 0, timeout_retry = 0;
    int rxLen = 0;
    bool done = false;

    while (!done)
    {
        client.buffer_rx_length = 0;
        rxLen = client.receive_data1(client.client_rx_buffer, sizeof(client.client_rx_buffer), client.endtime);
        if (rxLen > 0)
        {
            client.buffer_rx_length = static_cast<uint32_t>(rxLen);
        }
        else if (rxLen == 0)
        {
            client.print_and_log("(%s) -> [ERROR] Client disconnected while waiting for parent write response\n", client.gateway_id);
            this->waiting_for_response = false;
            this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*further attempts*/, this->current_active_request_id.load());
            this->stop_retry_context();
            client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

            client.gatewayStatus = Status::DISCONNECTED;
            return FAILURE;
        }

        int ret = (rxLen < 0) ? POLL_TIMEOUT : client.fuota_resp_validate(client.client_rx_buffer, client.buffer_rx_length);
        switch (ret)
        {
        case SUCCESS:
        case e_success_1:
        {
            if (ret == e_success_1)
            {
                client.print_and_log("(%s) -> [INFO] FUOTA response processed by RF FUOTA state machine in parent write loop\n", client.gateway_id);
                this->waiting_for_response = false;
                return e_success_1; // Return e_success_1 so caller knows state machine handled it
            }
            if (client.buffer_rx_length < 15)
            {
                client.print_and_log("(%s) -> [ERROR] Parent write response too short=%d\n", client.gateway_id, client.buffer_rx_length);
                this->waiting_for_response = false;
                return FAILURE;
            }
            // Expecting response packet type 0x12 (ack/success)
            uint8_t resp_pkt_type = client.client_rx_buffer[2];
            if (resp_pkt_type != 0x12)
            {
                client.print_and_log("(%s) -> [ERROR] Unexpected resp pkt type=0x%02X (expected 0x12)\n", client.gateway_id, resp_pkt_type);
                this->waiting_for_response = false;
                return FAILURE;
            }
            // Validate response PAN ID (bytes 3-6)
            if (memcmp(&client.client_rx_buffer[3], local_route.pan_id, 4) != 0)
            {
                client.print_and_log("(%s) -> [ERROR] Response PAN ID mismatch\n", client.gateway_id);
                this->waiting_for_response = false;
                return FAILURE;
            }
            // Validate response Source (bytes 7-10)
            if (memcmp(&client.client_rx_buffer[7], local_route.src_addr, 4) != 0)
            {
                client.print_and_log("(%s) -> [ERROR] Response Source address mismatch\n", client.gateway_id);
                this->waiting_for_response = false;
                return FAILURE;
            }
            client.print_and_log("(%s) -> Parent write succeeded (pkt_type=0x12, PAN/SRC validated)\n", client.gateway_id);
            this->waiting_for_response = false;
            return SUCCESS;
        }
        case POLL_TIMEOUT:
        {
            if (poll_retry < MAX_RETRIES)
            {
                poll_retry++;
                client.print_and_log("(%s) -> POLL_TIMEOUT retry %d/%d (parent write)\n", client.gateway_id, poll_retry, MAX_RETRIES);
                this->waiting_for_response = false;
                client.poll_timeout = 12;
                client.set_recv_timeout_for_client(12);
                if (client.write_to_client(this->client_tx_buffer, this->client_tx_len) != SUCCESS)
                {
                    client.print_and_log("(%s) -> [ERROR] retransmit failed\n", client.gateway_id);
                    return FAILURE;
                }
                this->waiting_for_response = true;
                break;
            }
            client.print_and_log("(%s) -> POLL_TIMEOUT retries exhausted (parent write)\n", client.gateway_id);
            done = true;

            break;
        }
        case PMESH_ERROR:
        {
            if (pmesh_retry < MAX_RETRIES)
            {
                pmesh_retry++;
                client.print_and_log("(%s) -> PMESH_ERROR retry %d/%d (parent write)\n", client.gateway_id, pmesh_retry, MAX_RETRIES);
                this->waiting_for_response = false;
                client.poll_timeout = 12;
                client.set_recv_timeout_for_client(12);
                if (client.write_to_client(this->client_tx_buffer, this->client_tx_len) != SUCCESS)
                {
                    client.print_and_log("(%s) -> [ERROR] retransmit failed\n", client.gateway_id);
                    return FAILURE;
                }
                this->waiting_for_response = true;
                break;
            }
            client.print_and_log("(%s) -> PMESH_ERROR retries exhausted (parent write)\n", client.gateway_id);
            done = true;
            break;
        }
        case TIMEOUT_RECEIVED:
        {
            if (timeout_retry < MAX_RETRIES)
            {
                timeout_retry++;
                client.print_and_log("(%s) -> TIMEOUT_RECEIVED retry %d/%d (parent write)\n", client.gateway_id, timeout_retry, MAX_RETRIES);
                this->waiting_for_response = false;
                client.poll_timeout = 12;
                client.set_recv_timeout_for_client(12);
                if (client.write_to_client(this->client_tx_buffer, this->client_tx_len) != SUCCESS)
                {
                    client.print_and_log("(%s) -> [ERROR] retransmit failed\n", client.gateway_id);
                    return FAILURE;
                }
                this->waiting_for_response = true;
                break;
            }
            client.print_and_log("(%s) -> TIMEOUT_RECEIVED retries exhausted (parent write)\n", client.gateway_id);
            done = true;
            break;
        }
        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
        {
            client.need_to_validate_src_addr = true;
            client.print_and_log("(%s) -> Waiting for valid response (invalid/command in progress)\n", client.gateway_id);
            break;
        }
        default:
            client.print_and_log("(%s) -> Unknown response code %d\n", client.gateway_id, ret);
            done = true;
            if (client.gatewayStatus != Status::CONNECTED)
            {
                client.print_and_log("(%s) -> [ERROR] Gateway disconnected during parent write\n", client.gateway_id);
                this->waiting_for_response = false;
                this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*further attempts*/, this->current_active_request_id.load());
                this->stop_retry_context();
                client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
                client.gatewayStatus = Status::DISCONNECTED;
                return FAILURE;
            }
            break;
        }
    }

    client.print_and_log("(%s) -> Parent write failed after retries\n", client.gateway_id);
    this->waiting_for_response = false;
    return FAILURE;
}

void Fuota::parent_readwrite_for_targetnode_at_rf_fuota_state_cleanup()
{
    std::lock_guard<std::mutex> lock(this->target_route_mutex);
    this->current_target_route = TargetRouteContext(); // Reset to default
    this->waiting_for_response = false;

    this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_SET_FAILED, 0 /*failure*/, this->current_active_request_id.load());
    // Enhanced: Check both normal and resume queues before deciding next action
    bool normal_queue_empty = false, resume_queue_empty = false;
    {
        std::lock_guard<std::mutex> qlock(client.queue_mutex);
        normal_queue_empty = client.RF_ONDEMANDQUEUE.empty();
        resume_queue_empty = client.RF_RESUMEQUEUE.empty();
    }
    if (normal_queue_empty && resume_queue_empty)
    {
        // Reset all FUOTA state variables, counters, file pointers, etc.
        this->stop_retry_context();
        fuota_imagetf_retry_count = 4;
        fuotaimagetf_alternate_count = 0;
        using_alternate_path = false;
        waiting_for_response = false;

        fuota_retry_count = 0;
        this->lastsector_read_failure_count = 0;
        this->lastsector_page_mismatch_count = 0;
        this->reset_crc(this->crc);
        if (fouta_read_fd != nullptr)
        {
            fclose(fouta_read_fd);
            fouta_read_fd = nullptr;
        }
        client.FUOTA_flag = 0;
        client.print_and_log("(%s) -> [FUOTA] Both queues empty after parent read/write failure, FUOTA state reset.\n", client.gateway_id);
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        // Enhancement: Go for gateway path unsilence, not full rollback
        this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
        this->waiting_for_response = false;
        this->cansend_fuota_next_command();
        return;
    }
    else
    {
        client.print_and_log("(%s) -> [FUOTA] Requests still pending after parent read/write failure, not resetting FUOTA state. Normal queue empty: %s, Resume queue empty: %s\n", client.gateway_id, normal_queue_empty ? "YES" : "NO", resume_queue_empty ? "YES" : "NO");
        this->waiting_for_response = false;
        this->stop_retry_context();
        // There are more requests, continue processing
        this->handle_fuota_completion();
    }
}
//================================= End RF Fuota Handlers =================================

/*============================METER FUOTA QUEUE PROCESSING ============================
 * Process FUOTA queue for meter updates (triggered by meter FUOTA request or resume)
 * This is where we handle the actual FUOTA command sequence processing and route management
 */

void Fuota::map_status_to_state(int status)
{
    switch (status)
    {
    case 6:
        this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
        break;
    case 7:
        this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
        break;
    case 8:
        this->ondemand_fuota_state = FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT;
        break;
    case 10:
        this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
        break;
    case 11:
        this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER;
        break;
    case 13:
        this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER;
        break;
    case 14:
        this->ondemand_fuota_state = FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE;
        break;
    case 15:
        this->ondemand_fuota_state = FUOTA_STATE::ACTIVATE_NEW_FWIMAGE;
        break;
    case 16:
        this->ondemand_fuota_state = FUOTA_STATE::SEND_ACTIVATE_CMD;
        break;
    default:
        this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE; // safe fallback
    }
}

void Fuota::process_meter_fuota_queue()
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);
    client.Update_fuota_status_flag(client.gateway_id, 1); // Set FUOTA status flag to indicate processing is active

    // ===== (added by Amith KN 30/06/26) =====
    // Two-phase batch processing: every queued request must reach
    // NEW_FWIMAGE_CRC_CALCULATE successfully (Phase 1, below) before ANY
    // request in this batch is activated. ACTIVATE_NEW_FWIMAGE is then issued
    // for all of them, strictly in the same (queue) order, in Phase 2 at the
    // end of this function. `parts` is kept per-request so Phase 2 can restore
    // this request's context (route_string, meter_target_mac, pan_source_addr,
    // ...) via Store_packet_details() before activating it -- these are single
    // shared member variables on `this`, last overwritten by whichever request
    // most recently ran through Phase 1.
    //
    // NOTE: FUOTA_STATE::ACTIVATE_NEW_FWIMAGE is never reached via the forward
    // state progression below -- it is a *resume* entry point. When resuming
    // (client.resume_ctx.active), map_status_to_state() can land a request
    // directly on this state if its last known upload_status was the
    // activation/waiting phase (see check_for_meter_fuota_resume's
    // upload_status IN (...) list). Both this case and the CRC-calculate tail
    // do the same thing: queue the request into pending_activation_requests
    // for Phase 2, without redoing transfer/CRC work. Keep the logic shared --
    // do NOT delete this case; without it, a resumed request lands in
    // `default` instead, which never sets Meter_fuota_completed and hangs the
    // inner loop for that gateway.
    std::vector<PendingActivationRequest> pending_activation_requests;
    uint8_t buf[512] = {0};
    int len = 0;
    int request_id = -1; // invalid/default until parsed below

    // Shared by NEW_FWIMAGE_CRC_CALCULATE (forward flow) and
    // ACTIVATE_NEW_FWIMAGE (resume entry): parse this request's hop count from
    // route_string and queue it for Phase-2 activation.
    auto queue_for_phase2_activation = [&](const char *from_state, const std::vector<std::string> &request_parts)
    {
        int hop_count = 0;
        std::vector<std::string> routes = client.split(this->route_string, ';');
        if (!routes.empty())
        {
            std::vector<std::string> hop_parts = client.split(routes[0], '.');
            if (hop_parts.size() == 2)
            {
                try
                {
                    hop_count = std::stoi(hop_parts[0]);
                }
                catch (const std::exception &e)
                {
                    client.print_and_log("(%s) -> [WARN] Failed to parse hop count for req=%d: %s (defaulting hop=0)\n",
                                         client.gateway_id, request_id, e.what());
                    hop_count = 0;
                }
            }
        }
        PendingActivationRequest pending_req;
        pending_req.request_id = request_id;
        pending_req.parts = request_parts;
        pending_req.hop_count = hop_count;
        pending_activation_requests.push_back(pending_req);
        client.print_and_log("(%s) -> [FUOTA] req_id=%d reached %s, hop=%d, queued for Phase-2 activation\n",
                             client.gateway_id, request_id, from_state, hop_count);
    };

    while (true)
    {
        handle_meter_fuota_cancel(); // Check and handle any pending cancel requests before processing next FUOTA command

        std::vector<uint8_t> cmd_bytes_copy;
        size_t qsize = 0;
        {
            std::lock_guard<std::mutex> lock(client.queue_mutex);
            if (client.Meter_FUOTA.empty())
                break;
            cmd_bytes_copy = client.Meter_FUOTA.front();
            qsize = client.Meter_FUOTA.size();
        }
        client.print_and_log("[METER FUOTA QUEUE SIZE] = %zu \n", qsize);

        client.client_get_time(client.time_str, 2);

        std::string cmd_str(cmd_bytes_copy.begin(), cmd_bytes_copy.end());
        std::vector<std::string> parts = client.split(cmd_str, ':');

        uint8_t download_data_type = static_cast<uint8_t>(std::stoi(parts[4]));
        if (download_data_type != DATA_TYPE_METER_FIRMWARE_UPGRADE)
        {
            client.print_and_log("(%s) -> Unsupported download data type %d, skipping\n", client.gateway_id, download_data_type);
            continue;
        }

        if (!parts[0].empty())
        {
            request_id = std::stoi(parts[0]);
            this->ondemand_request_id = request_id;
        }

        this->filepath = parts[5];
        this->firmware_file = parts[6];
        if (!this->validate_file_path(request_id))
        {
            client.print_and_log("(%s) -> Firmware file validation failed, skipping request_id %d\n", client.gateway_id, request_id);
            client.Meter_Fuota_flag = 0; // Reset flag to allow future requests
            continue;
        }

        Store_packet_details(parts); // Extract and store PAN+Source and Meter Target MAC for later use in FUOTA sequence

        if (client.resume_ctx.active)
        {
            client.resume_ctx.request_id = request_id;
            if (client.get_meter_fuota_status(client.resume_ctx.request_id, client.resume_ctx.last_status) == SUCCESS)
            {
                map_status_to_state(client.resume_ctx.last_status); // May resolve to FUOTA_STATE::ACTIVATE_NEW_FWIMAGE
                client.print_and_log("(%s) -> Resuming FUOTA request_id %d from last known state %d\n",
                                     client.gateway_id, request_id, client.resume_ctx.last_status);
                if (this->sector_value == 0)
                {
                    client.print_and_log("WARNING: sector_value not present in checkpoint "
                                         "(saved before SECTOR_READ?). Forcing SECTOR_READ.\n");
                    this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                }
                else
                {
                    client.print_and_log("[RESUME] Keeping sector_value=%u from checkpoint\n", (unsigned)this->sector_value);
                }
                this->meter_fuota_resuming = true;
            }
            else
            {
                client.print_and_log("(%s) -> Failed to fetch last FUOTA status for request_id %d, starting from GATEWAY_PATH_SILENCE\n",
                                     client.gateway_id, request_id);
                this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
                this->meter_fuota_resuming = false;
            }
        }
        else
        {
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
            this->meter_fuota_resuming = false;
        }

        this->Meter_fuota_completed = false;
        while (!this->Meter_fuota_completed)
        {
            // ===== (added by Amith KN 27/06/26) =====
            // Hold the channel lock for exactly ONE state transition (one
            // switch-case below) at a time, rather than for the whole
            // multi-state request. Activation is given priority over this
            // loop: the activation timer thread sets
            // client.activation_wants_comm and waits on this same mutex,
            // so releasing it after every single state -- instead of only
            // after the entire request completes -- is what lets an
            // overdue activation actually preempt an in-flight FUOTA
            // request between states, rather than waiting behind it.
            std::unique_lock<std::mutex> comm_lock(client.meter_comm_mutex);
            if (client.gatewayStatus == DISCONNECTED)
                break; // Exit processing loop if gateway got disconnected during FUOTA processing

            handle_meter_fuota_cancel(); // Allow cancellation to interrupt before each state's processing

            switch (this->ondemand_fuota_state)
            {
            case FUOTA_STATE::GATEWAY_PATH_SILENCE:
                client.print_and_log("(%s) -> State: GATEWAY_PATH_SILENCE\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 1);
                if (handle_gateway_silence(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during GATEWAY_PATH_SILENCE\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;
                // this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                break;

            case FUOTA_STATE::NETWORK_SILENCE:
                client.print_and_log("(%s) -> State: NETWORK_SILENCE\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 1);
                if (handle_target_and_network_silence(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during NETWORK_SILENCE\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::KEY_COMMAND;
                break;

            case FUOTA_STATE::KEY_COMMAND:
                client.print_and_log("(%s) -> State: KEY_COMMAND\n", client.gateway_id);
                if (handle_key_command(buf, len) == FAILURE)
                {
                    // Internal error rather than a device-state failure, so no DB
                    // status update here (unlike the other failure branches).
                    client.print_and_log("(%s) -> FUOTA sequence failed during KEY_COMMAND\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::HOP_PARENT_READ;
                break;

            case FUOTA_STATE::HOP_PARENT_READ:
                client.print_and_log("(%s) -> State: HOP_PARENT_READ\n", client.gateway_id);
                if (handle_hop_parent_read(buf, len) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during HOP_PARENT_READ\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, PARENT_SET_FAILED, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                break;

            case FUOTA_STATE::SECTOR_READ:
                client.print_and_log("(%s) -> State: SECTOR_READ\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, SECTOR_SIZE, 1);
                if (handle_sector_read(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during SECTOR_READ\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, SECTOR_SIZE, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT;
                break;

            case FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT:
                client.print_and_log("(%s) -> State: FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, SEND_FIRMWAREINFO, 1);
                if (handle_FW_sector_count_read(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, SEND_FIRMWAREINFO, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
                break;

            case FUOTA_STATE::ERASE_FLASH:
                client.print_and_log("(%s) -> State: ERASE_FLASH\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, ERASEFLASH, 1);
                if (handle_erase_flash(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during ERASE_FLASH\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, ERASEFLASH, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER;
                break;

            case FUOTA_STATE::FW_IMAGE_TRANSFER:
                client.print_and_log("(%s) -> State: FW_IMAGE_TRANSFER\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, IMAGE_TRANSFER, 1);
                if (handle_FW_image_transfer(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during FW_IMAGE_TRANSFER\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, IMAGE_TRANSFER, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER;
                break;

            case FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER:
                client.print_and_log("(%s) -> State: FW_IMAGE_ENDOF_PAGE_TRANSFER\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, ENDOF_IMAGE_TF, 1);
                if (handle_endof_image_transfer(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during FW_IMAGE_ENDOF_PAGE_TRANSFER\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, ENDOF_IMAGE_TF, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                this->ondemand_fuota_state = FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE;
                break;

            case FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE:
                client.print_and_log("(%s) -> State: NEW_FWIMAGE_CRC_CALCULATE\n", client.gateway_id);
                client.dlms_meter_fuota_upload(request_id, VERIFYIMAGE, 1);
                if (handle_FW_image_crc_calculate(buf, len, request_id) == FAILURE)
                {
                    client.print_and_log("(%s) -> FUOTA sequence failed during NEW_FWIMAGE_CRC_CALCULATE\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, VERIFYIMAGE, 0);
                    this->Meter_fuota_completed = true;
                    break;
                }
                // Forward-flow path into Phase 2 queuing (see block comment above).
                queue_for_phase2_activation("NEW_FWIMAGE_CRC_CALCULATE", parts);
                this->Meter_fuota_completed = true; // exit Phase-1 loop for this request; activation deferred to Phase 2
                break;

            case FUOTA_STATE::ACTIVATE_NEW_FWIMAGE:
                // Resume-only entry point (see block comment above): a request
                // whose last checkpointed upload_status was activation/waiting
                // lands here directly, skipping straight back to Phase-2 queuing
                // without redoing transfer/CRC.
                client.print_and_log("(%s) -> State: ACTIVATE_NEW_FWIMAGE (resumed, req=%d)\n", client.gateway_id, request_id);
                queue_for_phase2_activation("ACTIVATE_NEW_FWIMAGE (resume)", parts);
                this->Meter_fuota_completed = true; // exit Phase-1 loop for this request; activation deferred to Phase 2
                break;

            default:
                client.print_and_log("default\n");
                break;
            }
        }

        client.Meter_FUOTA.pop(); // Remove the processed command from the queue (success or failure -- DB already reflects the outcome)

        if (client.gatewayStatus == DISCONNECTED)
        {
            client.print_and_log("(%s) -> [FUOTA] gateway disconnected, aborting remaining FUOTA processing (req_id=%d)\n",
                                 client.gateway_id, request_id);
            break;
        }
    }

    // ===================== ACTIVATION PHASE 2 (added by Amith KN 28/06/26) =====================
    // All requests queued together have now finished NEW_FWIMAGE_CRC_CALCULATE
    // (forward flow) or resumed directly at ACTIVATE_NEW_FWIMAGE. Issue
    // ACTIVATE_NEW_FWIMAGE for each of them now, in descending hop-count order,
    // and schedule each one's activation timer staggered by hop count: highest
    // hop fires first (base delay), each lower hop fires `step_seconds` later.
    // Requests are processed one at a time (this gateway has a single comm
    // channel), but each is independent: a failure on one request does not
    // block activation of the others still pending in this batch, unless the
    // gateway itself drops, in which case there is no channel left to use.
    std::sort(pending_activation_requests.begin(), pending_activation_requests.end(),
              [](const PendingActivationRequest &a, const PendingActivationRequest &b)
              {
                  return a.hop_count > b.hop_count;
              });

    if (!pending_activation_requests.empty() && client.gatewayStatus != DISCONNECTED)
    {
        client.print_and_log("(%s) -> [FUOTA] Phase 2: issuing ACTIVATE_NEW_FWIMAGE for %zu request(s), in queue order\n",
                             client.gateway_id, pending_activation_requests.size());

        int max_hop = pending_activation_requests.front().hop_count; // sorted descending

        for (const auto &pending : pending_activation_requests)
        {
            handle_meter_fuota_cancel(); // allow cancellation to interrupt between activations too

            if (client.gatewayStatus == DISCONNECTED)
            {
                client.print_and_log("(%s) -> [FUOTA] Phase 2: gateway disconnected, aborting remaining activations (req_id=%d not activated)\n",
                                     client.gateway_id, pending.request_id);
                break;
            }

            Store_packet_details(pending.parts);

            uint8_t act_buf[512] = {0};
            int act_len = 0;
            int activate_ret;
            {
                // Same single-state comm-lock discipline as Phase 1: hold the
                // channel only for this one activation, so an overdue entry in
                // the activation_timer_thread queue can still preempt between
                // requests in this Phase-2 loop.
                std::unique_lock<std::mutex> comm_lock(client.meter_comm_mutex);
                client.print_and_log("(%s) -> State: ACTIVATE_NEW_FWIMAGE (req=%d, hop=%d)\n",
                                     client.gateway_id, pending.request_id, pending.hop_count);
                client.dlms_meter_fuota_upload(pending.request_id, ACTIVATE_IMAGE, 1);
                activate_ret = handle_activate_new_FW_image(act_buf, act_len, pending.request_id);
            }

            if (activate_ret == FAILURE)
            {
                client.print_and_log("(%s) -> [FUOTA] ACTIVATE_NEW_FWIMAGE failed for req_id=%d\n",
                                     client.gateway_id, pending.request_id);
                if (client.gatewayStatus != DISCONNECTED)
                    client.dlms_meter_fuota_upload(pending.request_id, ACTIVATE_IMAGE, 0);
                if (client.activation_wants_comm.load())
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }

            int hpl_HDLC = client.has_dlms_parameter_config_7(this->meter_target_mac.c_str());

            const int base_minutes = 20;
            const int step_seconds = 30; // stagger step in seconds
            auto total_delay = std::chrono::minutes(base_minutes) + std::chrono::seconds((max_hop - pending.hop_count) * step_seconds);
            auto fire_time = std::chrono::steady_clock::now() + total_delay;

            if (hpl_HDLC == SUCCESS)
            {
                fire_time = std::chrono::steady_clock::now() + std::chrono::minutes(30);
                client.print_and_log("(%s) -> [FUOTA] req_id=%d activated for HPL_HDLC, activation timer set for 30 minutes\n",
                                     client.gateway_id, pending.request_id);
                client.dlms_meter_fuota_upload(pending.request_id, WAITING_OF_ACTIVATE_STS, 1);
                client.Activation_flag = 1;
                client.schedule_activation_at(pending.request_id, fire_time);
                continue;
            }

            client.dlms_meter_fuota_upload(pending.request_id, WAITING_OF_ACTIVATE_STS, 1);
            client.Activation_flag = 1;
            client.schedule_activation_at(pending.request_id, fire_time);

            client.print_and_log("(%s) -> [FUOTA] req_id=%d activated, activation timer set for %d minutes + %d seconds (hop=%d)\n",
                                 client.gateway_id, pending.request_id,
                                 base_minutes, (max_hop - pending.hop_count) * step_seconds, pending.hop_count);
        }
    }
    else
    {
        client.print_and_log("(%s) -> [FUOTA] ALL REQUESTS FAILED or GATEWAY DISCONNECTED, skipping Phase 2 activation\n", client.gateway_id);
    }
    // =================== END ACTIVATION PHASE 2 ===================

    if (!client.Activation_flag && !client.has_pending_activation()) // bug id 370/371 fix
        client.Meter_Fuota_flag = 0;

    if (client.Meter_FUOTA.empty())
    {
        client.print_and_log("(%s) -> Meter FUOTA queue is now empty\n", client.gateway_id);
        client.resume_ctx.active = false;
        client.resume_ctx.request_id = -1;
        client.resume_ctx.last_status = -1;
    }

    if (client.Meter_Fuota_flag == 0 && client.gatewayStatus != DISCONNECTED)
    {
        unsilence_all_nodes(buf, len, request_id);
        client.Update_odm_fuota_status_flag(client.gateway_id, 0, 0);
    }
}

bool Fuota::validate_file_path(int request_id)
{
    namespace fs = std::experimental::filesystem;
    std::string basepath = this->get_app_base_path();
    this->dcu_folder = basepath + "/FUOTA/METER/" + client.gateway_id;
    if (this->firmware_file.empty())
    {
        client.print_and_log("[ERROR] Requested firmware filename is empty\n");
        // update DB with failure status for this request
        client.dlms_meter_fuota_upload(request_id, INVALID_REQUEST, 0);
        return false;
    }

    // Build full firmware path
    this->firmware_path = dcu_folder + "/" + this->firmware_file.c_str();
    client.print_and_log("Requested firmware: %s\n\n", this->firmware_path.c_str());

    // Validate existence
    if (!fs::exists(this->firmware_path))
    {
        client.print_and_log("[ERROR] Firmware not found in the path: %s\n", this->firmware_path.c_str());
        // update DB with failure status for this request
        client.dlms_meter_fuota_upload(request_id, FILENOT_FOUND, 0);
        // need to think about whether to mark as failure or just update status and exit gracefully without marking failure .
        return false;
    }
    // Close previous file if any
    if (fouta_read_fd)
    {
        fclose(fouta_read_fd);
        fouta_read_fd = nullptr;
    }
    // Open firmware file for reading
    client.print_and_log("Opening firmware file: %s\n\n", this->firmware_path.c_str());
    this->fouta_read_fd = fopen(this->firmware_path.c_str(), "rb");
    if (!this->fouta_read_fd)
    {
        client.print_and_log("(%s) -> [ERROR] fopen failed: %s\n", client.gateway_id, strerror(errno));
        client.dlms_meter_fuota_upload(request_id, FILE_OPEN_FAILED, 0);
        return false;
    }

    this->firmware_file = fs::path(this->firmware_path).filename().string();

    if (this->firmware_file.empty())
    {
        client.print_and_log("(%s) -> [ERROR] Unable to extract firmware filename from path: %s\n", client.gateway_id, this->firmware_path.c_str());
        client.dlms_meter_fuota_upload(request_id, FILE_SIZE_NULL, 0);
        return false;
    }
    else
    {
        client.print_and_log("(%s) -> Firmware filename extracted: %s\n", client.gateway_id, this->firmware_file.c_str());
        this->set_latest_firmware_path(this->firmware_path);

        total_firmwaresize = this->get_fw_size(this->firmware_path);

        client.print_and_log("Firmware ready for FUOTA: %s (%ld bytes)\n", this->firmware_path.c_str(), total_firmwaresize);
        if (total_firmwaresize <= 0)
        {
            client.print_and_log("(%s) -> [ERROR] Firmware file size is zero or negative: %ld bytes\n", client.gateway_id, total_firmwaresize);
            client.dlms_meter_fuota_upload(request_id, FILE_SIZE_NULL, 0);
            return false;
        }
    }

    client.print_and_log("Firmware file validated successfully: %s\n", this->firmware_path.c_str());
    return true;
}

void Fuota::Store_packet_details(const std::vector<std::string> &parts)
{
    std::string addr = parts[1];

    const uint32_t SHORT_MAC_LEN = 8;
    std::string source_addr = addr.substr(addr.length() - SHORT_MAC_LEN);
    std::string pan_id = source_addr.substr(source_addr.length() - 4);
    this->route_string = parts[3]; // Store the full route string for later parsing when building target node frame

    // 0000 | PAN_ID | SOURCE_ADDR
    this->pan_source_addr = "0000" + pan_id + source_addr;

    if (parts.size() > 3)
    {
        std::vector<std::string> nodes = client.split(parts[3], ';');

        if (!nodes.empty())
        {
            std::vector<std::string> hop_parts = client.split(nodes[0], '.');

            if (hop_parts.size() == 2)
            {
                this->Meter_hop_count = std::stoi(hop_parts[0]);

                std::string path = hop_parts[1];

                // Always extract the last SHORT_MAC_LEN characters as the target short MAC
                if (path.length() >= SHORT_MAC_LEN)
                {
                    this->meter_target_mac = path.substr(path.length() - SHORT_MAC_LEN);
                }
                if (this->Meter_hop_count == 0)
                {
                    // direct meter case
                    this->meter_target_mac = path.substr(path.length() - SHORT_MAC_LEN);
                }
                else
                {
                    int bytes_needed = this->Meter_hop_count * SHORT_MAC_LEN;

                    if (path.length() >= bytes_needed)
                    {
                        this->meter_target_mac =
                            path.substr(path.length() - bytes_needed);
                    }
                }
            }
        }
        if (parts.size() > 7)
        {
            this->key_command[0] = 0x03;
            this->key_command[1] = 0xC4;
            this->key_command[2] = parts[7].length() / 2;
            Utility::convert_asc_hex_string_to_bytes(&this->key_command[3],
                                                     (const uint8_t *)parts[7].c_str(),
                                                     parts[7].length());
            this->key_command_length = this->key_command[2] + 3;
        }
    }

    client.print_and_log("Extracted PAN+Source: %s\n", this->pan_source_addr.c_str());

    client.print_and_log("Extracted Target MAC based on hop: %s\n", this->meter_target_mac.c_str());

    client.print_and_log("Meter Hop Count: %d\n", this->Meter_hop_count);

    client.print_and_log("Stored KEY COMMAD : ");
    for (int i = 0; i < this->key_command_length; i++)
    {
        client.print_and_log("%02X ", this->key_command[i]);
    }
    client.print_and_log("\n");
}

int Fuota::handle_gateway_silence(uint8_t *buf, int len, int request_id)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    // Extract source address part for destination (skip 8-char PAN prefix)
    std::string dest_addr = this->pan_source_addr.substr(8);

    len = build_prettymesh_packet(
        buf, 0x2E, 0x03,
        this->pan_source_addr,
        0, dest_addr,
        fuota_enable, sizeof(fuota_enable));

    client.set_recv_timeout_for_client(12);

    if (client.write_to_client(buf, len) != SUCCESS)
    {
        client.print_and_log("[❌ METER FUOTA ERROR] Failed to send initial packet\n");
        return FAILURE;
    }

    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t timeout_retry = 1;
    uint8_t invalid_resp = 0;

    while (true)
    {
        int ret = client.receive_data_and_validate_response();
        switch (ret)
        {
        //--------------------------------------------------
        case SUCCESS:
        {
            client.print_and_log("[✅ SUCCESS] Gateway path silenced: %s\n", dest_addr.c_str());
            silenced_nodes.push_back({dest_addr, 0}); // Store silenced node with hop count 0 for later unsilencing

            std::string mac_addr = "3CC1F601" + dest_addr; // Construct full MAC for DB using dest_addr which is source of packet and target of silence

            // Update DB → gateway node silenced (hop_count=0, Fuota_status=1)
            // insert_fuota_Unsilenced_meter_details_in_db with nullptr meter_mac
            // uses dcuid itself as meter_mac_str (gateway self-silence)
            char query_buf[512] = {0};
            client.insert_fuota_Unsilenced_meter_details_in_db(
                query_buf,
                (unsigned char *)mac_addr.c_str(), //
                (unsigned char *)client.gateway_id,
                1,  // Fuota_status=1 silenced
                0); // hop_count=0 gateway direct path
            client.print_and_log("[SILENCE] Gateway node silenced — waiting 30s before continuing...\n");
            this->wait_after_flash(30, this->thread_run);
            client.print_and_log("[SILENCE] Wait done...\n");
            return SUCCESS;
        }

        //--------------------------------------------------
        case POLL_TIMEOUT:
            if (poll_retry < 3)
            {
                client.print_and_log(
                    "[⏰ POLL_TIMEOUT] Retrying - RequestID=%d | Retry %d/3\n",
                    request_id, poll_retry);
                poll_retry++;
                if (!client.resend_packet(buf, len, request_id))
                {
                    client.print_and_log("[ERROR] resend_packet failed on POLL_TIMEOUT\n");
                    return FAILURE;
                }
                continue;
            }
            client.print_and_log(
                "[⏰ POLL_TIMEOUT] Retry limit reached - RequestID=%d | Retry %d/3\n",
                request_id, poll_retry);
            if (!invalid_resp)
            {
                client.print_and_log("[INVALID RESPONSE FLAG] = %d\n", invalid_resp);
                client.print_and_log("❌ Gateway did not respond — marking DISCONNECTED\n");
                client.gatewayStatus = Status::DISCONNECTED;
                return POLL_TIMEOUT;
            }
            return FAILURE;

        //--------------------------------------------------
        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            invalid_resp = 1;
            client.need_to_validate_src_addr = true;
            client.print_and_log(
                "[ℹ️ INFO] Waiting for valid response / command completion"
                " - RequestID=%d\n",
                request_id);
            continue;

        //--------------------------------------------------
        case PMESH_ERROR:
            client.print_and_log(
                "[❌ PMESH ERROR] RequestID=%d | Retry %d/3\n",
                request_id, pmesh_retry);
            if (pmesh_retry >= 3)
            {
                client.print_and_log(
                    "[❌ PMESH ERROR] Retry limit reached - RequestID=%d\n",
                    request_id);
                client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 1);
                return FAILURE;
            }
            pmesh_retry++;
            if (!client.resend_packet(buf, len, request_id))
            {
                client.print_and_log("[ERROR] resend_packet failed on PMESH_ERROR\n");
                return FAILURE;
            }
            continue;

        //--------------------------------------------------
        case TIMEOUT_RECEIVED:
            client.print_and_log(
                "[⏰ TIMEOUT] RequestID=%d | Retry %d/3\n",
                request_id, timeout_retry);
            if (timeout_retry >= 3)
            {
                client.print_and_log(
                    "[⏰ TIMEOUT] Retry limit reached - RequestID=%d\n",
                    request_id);
                return FAILURE;
            }
            timeout_retry++;
            if (!client.resend_packet(buf, len, request_id))
            {
                client.print_and_log("[ERROR] resend_packet failed on TIMEOUT\n");
                return FAILURE;
            }
            continue;

        //--------------------------------------------------
        default:
            client.print_and_log(
                "[WARN] Unknown response code %d - RequestID=%d\n",
                ret, request_id);
            return FAILURE;
        }
    }
}

int Fuota::build_prettymesh_packet(uint8_t *buf, uint8_t start_byte, uint8_t packet_type, std::string pan_source, uint8_t hop_count, std::string dest_mac, const uint8_t *payload, int payload_len)
{
    memset(buf, 0, 512);

    buf[0] = start_byte;
    buf[2] = packet_type;

    // PAN + SOURCE
    Utility::convert_asc_hex_string_to_bytes(&buf[3],
                                             (const uint8_t *)pan_source.c_str(),
                                             pan_source.length());

    buf[11] = 0x00;
    buf[12] = hop_count;

    // destination bytes
    int dest_len = dest_mac.length() / 2;

    Utility::convert_asc_hex_string_to_bytes(&buf[13],
                                             (const uint8_t *)dest_mac.c_str(),
                                             dest_mac.length());

    // payload
    memcpy(&buf[13 + dest_len], payload, payload_len);

    this->BASE_HDR_LEN = 13 + dest_len; // base header length without payload
    int len = 13 + dest_len + payload_len;

    buf[1] = len - 1; // length byte excludes start byte

    return len;
}

bool Fuota::is_node_already_silenced(const std::string &mac)
{
    return std::any_of(silenced_nodes.begin(), silenced_nodes.end(),
                       [&mac](const std::pair<std::string, int> &entry)
                       {
                           return entry.first == mac;
                       });
}

bool Fuota::parse_hex_mac(const std::string &hex_mac, uint8_t *out_mac, size_t out_len)
{
    if (!out_mac || out_len != 8)
        return false;

    if (hex_mac.empty() || (hex_mac.length() % 2) != 0 || hex_mac.length() > 16)
        return false;

    if (!std::all_of(hex_mac.begin(), hex_mac.end(), ::isxdigit))
        return false;

    std::string normalized = hex_mac;
    if (hex_mac.length() == 8)
    {
        // short 4-byte eye MAC; pad left to full 8-byte representation
        normalized = std::string(8, '0') + hex_mac;
    }

    // Should be exactly 16 hex digits now
    if (normalized.length() != 16)
        return false;

    for (int i = 0; i < 8; i++)
    {
        std::string byte_str = normalized.substr(i * 2, 2);
        try
        {
            out_mac[i] = static_cast<uint8_t>(std::stoul(byte_str, nullptr, 16));
        }
        catch (const std::exception &e)
        {
            (void)e;
            return false;
        }
    }

    return true;
}

int Fuota::handle_target_and_network_silence(uint8_t *buf, int len, int request_id)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    const int SHORT_MAC_LEN = 8;

    std::vector<std::string> routes = client.split(this->route_string, ';');
    bool target_silenced = false;

    //---------------------------------------
    // STEP 1 : Silence Target Meter
    // Parse dest_path from route_string — NOT from meter_target_mac
    //---------------------------------------
    for (size_t r = 0; r < routes.size() && !target_silenced; r++)
    {
        client.print_and_log("[INFO] Trying route %zu of %zu\n", r + 1, routes.size());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Skipping malformed route at index %zu\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);
        std::string path = hop_parts[1];

        // ── Extract correct short MAC dest_path from full-MAC route_string path ──
        std::string dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] extract_dest_path failed for route %zu (hop=%d path=%s)\n",
                                 r, hop_count, path.c_str());
            continue;
        }

        // Target short MAC = last 8 chars of dest_path
        std::string target_dest_short = dest_path.substr(dest_path.length() - SHORT_MAC_LEN);

        client.print_and_log("[INFO] dest_path=%s target_dest_short=%s hop=%d\n",
                             dest_path.c_str(), target_dest_short.c_str(), hop_count);

        if (is_node_already_silenced(dest_path))
        {
            client.print_and_log("[INFO] Target already silenced: %s\n", dest_path.c_str());
            target_silenced = true;
            break;
        }

        // silence_node receives short MAC path directly — no conversion inside
        target_silenced = silence_node(
            buf, len, request_id,
            dest_path,         // ← short MAC path  "0134830254269248"
            target_dest_short, // ← target label    "54269248"
            false);

        if (target_silenced)
            silenced_nodes.push_back({dest_path, hop_count}); // ← store short MAC path
        else
            return FAILURE; // If we fail to silence the target on any route, we should exit immediately without trying other routes, since the target must be silenced before we can proceed with network silence.
    }

    //---------------------------------------
    // STEP 2 : Target silence FAILED
    //---------------------------------------
    if (!target_silenced)
    {
        client.print_and_log("[ERROR] Failed to silence target node across all routes\n");
        if (client.gatewayStatus == DISCONNECTED)
        {
            client.dlms_meter_fuota_upload(request_id, GATEWAY_DISCONNECTED, 1);
            return FAILURE; // Exit
        }
        // unsilence_all_nodes(buf, len, request_id);
        client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 1);
        return FAILURE;
    }

    //---------------------------------------
    // STEP 3 : Silence remaining network nodes
    // source_route_network already returns short MAC paths — no conversion needed
    //---------------------------------------
    client.print_and_log("[INFO] Target silenced. Now silencing remaining network nodes...\n");

    std::vector<std::string> network_nodes =
        client.get_network_nodes_from_source_route_table(client.gateway_id);

    std::vector<std::string> silenced_routes;

    for (auto &node : network_nodes)
    {
        // node is already a short MAC path e.g. "A3535587" or "A3535587A3535588"
        int hop_count = (int)(node.length() / SHORT_MAC_LEN);

        if (hop_count < 1 || (node.length() % SHORT_MAC_LEN) != 0)
        {
            client.print_and_log("[WARN] Invalid node path length %zu: %s — skipping\n",
                                 node.length(), node.c_str());
            continue;
        }

        if (is_node_already_silenced(node))
        {
            client.print_and_log("[INFO] Node %s already silenced, skipping\n", node.c_str());
            continue;
        }

        bool is_intermediate = false;
        for (const auto &silenced_route : silenced_routes)
        {
            if (silenced_route.find(node) != std::string::npos)
            {
                is_intermediate = true;
                client.print_and_log("[INFO] Skipping node %s — intermediate of silenced route %s\n",
                                     node.c_str(), silenced_route.c_str());
                break;
            }
        }
        if (is_intermediate)
            continue;

        // dest_short = last 8 chars of short MAC path
        std::string dest_short = node.substr(node.length() - SHORT_MAC_LEN);

        bool node_silenced = silence_node(
            buf, len, request_id,
            node, // ← short MAC path from source_route_network
            dest_short,
            true);

        if (node_silenced)
        {
            silenced_nodes.push_back({node, hop_count});
            if (hop_count > 1)
            {
                silenced_routes.push_back(node);
                client.print_and_log("[INFO] Recorded route %s\n", node.c_str());
            }
        }
        else
        {
            client.print_and_log("[WARN] Could not silence node %s — continuing\n",
                                 dest_short.c_str());
        }
    }

    client.print_and_log("[INFO] Network silence phase completed\n");
    return SUCCESS;
}

int Fuota::handle_key_command(uint8_t *buf, int &len)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    if (this->key_command_length == 0)
    {
        client.print_and_log("[ERROR] Key command not populated\n");
        return FAILURE;
    }

    // RX frame: 2A 10 04 [gw_mac_4] [node_mac_4] [panid_3] seq cmd status
    // Fixed 17 bytes — cmd=C4 at buf[len-2], status=00 at buf[len-1]
    const uint32_t RX_MIN_LEN = 17;

    std::vector<std::string> routes = client.split(this->route_string, ';');
    bool key_command_success = false;

    for (size_t r = 0; r < routes.size() && !key_command_success; r++)
    {
        client.print_and_log("[INFO] Key command: trying route %zu of %zu\n",
                             r + 1, routes.size());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Malformed route at index %zu — skipping\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);
        std::string path = hop_parts[1];

        std::string dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                                 hop_count, path.c_str());
            continue;
        }

        client.print_and_log("[INFO] Key command → dest=%s hop=%d\n",
                             dest_path.c_str(), hop_count);

        // TX format: 2E start byte, 09 packet type, then key_command payload
        // key_command layout: [0]=pkt_type(03) [1]=AT_cmd(C4) [2]=data_len [3..]=key_data
        len = build_prettymesh_packet(
            buf, 0x2E, 0x03,
            this->pan_source_addr,
            hop_count,
            dest_path,
            this->key_command, this->key_command_length);

        // key_command[1] = 0xC4 — used by receive_data_and_validate_response
        // to match against the cmd byte in the RX frame
        client.meter_pkt_type = this->key_command[0];
        client.print_and_log("[METER PACKET TYPE TX] = %02X\n", client.meter_pkt_type);

        client.set_recv_timeout_for_client(12);

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[ERROR] Failed to send key_command — trying next route\n");
            continue;
        }

        uint8_t poll_retry = 1;
        uint8_t pmesh_retry = 1;
        uint8_t timeout_retry = 1;
        uint8_t invalid_resp = 0;
        bool done = false;

        while (!done)
        {
            int ret = client.receive_data_and_validate_response();

            switch (ret)
            {
            case SUCCESS:
                if (client.buffer_rx_length < RX_MIN_LEN)
                {
                    client.print_and_log(
                        "[ERROR] Key command RX too short: %u < %u\n",
                        client.buffer_rx_length, RX_MIN_LEN);
                    ret = INVALID_RESPONSE;
                    break;
                }

                // Validate: cmd byte = C4, status byte = 00
                // RX layout: ... cmd(C4) status(00)  ← last two bytes
                if (client.client_rx_buffer[client.buffer_rx_length - 2] != 0xC4 ||
                    client.client_rx_buffer[client.buffer_rx_length - 1] != 0x00)
                {
                    client.print_and_log(
                        "[ERROR] Key command RX: unexpected cmd=0x%02X status=0x%02X\n",
                        client.client_rx_buffer[client.buffer_rx_length - 2],
                        client.client_rx_buffer[client.buffer_rx_length - 1]);
                    ret = INVALID_RESPONSE;
                    break;
                }

                client.print_and_log(
                    "[SUCCESS] Key command accepted via route %zu\n", r + 1);
                key_command_success = true;
                done = true;
                break;

            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    client.print_and_log(
                        "[POLL_TIMEOUT] Key command | Retry %d/3\n", poll_retry);
                    poll_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log(
                    "[POLL_TIMEOUT] Retry limit reached — trying next route\n");
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                done = true;
                break;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = 1;
                client.need_to_validate_src_addr = true;
                client.print_and_log(
                    "[INFO] Key command: waiting for valid response\n");
                break; // stay in loop

            case PMESH_ERROR:
                if (pmesh_retry < 3)
                {
                    client.print_and_log(
                        "[PMESH ERROR] Key command | Retry %d/3\n", pmesh_retry);
                    pmesh_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log(
                    "[PMESH ERROR] Retry limit reached — trying next route\n");
                done = true;
                break;

            case TIMEOUT_RECEIVED:
                if (timeout_retry < 3)
                {
                    client.print_and_log(
                        "[TIMEOUT] Key command | Retry %d/3\n", timeout_retry);
                    timeout_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log(
                    "[TIMEOUT] Retry limit reached — trying next route\n");
                done = true;
                break;

            default:
                client.print_and_log(
                    "[WARN] Unknown response %d — trying next route\n", ret);
                done = true;
                break;
            }
        } // while !done
    } // for routes

    if (!key_command_success)
    {
        client.print_and_log("[ERROR] Key command failed on all routes\n");
        return FAILURE;
    }

    client.print_and_log("[INFO] Key command phase completed successfully\n");
    return SUCCESS;
}

SilenceResult Fuota::send_silence_packet(uint8_t *buf, int &len, int request_id, const std::string &path, int hop_count, const char *node_label, const char *path_label)
{
    const int MAX_RETRY = 3;

    len = build_prettymesh_packet(
        buf, 0x2E, 0x03,
        this->pan_source_addr,
        hop_count,
        path,
        fuota_enable, sizeof(fuota_enable));

    client.set_recv_timeout_for_client(12);

    if (client.write_to_client(buf, len) != SUCCESS)
    {
        client.print_and_log("[WARN] Send failed on %s path for node %s\n",
                             path_label, node_label);
        return SilenceResult::DONE;
    }

    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t timeout_retry = 1;
    uint8_t invalid_resp = 0;

    while (true)
    {
        int ret = client.receive_data_and_validate_response();
        switch (ret)
        {
        //--------------------------------------------------
        case SUCCESS:
            client.print_and_log("[✅ SUCCESS] Node %s silenced via %s path: %s\n",
                                 node_label, path_label, path.c_str());
            return SilenceResult::SILENCED;

        //--------------------------------------------------
        case POLL_TIMEOUT:
            if (poll_retry < MAX_RETRY)
            {
                client.print_and_log(
                    "[⏰ POLL_TIMEOUT] Node %s %s path | Retry %d/%d\n",
                    node_label, path_label, poll_retry, MAX_RETRY);
                poll_retry++;
                if (!client.resend_packet(buf, len, request_id))
                    return SilenceResult::DONE;
                continue;
            }
            client.print_and_log(
                "[⏰ POLL_TIMEOUT] Node %s %s path retry limit reached"
                " — NOT trying alternate\n",
                node_label, path_label);
            if (!invalid_resp)
            {
                client.print_and_log("❌ Gateway did not respond — marking DISCONNECTED\n");
                client.gatewayStatus = Status::DISCONNECTED;
            }
            return SilenceResult::DONE;

        //--------------------------------------------------
        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            invalid_resp = 1;
            client.need_to_validate_src_addr = true;
            client.print_and_log(
                "[ℹ️ INFO] Node %s: waiting for valid response\n", node_label);
            continue;

        //--------------------------------------------------
        case PMESH_ERROR:
            client.print_and_log(
                "[❌ PMESH ERROR] Node %s %s path | Retry %d/%d\n",
                node_label, path_label, pmesh_retry, MAX_RETRY);
            if (pmesh_retry >= MAX_RETRY)
            {
                client.print_and_log(
                    "[❌ PMESH ERROR] Retry limit reached — NOT trying alternate\n");
                return SilenceResult::DONE;
            }
            pmesh_retry++;
            if (!client.resend_packet(buf, len, request_id))
                return SilenceResult::DONE;
            continue;

        //--------------------------------------------------
        case TIMEOUT_RECEIVED:
            if (timeout_retry < MAX_RETRY)
            {
                client.print_and_log(
                    "[⏰ TIMEOUT] Node %s %s path | Retry %d/%d\n",
                    node_label, path_label, timeout_retry, MAX_RETRY);
                timeout_retry++;
                if (!client.resend_packet(buf, len, request_id))
                    return SilenceResult::NEXT_PATH;
                continue;
            }
            client.print_and_log(
                "[⏰ TIMEOUT] Node %s %s path retry limit reached"
                " — trying alternate path\n",
                node_label, path_label);
            return SilenceResult::NEXT_PATH;

        //--------------------------------------------------
        default:
            client.print_and_log(
                "[WARN] Unknown response %d for node %s %s path\n",
                ret, node_label, path_label);
            return SilenceResult::NEXT_PATH;
        }
    }
}

//---------------------------------------
// silence_node — handles primary + alternate
// path_list loop for a single node
// fetch_alternates = false for STEP 1 target
//                  = true  for STEP 3 network nodes
//---------------------------------------
bool Fuota::silence_node(uint8_t *buf, int &len, int request_id,
                         const std::string &primary_path,
                         const std::string &dest_short,
                         bool fetch_alternates)
{
    const int SHORT_MAC_LEN = 8;
    const int MAX_ALT_PATHS = 2;

    std::vector<std::string> path_list;
    path_list.push_back(primary_path);

    bool alternates_fetched = false;

    for (size_t path_idx = 0; path_idx < path_list.size(); path_idx++)
    {
        const std::string &dest_path = path_list[path_idx]; // already short MAC path

        if (dest_path.empty() || dest_path.length() % SHORT_MAC_LEN != 0)
        {
            client.print_and_log("[WARN] Invalid dest_path '%s' at idx %zu — skipping\n",
                                 dest_path.c_str(), path_idx);
            continue;
        }

        // hop_count = number of 8-char short MACs in path
        int current_hops = (int)(dest_path.length() / SHORT_MAC_LEN);

        const char *path_label = (path_idx == 0) ? "primary" : "alternate";

        client.print_and_log("[INFO] Node %s: trying %s path %zu/%zu: dest_path=%s (hop=%d)\n",
                             dest_short.c_str(), path_label,
                             path_idx + 1, path_list.size(),
                             dest_path.c_str(), current_hops);

        SilenceResult result = send_silence_packet(
            buf, len, request_id,
            dest_path, // ← short MAC path passed directly
            current_hops,
            dest_short.c_str(), path_label);

        switch (result)
        {
        case SilenceResult::SILENCED:
        {
            uint8_t meter_mac_bytes[8] = {0};
            bool good_mac = parse_hex_mac(dest_short, meter_mac_bytes, sizeof(meter_mac_bytes));
            if (!good_mac)
                client.print_and_log("[WARN] Invalid dest_short %s\n", dest_short.c_str());

            // Resolve meter MAC to full 8-byte proprietary MAC and pass binary to DB function
            if (good_mac && dest_short.length() == 8)
            {
                meter_mac_bytes[0] = 0x3C;
                meter_mac_bytes[1] = 0xC1;
                meter_mac_bytes[2] = 0xF6;
                meter_mac_bytes[3] = 0x01;
            }

            char query_buf[512] = {0};
            client.insert_fuota_Unsilenced_meter_details_in_db(
                query_buf,
                meter_mac_bytes,
                (unsigned char *)client.gateway_id,
                1, // Fuota_status=1 silenced
                current_hops);
            return true;
        }

        case SilenceResult::DONE:
            return false;

        case SilenceResult::NEXT_PATH:
            if (fetch_alternates && !alternates_fetched)
            {
                std::vector<std::string> alts =
                    client.get_alternate_routes_for_node(client.gateway_id, dest_short);
                size_t alt_count = std::min((int)alts.size(), MAX_ALT_PATHS);
                for (size_t a = 0; a < alt_count; a++)
                    path_list.push_back(alts[a]);
                alternates_fetched = true;
                client.print_and_log("[INFO] Fetched %zu alternate path(s) for node %s\n",
                                     alt_count, dest_short.c_str());
            }
            continue;

        case SilenceResult::RETRY:
            continue;
        }
    }

    return false;
}

int Fuota::handle_sector_read(uint8_t *buf, int &len, int request_id)
{
    (void)request_id;
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    // RX header is always 15 bytes fixed (confirmed from logs)
    const uint32_t RX_MIN_LEN = 19; // 15 hdr + cmd_start + cmd_len + cmd_type + status

    std::vector<std::string> routes = client.split(this->route_string, ';');
    bool sector_read_success = false;

    for (size_t r = 0; r < routes.size() && !sector_read_success; r++)
    {
        client.print_and_log("[INFO] Sector read: trying route %zu of %zu\n",
                             r + 1, routes.size());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Malformed route at index %zu — skipping\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);
        std::string path = hop_parts[1];

        std::string dest_path;
        dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                                 hop_count, path.c_str());
            continue; // or return FAILURE depending on context
        }

        client.print_and_log("[INFO] Sector read → dest=%s hop=%d\n",
                             dest_path.c_str(), hop_count);

        len = build_prettymesh_packet(
            buf, 0x2E, 0x09,
            this->pan_source_addr,
            hop_count,
            dest_path,
            sector_read, sizeof(sector_read));

        client.meter_pkt_type = sector_read[2]; // Store cmd_type for later validation in receive_data_and_validate_response
        client.print_and_log("[METER PACKET TYPE TX] = %02X\n", client.meter_pkt_type);

        client.set_recv_timeout_for_client(12);

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[❌ ERROR] Failed to send sector_read — trying next route\n");
            continue;
        }

        uint8_t poll_retry = 1;
        uint8_t pmesh_retry = 1;
        uint8_t timeout_retry = 1;
        uint8_t invalid_resp = 0;
        bool done = false; // ← replaces goto next_route

        while (!done)
        {
            int ret = client.receive_data_and_validate_response();
            switch (ret)
            {
            case SUCCESS:
                if (client.buffer_rx_length < RX_MIN_LEN)
                {
                    client.print_and_log("[❌ ERROR] Sector read RX too short: %u < %u\n",
                                         client.buffer_rx_length, RX_MIN_LEN);
                    ret = INVALID_RESPONSE; // Treat as invalid response to trigger retry logic
                    break;
                }
                if (client.client_rx_buffer[15] != 0x2D) // start byte of fuota cmd
                {
                    client.print_and_log("[❌ ERROR] Sector read: 15th byte is not 0x2D\n");
                    ret = INVALID_RESPONSE;
                    break;
                }
                this->sector_value = ((client.client_rx_buffer[client.buffer_rx_length - 3] << 8) | client.client_rx_buffer[client.buffer_rx_length - 2]);
                client.print_and_log("[✅ SUCCESS] Sector read via route %zu || Sector Value: %u\n", r + 1, this->sector_value);
                sector_read_success = true;
                done = true;
                break;

            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ POLL_TIMEOUT] Sector read | Retry %d/3\n", poll_retry);
                    poll_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[⏰ POLL_TIMEOUT] Retry limit — next route\n");
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                done = true;
                break;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = 1;
                client.need_to_validate_src_addr = true;
                client.print_and_log("[ℹ️ INFO] Sector read: waiting for valid response\n");
                break; // stay in loop

            case PMESH_ERROR:
                if (pmesh_retry < 3)
                {
                    client.print_and_log(
                        "[❌ PMESH ERROR] Sector read | Retry %d/3\n", pmesh_retry);
                    pmesh_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[❌ PMESH ERROR] Retry limit — next route\n");
                done = true;
                break;

            case TIMEOUT_RECEIVED:
                if (timeout_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ TIMEOUT] Sector read | Retry %d/3\n", timeout_retry);
                    timeout_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[⏰ TIMEOUT] Retry limit — next route\n");
                done = true;
                break;

            default:
                client.print_and_log("[WARN] Unknown response %d — next route\n", ret);
                done = true;
                break;
            }
        } // while !done
    } // for routes

    if (!sector_read_success)
    {
        client.print_and_log("[❌ ERROR] Sector read failed on all routes\n");
        return FAILURE; // ← caller handles unsilence + DB
    }

    client.print_and_log("[INFO] Sector read phase completed successfully\n");
    return SUCCESS;
}

int Fuota::handle_FW_sector_count_read(uint8_t *buf, int len, int request_id)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');
    bool sector_read_success = false;

    std::vector<std::string> first_route_parts = client.split(routes[0], '.');

    if (first_route_parts.size() != 2)
    {
        client.print_and_log("[ERROR] Invalid primary route\n");
        return FAILURE;
    }

    int primary_hop_count = std::stoi(first_route_parts[0]);

    client.print_and_log(
        "[INFO] Primary route hop count = %d\n",
        primary_hop_count);

    //---------------------------------------
    // Try each route for sector read
    //---------------------------------------
    for (size_t r = 0; r < routes.size() && !sector_read_success; r++)
    {
        client.print_and_log("[INFO] Trying route %zu of %zu\n", r + 1, routes.size());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Skipping malformed route at index %zu\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);

        //----------------------------------
        // Skip routes with different hop
        //----------------------------------
        if (hop_count != primary_hop_count)
        {
            client.print_and_log("[WARN] Skipping route %zu due to hop count mismatch "
                                 "(expected %d, got %d)\n",
                                 r + 1, primary_hop_count, hop_count);
            continue;
        }
        std::string path = hop_parts[1];

        // Extract dest path: last (hop_count * 8) chars from path
        std::string dest_path;
        dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                                 hop_count, path.c_str());
            continue; // or return FAILURE depending on context
        }

        client.print_and_log("[INFO] FW Sector count read → dest=%s hop=%d\n",
                             dest_path.c_str(), hop_count);
        session.header_len = 13;
        if (hop_count == 0)
        {
            session.header_len += 4;
        }
        else
        {
            session.header_len += (hop_count * 4);
        }
        meter_initiate_fw_info[4] = this->total_firmwaresize >> 24;
        meter_initiate_fw_info[5] = this->total_firmwaresize >> 16;
        meter_initiate_fw_info[6] = this->total_firmwaresize >> 8;
        meter_initiate_fw_info[7] = this->total_firmwaresize;
        meter_initiate_fw_info[8] = this->get_max_page_count(this->total_firmwaresize) >> 8;
        meter_initiate_fw_info[9] = this->get_max_page_count(this->total_firmwaresize);
        meter_initiate_fw_info[10] = this->get_max_sub_page_count(session.header_len);
        this->command_length = meter_initiate_fw_info[1] + 1;
        meter_initiate_fw_info[this->command_length - 1] = this->calculate_checksum(meter_initiate_fw_info, meter_initiate_fw_info[1]);

        // Build sector_read packet
        // packet_type = 0x09 (differs from silence 0x03)
        len = build_prettymesh_packet(
            buf, 0x2E, 0x09,
            this->pan_source_addr,
            hop_count,
            dest_path,
            meter_initiate_fw_info, sizeof(meter_initiate_fw_info));

        client.set_recv_timeout_for_client(12);

        client.meter_pkt_type = meter_initiate_fw_info[2]; // Store meter packet type for response validation

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[❌ ERROR] Failed to send FW sector Count read packet\n");
            continue; // try next route
        }

        uint8_t poll_retry = 1;
        uint8_t pmesh_retry = 1;
        uint8_t timeout_retry = 1;
        uint8_t invalid_resp = 0;

        while (true)
        {
            int ret = client.receive_data_and_validate_response();
            switch (ret)
            {
            //--------------------------------------------------
            case SUCCESS:
            {
                // Guard minimum length before accessing status byte
                if (client.buffer_rx_length < 2)
                {
                    client.print_and_log("[❌ ERROR] RX too short to read status byte: %u\n",
                                         client.buffer_rx_length);
                    goto next_route;
                }

                uint8_t status_byte = client.client_rx_buffer[client.buffer_rx_length - 2];

                client.print_and_log("[RX] Status byte = 0x%02X (index=%u)\n",
                                     status_byte, client.buffer_rx_length - 2);

                switch (status_byte)
                {
                case 0x00:
                    client.print_and_log("[✅ SUCCESS] FW sector Count read success via route %zu\n",
                                         r + 1);
                    sector_read_success = true;
                    break; // ← exits inner switch → hits outer break → exits while

                case 0x01:
                    client.print_and_log("[❌ FAILURE] Insufficient space for image storage "
                                         "via route %zu\n",
                                         r + 1);
                    goto next_route; // ← fatal for this route, no retry

                case 0x02:
                    client.print_and_log("[❌ FAILURE] PAGE/SECTOR count mismatch — "
                                         "DCU vs NIC card via route %zu\n",
                                         r + 1);
                    goto next_route;

                case 0x03:
                    client.print_and_log("[❌ FAILURE] SUBPAGE count mismatch — "
                                         "DCU vs NIC card via route %zu\n",
                                         r + 1);
                    goto next_route;

                default:
                    client.print_and_log("[WARN] Unknown status byte 0x%02X via route %zu\n",
                                         status_byte, r + 1);
                    goto next_route;
                }
                break;
            }

            //--------------------------------------------------
            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ POLL_TIMEOUT] FW sector Count read | Retry %d/3\n", poll_retry);
                    poll_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[⏰ POLL_TIMEOUT] Retry limit reached — marking DISCONNECTED\n");
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                goto next_route;

            //--------------------------------------------------
            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = 1;
                client.need_to_validate_src_addr = true;
                client.print_and_log(
                    "[ℹ️ INFO] FW sector Count read: waiting for valid response\n");
                continue;

            //--------------------------------------------------
            case PMESH_ERROR:
                if (pmesh_retry < 3)
                {
                    client.print_and_log(
                        "[❌ PMESH ERROR] FW sector Count read | Retry %d/3\n", pmesh_retry);
                    pmesh_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[❌ PMESH ERROR] Retry limit reached\n");
                goto next_route;

            //--------------------------------------------------
            case TIMEOUT_RECEIVED:
                if (timeout_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ TIMEOUT] FW sector Count read | Retry %d/3\n", timeout_retry);
                    timeout_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[⏰ TIMEOUT] Retry limit reached — trying next route\n");
                goto next_route;

            //--------------------------------------------------
            default:
                client.print_and_log(
                    "[WARN] Unknown response %d during sector read\n", ret);
                goto next_route;
            }
            break; // only reached on SUCCESS
        }

    next_route:
        if (sector_read_success)
            break;

        client.print_and_log("[INFO] Route %zu failed, trying next\n", r + 1);
    }

    //---------------------------------------
    // Sector read FAILED across all routes
    // → unsilence all silenced nodes
    //---------------------------------------
    if (!sector_read_success)
    {
        client.print_and_log(
            "[ERROR] FW sector Count read failed on all routes — unsilencing nodes\n");

        // unsilence_all_nodes(buf, len, request_id); // ← replaces entire for loop
        return FAILURE;
    }

    client.print_and_log("[INFO] FW sector Count read phase completed successfully\n");
    return SUCCESS;
}

int Fuota::handle_erase_flash(uint8_t *buf, int len, int request_id)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');
    bool erase_flash_success = false;

    //---------------------------------------
    // Try each route for sector read
    //---------------------------------------
    for (size_t r = 0; r < routes.size() && !erase_flash_success; r++)
    {
        client.print_and_log("[INFO] Trying route %zu of %zu\n", r + 1, routes.size());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Skipping malformed route at index %zu\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);
        std::string path = hop_parts[1];

        // Extract dest path: last (hop_count * 8) chars from path
        std::string dest_path;
        dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                                 hop_count, path.c_str());
            continue; // or return FAILURE depending on context
        }

        client.print_and_log("[INFO] Erase Flash → dest=%s hop=%d\n",
                             dest_path.c_str(), hop_count);

        // Build sector_read packet
        // packet_type = 0x09 (differs from silence 0x03)
        len = build_prettymesh_packet(
            buf, 0x2E, 0x09,
            this->pan_source_addr,
            hop_count,
            dest_path,
            meter_Erase_flash_area, sizeof(meter_Erase_flash_area));

        client.set_recv_timeout_for_client(12);

        const int RX_CMD_STATUS = 19;                      // 15 + 4
        client.meter_pkt_type = meter_Erase_flash_area[2]; // Store erase flash type for response validation

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[❌ ERROR] Failed to send erase_flash packet\n");
            continue; // try next route
        }

        uint8_t poll_retry = 1;
        uint8_t pmesh_retry = 1;
        uint8_t timeout_retry = 1;
        uint8_t invalid_resp = 0;

        while (true)
        {
            int ret = client.receive_data_and_validate_response();
            switch (ret)
            {
            //--------------------------------------------------
            case SUCCESS:
            {
                uint8_t rx_status = client.client_rx_buffer[RX_CMD_STATUS];
                if (rx_status == 0x00)
                {
                    client.print_and_log("[✅ SUCCESS] Erase Flash success via route %zu\n", r + 1);
                    erase_flash_success = true;
                    break;
                }
                else
                {
                    client.print_and_log("[❌ FAILED] Erase Flash failed via route %zu || [STATUS] = %s\n", r + 1, (rx_status == 0xFF) ? "CHECKSUM ERROR" : "OTHER ERROR");
                    goto next_route;
                }
            }

            //--------------------------------------------------
            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ POLL_TIMEOUT] Erase Flash | Retry %d/3\n", poll_retry);
                    poll_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[⏰ POLL_TIMEOUT] Retry limit reached — marking DISCONNECTED\n");
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                goto next_route;

            //--------------------------------------------------
            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = 1;
                client.need_to_validate_src_addr = true;
                client.print_and_log(
                    "[ℹ️ INFO] Erase Flash: waiting for valid response\n");
                continue;

            //--------------------------------------------------
            case PMESH_ERROR:
                if (pmesh_retry < 3)
                {
                    client.print_and_log(
                        "[❌ PMESH ERROR] Erase Flash | Retry %d/3\n", pmesh_retry);
                    pmesh_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[❌ PMESH ERROR] Retry limit reached\n");
                goto next_route;

            //--------------------------------------------------
            case TIMEOUT_RECEIVED:
                if (timeout_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ TIMEOUT] Erase Flash | Retry %d/3\n", timeout_retry);
                    timeout_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[⏰ TIMEOUT] Retry limit reached — trying next route\n");
                goto next_route;

            //--------------------------------------------------
            default:
                client.print_and_log(
                    "[WARN] Unknown response %d during Erase Flash\n", ret);
                goto next_route;
            }
            break; // only reached on SUCCESS
        }

    next_route:
        if (erase_flash_success)
            break;

        client.print_and_log("[INFO] Route %zu failed, trying next\n", r + 1);
    }

    //---------------------------------------
    // Sector read FAILED across all routes
    // → unsilence all silenced nodes
    //---------------------------------------
    if (!erase_flash_success)
    {
        client.print_and_log(
            "[ERROR] Erase Flash failed on all routes — unsilencing nodes\n");

        return FAILURE;
    }

    client.print_and_log("[INFO] Erase Flash phase completed successfully\n");
    return SUCCESS;
}

int Fuota::handle_FW_image_transfer(uint8_t *buf, int len, int request_id)
{
    (void)request_id;
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');
    if (routes.empty())
    {
        client.print_and_log("[ERROR] No routes available\n");
        return FAILURE;
    }

    /* --- parse primary route hop count once — used as reference for all fallbacks --- */
    std::vector<std::string> primary_hop_parts = client.split(routes[0], '.');
    if (primary_hop_parts.size() != 2)
    {
        client.print_and_log("[WARN] Malformed primary route\n");
        return FAILURE;
    }
    const int primary_hop_count = std::stoi(primary_hop_parts[0]);

    client.print_and_log("[INFO] FW Image Transfer — primary_hop_count=%d routes=%zu\n",
                         primary_hop_count, routes.size());

    const int RX_HDR_LEN = 15;
    const int RX_CMD_SUBPAGE = RX_HDR_LEN + 4;                         // 19
    const int RX_CMD_PAGE_HI = RX_HDR_LEN + 5;                         // 20
    const int RX_CMD_PAGE_LO = RX_HDR_LEN + 6;                         // 21
    const int RX_CMD_STATUS = RX_HDR_LEN + 7;                          // 22
    const uint32_t RX_MIN_LEN = static_cast<uint32_t>(RX_HDR_LEN + 9); // 24

    bool transfer_success = false;

    /* ================================================================
       ROUTE LOOP — try each route, skip if hop count differs from primary
       ================================================================ */
    for (size_t r = 0; r < routes.size() && !transfer_success; r++)
    {
        client.gatewayStatus = Status::CONNECTED;
        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Malformed route at index %zu — skipping\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);
        std::string path = hop_parts[1];

        /* --- KEY GUARD: skip route if hop count differs from primary --- */
        if (r > 0 && hop_count != primary_hop_count)
        {
            client.print_and_log(
                "[INFO] Route %zu skipped — hop_count=%d != primary_hop_count=%d\n",
                r + 1, hop_count, primary_hop_count);
            continue;
        }

        std::string dest_path;
        dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                                 hop_count, path.c_str());
            continue; // or return FAILURE depending on context
        }
        client.print_and_log("[INFO] FW Image Transfer → route=%zu dest=%s hop=%d\n",
                             r + 1, dest_path.c_str(), hop_count);

        this->BASE_HDR_LEN = 13;
        this->BASE_HDR_LEN += (hop_count <= 1) ? 4 : (4 * hop_count);

        len = build_prettymesh_packet(
            buf, 0x2E, 0x09,
            this->pan_source_addr,
            hop_count, dest_path,
            meter_image_transfer, sizeof(meter_image_transfer));

        client.meter_pkt_type = meter_image_transfer[2];
        memcpy(this->meter_image_tf_command, buf, len);

        // ================================================================
        // FIX #2 — Resume-aware position + counter init.
        //
        // If this->meter_fuota_resuming is set (i.e. the checkpoint
        // restore just put page_count / subpage_count / sector_value
        // back and we are NOT a fresh transfer), seek the file to the
        // exact byte offset those values describe and keep the
        // counters. If not, behave exactly as before: file at 0,
        // page 0, sub 0.
        // ================================================================
        if (this->meter_fuota_resuming)
        {
            long long resume_offset =
                (long long)this->page_count * (long long)this->sector_value +
                (long long)this->subpage_count *
                    (long long)this->get_max_payload_size(this->BASE_HDR_LEN);

            // Clamp to file size if the saved page/subpage is past EOF
            // (the next fread will then hit Case-A EOF — correct).
            if (this->total_firmwaresize > 0 &&
                resume_offset > this->total_firmwaresize)
            {
                resume_offset = this->total_firmwaresize;
            }

            client.print_and_log(
                "[RESUME] handle_FW_image_transfer: restored page=%d sub=%d "
                "sector_value=%u base_hdr_len=%d max_sub=%d — seeking file to offset=%lld\n",
                this->page_count, this->subpage_count,
                (unsigned)this->sector_value, this->BASE_HDR_LEN,
                this->get_max_sub_page_count(this->BASE_HDR_LEN),
                resume_offset);

            if (fseeko(this->fouta_read_fd, resume_offset, SEEK_SET) != 0)
            {
                client.print_and_log("[❌ ERROR] fseeko failed on resume: %s\n",
                                     strerror(errno));
                return FAILURE;
            }

            this->meter_fuota_resuming = false; // consumed
        }
        else
        {
            fseek(this->fouta_read_fd, 0, SEEK_SET);
            this->page_count = 0;
            this->subpage_count = 0;
        }
        // ================================================================
        // END FIX #2
        // ================================================================

        bool need_seek = false;
        int mismatch_retry = 0;
        const int MAX_MISMATCH_RETRY = 3;
        bool route_failed = false;

        /* ============================================================
           PAGE/SUBPAGE TRANSFER LOOP
           ============================================================ */
        while (page_count < get_max_page_count(this->total_firmwaresize) && !route_failed)
        {
            handle_meter_fuota_cancel(); // Check for cancel signal on each page iteration
            bool last_subpage = (this->subpage_count ==
                                 get_max_sub_page_count(this->BASE_HDR_LEN) - 1);

            if (need_seek)
            {
                long sector = this->sector_value;
                long payload = this->get_max_payload_size(this->BASE_HDR_LEN);
                long long offset = (long long)this->page_count * sector +
                                   (long long)this->subpage_count * payload;

                client.print_and_log("[SEEK] offset=%lld (Page=%d Sub=%d)\n",
                                     offset, this->page_count, this->subpage_count);

                if (fseeko(this->fouta_read_fd, offset, SEEK_SET) != 0)
                {
                    client.print_and_log("[❌ ERROR] fseeko failed: %s\n", strerror(errno));
                    route_failed = true;
                    break;
                }
                need_seek = false;
            }

            size_t expected_len = last_subpage
                                      ? get_min_payload_size(this->BASE_HDR_LEN)
                                      : get_max_payload_size(this->BASE_HDR_LEN);

            memset(this->ffile_rxdata, 0, sizeof(this->ffile_rxdata));
            this->payload_len = fread(this->ffile_rxdata, 1, expected_len,
                                      this->fouta_read_fd);

            /* -----------------------------------------------------------------
               EOF HANDLING — instead of exiting, pad remaining bytes with 0x00
               so the meter flash (which is sector-erased to 0xFF by default but
               we send explicit 0x00) receives a deterministic full-sector image
               and the gateway CRC covers the same byte count as the meter CRC.

               Three cases:
                 A) payload_len == 0 AND subpage_count == 0
                      → EOF fell exactly on a page boundary — clean stop.
                 B) payload_len == 0 AND subpage_count > 0
                      → EOF between subpages — send this and all remaining
                        subpages of the current page filled with 0x00.
                 C) 0 < payload_len < expected_len  (partial fread)
                      → EOF mid-subpage — zero-pad the tail of this subpage
                        and continue; next fread will hit case B/A.
            ----------------------------------------------------------------- */
            if (this->payload_len == 0)
            {
                if (this->subpage_count == 0)
                {
                    /* Case A — clean page-aligned EOF, nothing more to send */
                    client.print_and_log("[FILE] EOF at page boundary — transfer complete\n");
                    break;
                }

                /* Case B — EOF mid-page: fill entire subpage with 0x00 */
                this->payload_len = expected_len;
                memset(this->ffile_rxdata, 0x00, this->payload_len);
                client.print_and_log(
                    "[FILE] EOF — zero-padding sub=%d page=%d (%zu bytes of 0x00)\n",
                    this->subpage_count, this->page_count, this->payload_len);
            }
            else if (this->payload_len < expected_len)
            {
                /* Case C — partial fread: zero-pad the tail of this subpage */
                client.print_and_log(
                    "[FILE] Partial read %zu/%zu at sub=%d page=%d — padding tail with 0x00\n",
                    this->payload_len, expected_len,
                    this->subpage_count, this->page_count);
                memset(this->ffile_rxdata + this->payload_len, 0x00,
                       expected_len - this->payload_len);
                this->payload_len = expected_len;
            }

            /* ---------- BUILD COMMAND ---------- */
            this->meter_image_tf_command[this->BASE_HDR_LEN + 4] = this->subpage_count;
            this->meter_image_tf_command[this->BASE_HDR_LEN + 5] = this->page_count >> 8;
            this->meter_image_tf_command[this->BASE_HDR_LEN + 6] = this->page_count;

            memcpy(&this->meter_image_tf_command[this->BASE_HDR_LEN + 7],
                   this->ffile_rxdata, this->payload_len);

            this->meter_image_tf_command[this->BASE_HDR_LEN + 1] = (this->payload_len + 7);
            this->meter_image_tf_command[this->BASE_HDR_LEN + 7 + this->payload_len] =
                this->calculate_checksum(
                    &this->meter_image_tf_command[this->BASE_HDR_LEN],
                    this->meter_image_tf_command[this->BASE_HDR_LEN + 1]);

            uint16_t total_len = static_cast<uint16_t>(
                this->BASE_HDR_LEN + 7 + this->payload_len + 1);
            this->meter_image_tf_command[1] = static_cast<uint8_t>(total_len - 1);

            client.print_and_log("[CHK] TX checksum=0x%02X total=%d (Page=%d Sub=%d)\n",
                                 this->meter_image_tf_command[this->BASE_HDR_LEN + 7 + this->payload_len],
                                 total_len, this->page_count, this->subpage_count);

            /* ---------- TX ---------- */
            client.set_recv_timeout_for_client(12);
            if (client.write_to_client(this->meter_image_tf_command, total_len) != SUCCESS)
            {
                client.print_and_log("[❌ ERROR] Send failed Page=%d Sub=%d — trying next route\n",
                                     this->page_count, this->subpage_count);
                route_failed = true;
                break;
            }

            /* ---------- RX ---------- */
            uint8_t poll_retry = 1;
            uint8_t pmesh_retry = 1;
            uint8_t timeout_retry = 1;
            uint8_t invalid_resp = 0;
            bool packet_acked = false;
            bool rx_done = false;

            while (!rx_done)
            {
                int ret = client.receive_data_and_validate_response();
                switch (ret)
                {
                case SUCCESS:
                {
                    if (client.buffer_rx_length < RX_MIN_LEN)
                    {
                        client.print_and_log("[❌ ERROR] RX too short: %u < %u\n",
                                             client.buffer_rx_length, RX_MIN_LEN);
                        route_failed = true;
                        rx_done = true;
                        break;
                    }

                    if (client.has_pending_cancel_meter())
                    {
                        client.print_and_log(
                            "⏹️ [METER FUOTA] 🔄 INTERRUPTING METER FUOTA | Processing CANCEL request\n");
                        client.process_cancelled_meter_fuota_requests();
                    }

                    uint8_t rx_subpage = client.client_rx_buffer[RX_CMD_SUBPAGE];
                    uint16_t rx_page = (static_cast<uint16_t>(
                                            client.client_rx_buffer[RX_CMD_PAGE_HI])
                                        << 8) |
                                       client.client_rx_buffer[RX_CMD_PAGE_LO];
                    uint8_t rx_status = client.client_rx_buffer[RX_CMD_STATUS];

                    client.print_and_log("[RX] Page=%u Sub=%u Status=0x%02X | TX Page=%d Sub=%d\n",
                                         rx_page, rx_subpage, rx_status,
                                         this->page_count, this->subpage_count);

                    if (rx_status == 0x02 || rx_status == 0x03 ||
                        static_cast<int>(rx_page) != this->page_count ||
                        static_cast<int>(rx_subpage) != this->subpage_count)
                    {
                        bool is_page_mismatch = (rx_status == 0x03);
                        bool is_subpage_mismatch = (rx_status == 0x02);

                        client.print_and_log(
                            "[⚠️ MISMATCH] status=0x%02X page_mm=%d subpage_mm=%d"
                            " | Meter Page=%u Sub=%u | Sent Page=%d Sub=%d | Retry %d/%d\n",
                            rx_status, is_page_mismatch, is_subpage_mismatch,
                            rx_page, rx_subpage,
                            this->page_count, this->subpage_count,
                            mismatch_retry + 1, MAX_MISMATCH_RETRY);

                        if (mismatch_retry >= MAX_MISMATCH_RETRY)
                        {
                            client.print_and_log("[❌ MISMATCH] Retry limit — trying next route\n");
                            route_failed = true;
                            rx_done = true;
                            break;
                        }
                        mismatch_retry++;

                        int actual_page = 0, actual_subpage = 0;
                        if (!query_last_sector_page(buf, len, hop_count, dest_path,
                                                    actual_page, actual_subpage))
                        {
                            client.print_and_log("[❌ MISMATCH] query_last_sector_page failed\n");
                            route_failed = true;
                            rx_done = true;
                            break;
                        }

                        // ============================================================
                        // FIX (defensive): use the saved sector_value to compute
                        // max_sub. If sector_value was not restored properly
                        // (e.g. the bug we are fixing), this gives a wrong
                        // max_sub. The snapshot/restore path now restores
                        // sector_value from the checkpoint, so this is correct.
                        // ============================================================
                        int max_sub = (this->meter_max_sub_page_count > 0)
                                          ? this->meter_max_sub_page_count
                                          : this->get_max_sub_page_count(this->BASE_HDR_LEN);

                        if (is_page_mismatch)
                        {
                            if (actual_subpage == max_sub - 1)
                            {
                                this->page_count = actual_page + 1;
                                this->subpage_count = 0;
                            }
                            else
                            {
                                this->page_count = actual_page;
                                this->subpage_count = actual_subpage;
                            }
                        }
                        else if (is_subpage_mismatch)
                        {
                            if (actual_subpage >= max_sub - 1)
                            {
                                this->page_count = actual_page + 1;
                                this->subpage_count = 0;
                            }
                            else
                            {
                                this->page_count = actual_page;
                                this->subpage_count = actual_subpage + 1;
                            }
                        }
                        else
                        {
                            this->page_count = actual_page;
                            this->subpage_count = actual_subpage;
                        }

                        client.meter_pkt_type = 0x06; // Set to 0x06 for mismatch recovery
                        client.print_and_log("[MISMATCH] Synced → Page=%d Sub=%d\n",
                                             this->page_count, this->subpage_count);

                        poll_retry = 1;
                        pmesh_retry = 1;
                        timeout_retry = 1;

                        /* -------------------------------------------------
                           SEEK to the correct file offset.
                           CRITICAL: use BASE_HDR_LEN (not FUOTA_Cmd_Header_Len)
                           so that the payload stride matches what was used
                           when building every TX packet in this route attempt.
                           Using FUOTA_Cmd_Header_Len gives a different (larger)
                           header → smaller payload → wrong stride → wrong offset
                           → mismatched firmware bytes → CRC failure on every
                           subpage from here onward.
                        ------------------------------------------------- */
                        {
                            long long offset =
                                (long long)this->page_count * this->sector_value +
                                (long long)this->subpage_count *
                                    this->get_max_payload_size(this->BASE_HDR_LEN);

                            client.print_and_log(
                                "[MISMATCH] fseeko offset=%lld (Page=%d Sub=%d)\n",
                                offset, this->page_count, this->subpage_count);

                            if (fseeko(this->fouta_read_fd, offset, SEEK_SET) != 0)
                            {
                                client.print_and_log("[❌ ERROR] fseeko failed on mismatch\n");
                                route_failed = true;
                                rx_done = true;
                                break;
                            }
                        }

                        /* Clear the deferred-seek flag: we have already sought to
                           the correct position above, so the outer loop must not
                           seek again using stale page/subpage arithmetic. */
                        need_seek = false;

                        bool mm_last = (this->subpage_count ==
                                        get_max_sub_page_count(this->BASE_HDR_LEN) - 1);
                        size_t mm_expected = mm_last
                                                 ? get_min_payload_size(this->BASE_HDR_LEN)
                                                 : get_max_payload_size(this->BASE_HDR_LEN);

                        memset(this->ffile_rxdata, 0, sizeof(this->ffile_rxdata));
                        this->payload_len = fread(this->ffile_rxdata, 1, mm_expected,
                                                  this->fouta_read_fd);

                        /* Same EOF padding rules apply inside mismatch recovery */
                        if (this->payload_len == 0)
                        {
                            client.print_and_log(
                                "[FILE] EOF on mismatch re-read — zero-padding sub=%d page=%d\n",
                                this->subpage_count, this->page_count);
                            memset(this->ffile_rxdata, 0x00, mm_expected);
                            this->payload_len = mm_expected;
                        }
                        else if (this->payload_len < mm_expected)
                        {
                            client.print_and_log(
                                "[FILE] Partial mismatch re-read %zu/%zu sub=%d page=%d — padding with 0x00\n",
                                this->payload_len, mm_expected,
                                this->subpage_count, this->page_count);
                            memset(this->ffile_rxdata + this->payload_len, 0x00,
                                   mm_expected - this->payload_len);
                            this->payload_len = mm_expected;
                        }

                        this->meter_image_tf_command[this->BASE_HDR_LEN + 4] = this->subpage_count;
                        this->meter_image_tf_command[this->BASE_HDR_LEN + 5] = this->page_count >> 8;
                        this->meter_image_tf_command[this->BASE_HDR_LEN + 6] = this->page_count;
                        memcpy(&this->meter_image_tf_command[this->BASE_HDR_LEN + 7],
                               this->ffile_rxdata, this->payload_len);
                        this->meter_image_tf_command[this->BASE_HDR_LEN + 1] = (this->payload_len + 7);
                        this->meter_image_tf_command[this->BASE_HDR_LEN + 7 + this->payload_len] =
                            this->calculate_checksum(
                                &this->meter_image_tf_command[this->BASE_HDR_LEN],
                                this->meter_image_tf_command[this->BASE_HDR_LEN + 1]);
                        total_len = static_cast<uint16_t>(
                            this->BASE_HDR_LEN + 7 + this->payload_len + 1);
                        this->meter_image_tf_command[1] = static_cast<uint8_t>(total_len - 1);

                        client.print_and_log(
                            "[MISMATCH] Resending Page=%d Sub=%d checksum=0x%02X total=%u\n",
                            this->page_count, this->subpage_count,
                            this->meter_image_tf_command[this->BASE_HDR_LEN + 7 + this->payload_len],
                            total_len);
                        client.set_recv_timeout_for_client(12);
                        if (client.write_to_client(this->meter_image_tf_command, total_len) != SUCCESS)
                        {
                            client.print_and_log("[❌ ERROR] Resend failed on mismatch\n");
                            route_failed = true;
                            rx_done = true;
                        }
                        break;
                    }
                    else if (rx_status == 0x04 || rx_status == 0x05)
                    {
                        client.print_and_log("[❌ ERROR] Flash write error retrying \n");
                        ret = TIMEOUT_RECEIVED; // Treat flash write errors as timeouts to trigger retries
                        break;
                    }

                    if (rx_status == 0x00)
                        client.print_and_log("[✅ SECTOR DONE] Page=%d\n", this->page_count);
                    else
                        client.print_and_log("[✅ BLOCK BUFFERED] Page=%d Sub=%d\n",
                                             this->page_count, this->subpage_count);

                    mismatch_retry = 0;
                    packet_acked = true;
                    rx_done = true;
                    break;
                }

                case POLL_TIMEOUT:
                    if (poll_retry < 3)
                    {
                        client.print_and_log("[⏰ POLL_TIMEOUT] Page=%d Sub=%d | Retry %d/3\n",
                                             this->page_count, this->subpage_count, poll_retry++);
                        if (client.write_to_client(this->meter_image_tf_command, total_len) != SUCCESS)
                        {
                            route_failed = true;
                            rx_done = true;
                        }
                        break;
                    }
                    client.print_and_log("[⏰ POLL_TIMEOUT] Retry limit — next route\n");
                    if (!invalid_resp)
                    {
                        client.print_and_log("[INFO] Marking gateway as DISCONNECTED due to repeated POLL_TIMEOUT\n");
                        client.gatewayStatus = Status::DISCONNECTED;
                        return POLL_TIMEOUT;
                    }
                    route_failed = true;
                    rx_done = true;
                    break;

                case INVALID_RESPONSE:
                case COMMAND_IN_PROGRESS:
                    invalid_resp = 1;
                    client.need_to_validate_src_addr = true;
                    client.print_and_log("[ℹ️ INFO] Page=%d Sub=%d: waiting\n",
                                         this->page_count, this->subpage_count);
                    break;

                case PMESH_ERROR:
                    if (pmesh_retry < 3)
                    {
                        client.print_and_log("[❌ PMESH ERROR] Page=%d Sub=%d | Retry %d/3\n",
                                             this->page_count, this->subpage_count, pmesh_retry++);
                        if (client.write_to_client(this->meter_image_tf_command, total_len) != SUCCESS)
                        {
                            route_failed = true;
                            rx_done = true;
                        }
                        break;
                    }
                    client.print_and_log("[❌ PMESH ERROR] Retry limit — next route\n");
                    route_failed = true;
                    rx_done = true;
                    break;

                case TIMEOUT_RECEIVED:
                    if (timeout_retry < 3)
                    {
                        client.print_and_log("[⏰ TIMEOUT] Page=%d Sub=%d | Retry %d/3\n",
                                             this->page_count, this->subpage_count, timeout_retry++);
                        need_seek = true;
                        if (client.write_to_client(this->meter_image_tf_command, total_len) != SUCCESS)
                        {
                            route_failed = true;
                            rx_done = true;
                        }
                        break;
                    }
                    client.print_and_log("[⏰ TIMEOUT] Retry limit — next route\n");
                    route_failed = true;
                    rx_done = true;
                    break;

                default:
                    client.print_and_log("[WARN] Unknown response %d — next route\n", ret);
                    route_failed = true;
                    rx_done = true;
                    break;
                }
            } // while !rx_done

            if (!packet_acked && !route_failed)
            {
                client.print_and_log("[❌ ERROR] Packet not ACKed Page=%d Sub=%d\n",
                                     this->page_count, this->subpage_count);
                route_failed = true;
                break;
            }

            if (route_failed)
                break;

            /* ---------- ADVANCE PAGE / SUBPAGE ---------- */
            int max_subpages = get_max_sub_page_count(this->BASE_HDR_LEN);
            if (this->subpage_count < max_subpages - 1)
            {
                this->subpage_count++;
                client.print_and_log("[PAGE] Advanced Sub=%d Page=%d\n",
                                     this->subpage_count, this->page_count);
            }
            else
            {
                this->subpage_count = 0;
                this->page_count++;
                client.print_and_log("[PAGE] Advanced Page=%d Sub=0\n", this->page_count);
            }
        } // while page_count

        if (!route_failed)
        {
            transfer_success = true;
            client.print_and_log("[✅] FW image transfer done via route %zu — pages=%d\n",
                                 r + 1, this->page_count);
        }
        else
        {
            client.print_and_log("[INFO] Route %zu failed — trying next same-hop route\n", r + 1);
        }
    } // for routes

    if (!transfer_success)
    {
        client.print_and_log("[❌ ERROR] FW image transfer failed on all same-hop routes\n");
        return FAILURE;
    }

    return SUCCESS;
}

int Fuota::handle_endof_image_transfer(uint8_t *buf, int len, int request_id)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');
    bool end_of_image_transfer = false;

    //---------------------------------------
    // Try each route for sector read
    //---------------------------------------
    for (size_t r = 0; r < routes.size() && !end_of_image_transfer; r++)
    {
        client.print_and_log("[INFO] Trying route %zu of %zu\n", r + 1, routes.size());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Skipping malformed route at index %zu\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);
        std::string path = hop_parts[1];

        // Extract dest path: last (hop_count * 8) chars from path
        std::string dest_path;
        dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                                 hop_count, path.c_str());
            continue; // or return FAILURE depending on context
        }

        client.print_and_log("[INFO] End of Image Transfer → dest=%s hop=%d\n",
                             dest_path.c_str(), hop_count);

        // Build sector_read packet
        // packet_type = 0x09 (differs from silence 0x03)
        len = build_prettymesh_packet(
            buf, 0x2E, 0x09,
            this->pan_source_addr,
            hop_count,
            dest_path,
            meter_Endof_image_transfer, sizeof(meter_Endof_image_transfer));

        client.set_recv_timeout_for_client(12);

        client.meter_pkt_type = meter_Endof_image_transfer[2]; // Store end of image transfer type for response validation

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[❌ ERROR] Failed to send endof_image_transfer packet\n");
            continue; // try next route
        }

        uint8_t poll_retry = 1;
        uint8_t pmesh_retry = 1;
        uint8_t timeout_retry = 1;
        uint8_t invalid_resp = 0;

        while (true)
        {
            int ret = client.receive_data_and_validate_response();
            switch (ret)
            {
            //--------------------------------------------------
            case SUCCESS:
            {
                uint8_t status_byte = client.client_rx_buffer[client.buffer_rx_length - 2];

                client.print_and_log("[RX] Status byte = 0x%02X (index=%u)\n",
                                     status_byte, client.buffer_rx_length - 2);
                if (status_byte == 0x01)
                {
                    client.print_and_log("[❌ FAILURE] End of Image Transfer via route %zu\n", r + 1);
                    goto next_route;
                }
                client.print_and_log("[✅ SUCCESS] End of Image Transfer success via route %zu\n", r + 1);
                end_of_image_transfer = true;
                break;
            }

            //--------------------------------------------------
            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ POLL_TIMEOUT] End of Image Transfer | Retry %d/3\n", poll_retry);
                    poll_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[⏰ POLL_TIMEOUT] Retry limit reached — marking DISCONNECTED\n");
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                goto next_route;

            //--------------------------------------------------
            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = 1;
                client.need_to_validate_src_addr = true;
                client.print_and_log(
                    "[ℹ️ INFO] End of Image Transfer: waiting for valid response\n");
                continue;

            //--------------------------------------------------
            case PMESH_ERROR:
                if (pmesh_retry < 3)
                {
                    client.print_and_log(
                        "[❌ PMESH ERROR] End of Image Transfer | Retry %d/3\n", pmesh_retry);
                    pmesh_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[❌ PMESH ERROR] Retry limit reached\n");
                goto next_route;

            //--------------------------------------------------
            case TIMEOUT_RECEIVED:
                if (timeout_retry < 3)
                {
                    client.print_and_log(
                        "[⏰ TIMEOUT] End of Image Transfer | Retry %d/3\n", timeout_retry);
                    timeout_retry++;
                    if (!client.resend_packet(buf, len, request_id))
                        goto next_route;
                    continue;
                }
                client.print_and_log(
                    "[⏰ TIMEOUT] Retry limit reached — trying next route\n");
                goto next_route;

            //--------------------------------------------------
            default:
                client.print_and_log(
                    "[WARN] Unknown response %d during Erase Flash\n", ret);
                goto next_route;
            }
            break; // only reached on SUCCESS
        }

    next_route:
        if (end_of_image_transfer)
            break;

        client.print_and_log("[INFO] Route %zu failed, trying next\n", r + 1);
    }

    //---------------------------------------
    // Sector read FAILED across all routes
    // → unsilence all silenced nodes
    //---------------------------------------
    if (!end_of_image_transfer)
    {
        client.print_and_log(
            "[ERROR] End of Image Transfer failed on all routes — unsilencing nodes\n");

        unsilence_all_nodes(buf, len, request_id); // ← replaces entire for loop
        return FAILURE;
    }

    client.print_and_log("[INFO] End of Image Transfer phase completed successfully\n");
    return SUCCESS;
}

int Fuota::handle_FW_image_crc_calculate(uint8_t *buf, int len, int request_id)
{
    (void)request_id;
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');

    std::vector<std::string> hop_parts = client.split(routes[0], '.');
    if (hop_parts.size() != 2)
    {
        client.print_and_log("[WARN] Malformed route at index 0\n");
        return FAILURE;
    }

    int hop_count = std::stoi(hop_parts[0]);
    std::string path = hop_parts[1];

    std::string dest_path;
    dest_path = extract_dest_path(path, hop_count);
    if (dest_path.empty())
    {
        client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                             hop_count, path.c_str());
        return FAILURE; // or return FAILURE depending on context
    }

    client.print_and_log("[INFO] CRC Calculate → dest=%s hop=%d\n",
                         dest_path.c_str(), hop_count);

    // RX header is ALWAYS 15 bytes fixed (confirmed from logs)
    // RX log: 2E 16 0A 00 00 00 48 00 00 00 48 A3 53 54 35 | 2D 07 0B 01 00 22 3D 9F
    //         [0..14 = 15B hdr fixed]                       [15]=2D [16]=07 [17]=0B
    //         [18]=block [19]=status [20]=CRC_HI [21]=CRC_LO [22]=checksum
    const int RX_HDR_LEN = 15;
    const int RX_CMD_STATUS = RX_HDR_LEN + 4;                          // 19
    const int RX_CMD_CRC_HI = RX_HDR_LEN + 5;                          // 20
    const int RX_CMD_CRC_LO = RX_HDR_LEN + 6;                          // 21
    const uint32_t RX_MIN_LEN = static_cast<uint32_t>(RX_HDR_LEN + 8); // 23 ← matches actual RX len

    /* ---------- CALCULATE CRC ---------- */
    client.print_and_log("[CRC] Calculating firmware CRC...\n");
    ensure_crc_table();
    if (!this->fouta_read_fd || this->total_firmwaresize == 0)
    {
        client.print_and_log("[CRC][ERROR] Invalid file handle or zero firmware size\n");
        return FAILURE;
    }
    fseek(this->fouta_read_fd, 0, SEEK_SET);
    uint32_t remaining = this->total_firmwaresize;
    uint8_t buffer[this->sector_value];
    crc = 0x0000;

    client.print_and_log("[CRC] Start FW size=%u sector=%u\n", remaining, this->sector_value);

    while (remaining > 0)
    {
        uint32_t chunk = (remaining > this->sector_value) ? this->sector_value : remaining;

        size_t readBytes = fread(buffer, 1, chunk, this->fouta_read_fd);

        if (readBytes == 0)
        {
            client.print_and_log("FW file pointer = %p\n", this->fouta_read_fd);
            client.print_and_log("[CRC][ERROR] fread failed: %s\n", strerror(errno));
            return FAILURE;
        }

        crc = crc16_update(buffer, readBytes, crc);
        client.print_and_log("[CRC][DBG] chunk=%u crc=0x%04X\n", readBytes, crc);
        remaining -= readBytes;
    }

    this->CRC = crc;

    client.print_and_log("[CRC] Calculated CRC = 0x%04X\n", this->CRC);

    /* ---------- BUILD VERIFY COMMAND ---------- */
    // Verify_image = {0x2F, 0x06, 0x0A, 0x03, CRC_HI, CRC_LO, checksum}
    meter_Verify_image[4] = (this->CRC >> 8) & 0xFF;
    meter_Verify_image[5] = this->CRC & 0xFF;

    unsigned char checksum = Fuota::calculate_checksum(meter_Verify_image, 6);
    meter_Verify_image[6] = checksum;

    client.print_and_log("[CRC] TX CRC=0x%04X checksum=0x%02X\n", this->CRC, checksum);

    /* ---------- BUILD PRETTYMESH PACKET ---------- */
    len = build_prettymesh_packet(
        buf, 0x2E, 0x09,
        this->pan_source_addr,
        hop_count, dest_path,
        meter_Verify_image, sizeof(meter_Verify_image));

    client.meter_pkt_type = meter_Verify_image[2]; // Store verify command type for response validation

    /* ---------- TX ---------- */
    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t timeout_retry = 1;
    uint8_t invalid_resp = 0;
    bool rx_done = false;
    int result = FAILURE;

    client.set_recv_timeout_for_client(12);

    if (client.write_to_client(buf, len) != SUCCESS)
    {
        client.print_and_log("[❌ ERROR] Failed to send CRC verify packet\n");
        return FAILURE;
    }

    /* ---------- RX ---------- */
    while (!rx_done)
    {
        int ret = client.receive_data_and_validate_response();
        switch (ret)
        {
        case SUCCESS:
        {
            if (client.buffer_rx_length < RX_MIN_LEN)
            {
                client.print_and_log("[❌ ERROR] RX too short: %u < %u\n",
                                     client.buffer_rx_length, RX_MIN_LEN);
                return FAILURE;
            }

            uint8_t rx_status = client.client_rx_buffer[RX_CMD_STATUS];
            uint16_t rx_crc = (static_cast<uint16_t>(client.client_rx_buffer[RX_CMD_CRC_HI]) << 8) | client.client_rx_buffer[RX_CMD_CRC_LO];

            client.print_and_log("[RX] Status=0x%02X RX_CRC=0x%04X Calc_CRC=0x%04X\n",
                                 rx_status, rx_crc, this->CRC);

            // Validate echoed CRC matches calculated
            if (rx_crc != this->CRC)
            {
                client.print_and_log("[❌ CRC MISMATCH] Meter echoed 0x%04X != calc 0x%04X\n",
                                     rx_crc, this->CRC);
                return FAILURE;
            }

            // Validate meter status
            if (rx_status != 0x00)
            {
                client.print_and_log("[❌ ERROR] Meter CRC status=0x%02X (0x00=success)\n",
                                     rx_status);
                return FAILURE;
            }

            client.print_and_log("[✅ SUCCESS] CRC verified — 0x%04X matches\n", rx_crc);
            result = SUCCESS;
            rx_done = true;
            break;
        }

        case POLL_TIMEOUT:
            if (poll_retry < 3)
            {
                client.print_and_log("[⏰ POLL_TIMEOUT] CRC verify | Retry %d/3\n", poll_retry);
                poll_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ POLL_TIMEOUT] Retry limit\n");
            if (!invalid_resp)
            {
                client.gatewayStatus = Status::DISCONNECTED;
                return POLL_TIMEOUT;
            }
            return FAILURE;

        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            invalid_resp = 1;
            client.need_to_validate_src_addr = true;
            client.print_and_log("[ℹ️ INFO] CRC verify: waiting for valid response\n");
            break;

        case PMESH_ERROR:
            if (pmesh_retry < 3)
            {
                client.print_and_log("[❌ PMESH ERROR] CRC verify | Retry %d/3\n", pmesh_retry);
                pmesh_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[❌ PMESH ERROR] Retry limit\n");
            return FAILURE;

        case TIMEOUT_RECEIVED:
            if (timeout_retry < 3)
            {
                client.print_and_log("[⏰ TIMEOUT] CRC verify | Retry %d/3\n", timeout_retry);
                timeout_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ TIMEOUT] Retry limit\n");
            return FAILURE;

        default:
            client.print_and_log("[WARN] Unknown response %d during CRC verify\n", ret);
            return FAILURE;
        }
    }

    return result;
}

int Fuota::handle_activate_new_FW_image(uint8_t *buf, int &len, int request_id)
{
    (void)request_id;
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');

    std::vector<std::string> hop_parts = client.split(routes[0], '.');
    if (hop_parts.size() != 2)
    {
        client.print_and_log("[WARN] Malformed route at index 0\n");
        return FAILURE;
    }

    int hop_count = std::stoi(hop_parts[0]);
    std::string path = hop_parts[1];

    std::string dest_path;
    dest_path = extract_dest_path(path, hop_count);
    if (dest_path.empty())
    {
        client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                             hop_count, path.c_str());
        return FAILURE; // or return FAILURE depending on context
    }

    client.print_and_log("[INFO] Activate FW Image → dest=%s hop=%d\n",
                         dest_path.c_str(), hop_count);

    // RX header always 15 bytes fixed
    // RX log: 2E 14 0A ... A3 53 54 35 | 2D 05 0F 01 00 42
    //         [0..14=15B hdr]            [15]=2D [16]=05 [17]=0F
    //         [18]=block [19]=status(0x00=success) [20]=checksum
    const int RX_CMD_STATUS = 19;   // 15 + 4
    const uint32_t RX_MIN_LEN = 21; // 15 + 6, matches actual RX total

    /* ---------- BUILD COMMAND ---------- */

    len = build_prettymesh_packet(
        buf, 0x2E, 0x09,
        this->pan_source_addr,
        hop_count, dest_path,
        meter_activate_read, sizeof(meter_activate_read));

    client.meter_pkt_type = meter_activate_read[2]; // Store activate command type for response validation

    /* ---------- TX ---------- */
    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t timeout_retry = 1;
    uint8_t invalid_resp = 0;
    bool rx_done = false;
    int result = FAILURE;

    client.set_recv_timeout_for_client(12);

    if (client.write_to_client(buf, len) != SUCCESS)
    {
        client.print_and_log("[❌ ERROR] Failed to send activate FW packet\n");
        return FAILURE;
    }

    /* ---------- RX ---------- */
    while (!rx_done)
    {
        int ret = client.receive_data_and_validate_response();
        switch (ret)
        {
        case SUCCESS:
            if (client.buffer_rx_length < RX_MIN_LEN)
            {
                client.print_and_log("[❌ ERROR] RX too short: %u < %u\n",
                                     client.buffer_rx_length, RX_MIN_LEN);
                return FAILURE;
            }
            {
                uint8_t rx_status = client.client_rx_buffer[RX_CMD_STATUS];
                client.print_and_log("[RX] Activate FW status=0x%02X\n", rx_status);

                if (rx_status != 0x00)
                {
                    client.print_and_log("[❌ ERROR] Meter activation failed status=0x%02X\n",
                                         rx_status);
                    return FAILURE;
                }
            }
            client.print_and_log("[✅ SUCCESS] New firmware image activated\n");
            result = SUCCESS;
            rx_done = true;
            break;

        case POLL_TIMEOUT:
            if (poll_retry < 3)
            {
                client.print_and_log("[⏰ POLL_TIMEOUT] Activate FW | Retry %d/3\n", poll_retry);
                poll_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ POLL_TIMEOUT] Retry limit\n");
            if (!invalid_resp)
            {
                client.gatewayStatus = Status::DISCONNECTED;
                return POLL_TIMEOUT;
            }
            return FAILURE;

        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            invalid_resp = 1;
            client.need_to_validate_src_addr = true;
            client.print_and_log("[ℹ️ INFO] Activate FW: waiting for valid response\n");
            break;

        case PMESH_ERROR:
            if (pmesh_retry < 3)
            {
                client.print_and_log("[❌ PMESH ERROR] Activate FW | Retry %d/3\n", pmesh_retry);
                pmesh_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[❌ PMESH ERROR] Retry limit\n");
            return FAILURE;

        case TIMEOUT_RECEIVED:
            if (timeout_retry < 3)
            {
                client.print_and_log("[⏰ TIMEOUT] Activate FW | Retry %d/3\n", timeout_retry);
                timeout_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ TIMEOUT] Retry limit\n");
            return FAILURE;

        default:
            client.print_and_log("[WARN] Unknown response %d during activate FW\n", ret);
            return FAILURE;
        }
    }

    return result;
}

int Fuota::handle_send_activate_cmd(uint8_t *buf, int len, int request_id)
{
    (void)request_id;
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');

    std::vector<std::string> hop_parts = client.split(routes[0], '.');
    if (hop_parts.size() != 2)
    {
        client.print_and_log("[WARN] Malformed route at index 0\n");
        return FAILURE;
    }

    int hop_count = std::stoi(hop_parts[0]);
    std::string path = hop_parts[1];

    std::string dest_path;
    dest_path = extract_dest_path(path, hop_count);
    if (dest_path.empty())
    {
        client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                             hop_count, path.c_str());
        return FAILURE;
    }

    client.print_and_log("[INFO] Activate FW Image → dest=%s hop=%d\n",
                         dest_path.c_str(), hop_count);

    // RX header always 15 bytes fixed
    // RX log: 2E 14 0A ... A3 53 54 35 | 2D 05 0F 01 00 42
    //         [0..14=15B hdr]            [15]=2D [16]=05 [17]=0F
    //         [18]=block [19]=status(0x00=success) [20]=checksum
    const int RX_CMD_STATUS_1 = 19; // 15 + 4
    const int RX_CMD_STATUS_2 = 20;
    const uint32_t RX_MIN_LEN = 21; // 15 + 6, matches actual RX total

    /* ---------- BUILD COMMAND ---------- */

    len = build_prettymesh_packet(
        buf, 0x2E, 0x09,
        this->pan_source_addr,
        hop_count, dest_path,
        meter_activate_status_read, sizeof(meter_activate_status_read));

    client.meter_pkt_type = meter_activate_status_read[2]; // Store activate command type for response validation

    /* ---------- TX ---------- */
    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t timeout_retry = 1;
    uint8_t invalid_resp = 0;
    bool rx_done = false;
    int result = FAILURE;

    // NEW: counter for non‑zero status responses
    const uint8_t MAX_STATUS_RETRY = 3; // total attempts allowed
    uint8_t status_retry = 0;

    client.set_recv_timeout_for_client(12);

    if (client.write_to_client(buf, len) != SUCCESS)
    {
        client.print_and_log("[❌ ERROR] Failed to send activate FW status read packet\n");
        return FAILURE;
    }

    /* ---------- RX ---------- */
    while (!rx_done)
    {
        int ret = client.receive_data_and_validate_response();
        switch (ret)
        {
        case SUCCESS:
            if (client.buffer_rx_length < RX_MIN_LEN)
            {
                client.print_and_log("[❌ ERROR] RX too short: %u < %u\n",
                                     client.buffer_rx_length, RX_MIN_LEN);
                return FAILURE;
            }
            {
                uint16_t rx_status = (client.client_rx_buffer[RX_CMD_STATUS_1] << 8) |
                                     client.client_rx_buffer[RX_CMD_STATUS_2];
                client.print_and_log("[RX] Activate FW status=0x%04X\n", rx_status);

                // -------------------------------------------
                // MODIFICATION: retry on non‑zero status
                // -------------------------------------------
                if (rx_status != 0x00)
                {
                    status_retry++;
                    if (status_retry < MAX_STATUS_RETRY)
                    {
                        client.print_and_log("[⚠️ WARN] Activate FW status read returned 0x%04X, retry %d/%d\n",
                                             rx_status, status_retry, MAX_STATUS_RETRY);
                        // Resend the command
                        if (client.write_to_client(buf, len) != SUCCESS)
                        {
                            client.print_and_log("[❌ ERROR] Failed to resend activate FW status read packet\n");
                            return FAILURE;
                        }
                        // Break out of switch to continue while loop and wait for new response
                        break;
                    }
                    else
                    {
                        client.print_and_log("[❌ ERROR] Activate FW status read failed after %d attempts, status=0x%04X\n",
                                             MAX_STATUS_RETRY, rx_status);
                        return FAILURE;
                    }
                }
                // -------------------------------------------
                // End of modification
                // -------------------------------------------

                // Status is 0x00 – success
                client.print_and_log("[✅ SUCCESS] activate_status_read \n");
                result = SUCCESS;
                rx_done = true;
                break;
            }

        case POLL_TIMEOUT:
            if (poll_retry < 3)
            {
                client.print_and_log("[⏰ POLL_TIMEOUT] Activate FW status read | Retry %d/3\n", poll_retry);
                poll_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ POLL_TIMEOUT] Activate FW status read | Retry limit\n");
            if (!invalid_resp)
            {
                client.gatewayStatus = Status::DISCONNECTED;
                return POLL_TIMEOUT;
            }
            return FAILURE;

        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            invalid_resp = 1;
            client.need_to_validate_src_addr = true;
            client.print_and_log("[ℹ️ INFO] Activate FW status read: waiting for valid response\n");
            break;

        case PMESH_ERROR:
            if (pmesh_retry < 3)
            {
                client.print_and_log("[❌ PMESH ERROR] Activate FW status read | Retry %d/3\n", pmesh_retry);
                pmesh_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[❌ PMESH ERROR] Activate FW status read | Retry limit\n");
            return FAILURE;

        case TIMEOUT_RECEIVED:
            if (timeout_retry < 3)
            {
                client.print_and_log("[⏰ TIMEOUT] Activate FW status read | Retry %d/3\n", timeout_retry);
                timeout_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ TIMEOUT] Activate FW status read | Retry limit\n");
            return FAILURE;

        default:
            client.print_and_log("[WARN] Unknown response %d during activate FW status read\n", ret);
            return FAILURE;
        }
    }

    return result;
}

int Fuota::handle_read_and_compare_FW_version(uint8_t *buf, int &len, int request_id)
{
    (void)request_id;
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');
    std::vector<std::string> hop_parts = client.split(routes[0], '.');

    if (hop_parts.size() != 2)
    {
        client.print_and_log("[WARN] Malformed route at index 0\n");
        return FAILURE;
    }

    int hop_count = std::stoi(hop_parts[0]);
    std::string path = hop_parts[1];
    std::string dest_path;

    dest_path = extract_dest_path(path, hop_count);
    if (dest_path.empty())
    {
        client.print_and_log("[WARN] extract_dest_path failed for hop=%d path=%s\n",
                             hop_count, path.c_str());
        return FAILURE; // or return FAILURE depending on context
    }

    client.print_and_log("[INFO] Internal FW version check → dest=%s hop=%d\n",
                         dest_path.c_str(), hop_count);

    // RX frame layout (15-byte fixed header):
    // RX: 2E 25 08 ... [0..14 = 15B hdr] [15..27 = cmd fields]
    //     [28]=0x0A(data_type) [29]=N(data_len) [30..30+N-1]=fw_string [30+N]=checksum
    // Total RX len = 30 + N + 1 — varies per meter
    const int RX_HDR_LEN = 15;
    const int RX_FRAME_ID_IDX = RX_HDR_LEN + 6;    // 21 → must be 0x0F
    const int RX_DATA_LEN_IDX = RX_HDR_LEN + 14;   // 29 → N (variable)
    const int RX_DATA_START = RX_HDR_LEN + 15;     // 30 → fw string starts here
    const uint32_t RX_MIN_LEN = RX_DATA_START + 1; // at minimum: 1 byte data + checksum

    /* ---------- BUILD COMMAND ---------- */
    len = build_prettymesh_packet(
        buf, 0x2E, 0x07,
        this->pan_source_addr,
        hop_count, dest_path,
        Internal_FW_read, sizeof(Internal_FW_read));

    /* ---------- TX ---------- */
    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t timeout_retry = 1;
    uint8_t invalid_resp = 0;
    bool rx_done = false;
    int result = FAILURE;

    client.set_recv_timeout_for_client(12);

    if (client.write_to_client(buf, len) != SUCCESS)
    {
        client.print_and_log("[❌ ERROR] Failed to send internal FW version read packet\n");
        return FAILURE;
    }

    /* ---------- RX ---------- */
    while (!rx_done)
    {
        int ret = client.receive_data_and_validate_response();
        switch (ret)
        {
        case SUCCESS:
        {
            /* --- minimum length guard --- */
            if (client.buffer_rx_length < RX_MIN_LEN)
            {
                client.print_and_log("[❌ ERROR] RX too short: %u < %u\n",
                                     client.buffer_rx_length, RX_MIN_LEN);
                return FAILURE;
            }

            /* --- frame-ID guard --- */
            if (client.client_rx_buffer[RX_FRAME_ID_IDX] != 0x0F)
            {
                client.print_and_log("[❌ ERROR] Unexpected frame ID 0x%02X (expected 0x0F)\n",
                                     client.client_rx_buffer[RX_FRAME_ID_IDX]);
                return FAILURE;
            }
            /* --- extract variable-length FW version string --- */
            uint8_t fw_str_len = client.client_rx_buffer[RX_DATA_LEN_IDX];

            /* --- guard: data + checksum must fit in received buffer --- */
            uint32_t expected_len = static_cast<uint32_t>(RX_DATA_START) + fw_str_len;
            if (client.buffer_rx_length < expected_len)
            {
                client.print_and_log("[❌ ERROR] RX buffer too short for fw_str_len=%u "
                                     "(got=%u expected>=%u)\n",
                                     fw_str_len,
                                     client.buffer_rx_length,
                                     expected_len);
                return FAILURE;
            }

            std::string fw_version(
                reinterpret_cast<char *>(&client.client_rx_buffer[RX_DATA_START]),
                fw_str_len);

            client.print_and_log("[✅ SUCCESS] Internal FW version = %s (len=%u)\n",
                                 fw_version.c_str(), fw_str_len);

            /* --- persist to DB --- */
            client.update_fw_version_to_db(fw_version, this->meter_target_mac, client.gateway_id);

            result = SUCCESS;
            rx_done = true;
            break;
        }

        case POLL_TIMEOUT:
            if (poll_retry < 3)
            {
                client.print_and_log("[⏰ POLL_TIMEOUT] FW version check | Retry %d/3\n", poll_retry);
                poll_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ POLL_TIMEOUT] FW version check | Retry limit\n");
            if (!invalid_resp)
            {
                client.gatewayStatus = Status::DISCONNECTED;
                return POLL_TIMEOUT;
            }
            return FAILURE;

        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            invalid_resp = 1;
            client.need_to_validate_src_addr = true;
            client.print_and_log("[ℹ️ INFO] FW version check: waiting for valid response\n");
            break;

        case PMESH_ERROR:
            if (pmesh_retry < 3)
            {
                client.print_and_log("[❌ PMESH ERROR] FW version check | Retry %d/3\n", pmesh_retry);
                pmesh_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[❌ PMESH ERROR] FW version check | Retry limit\n");
            return FAILURE;

        case TIMEOUT_RECEIVED:
            if (timeout_retry < 3)
            {
                client.print_and_log("[⏰ TIMEOUT] FW version check | Retry %d/3\n", timeout_retry);
                timeout_retry++;
                if (client.write_to_client(buf, len) != SUCCESS)
                    return FAILURE;
                break;
            }
            client.print_and_log("[⏰ TIMEOUT] FW version check | Retry limit\n");
            return FAILURE;

        default:
            client.print_and_log("[WARN] Unknown response %d during FW version check\n", ret);
            return FAILURE;
        }
    }

    return result;
}

int Fuota::unsilence_all_nodes(uint8_t *buf, int &len, int request_id)
{
    (void)request_id;
    const int SHORT_MAC_LEN = 8;

    if (client.Activation_flag)
    {
        client.print_and_log("Activation is pending ....unsilencing is skipped\n");
        return FAILURE;
    }

    // If in-memory list is empty (e.g. after a restart), reload from DB
    if (silenced_nodes.empty())
    {
        client.print_and_log("[UNSILENCE] silenced_nodes empty — loading from DB\n");

        silenced_nodes = client.get_silenced_nodes_from_db(client.gateway_id);

        if (silenced_nodes.empty())
        {
            client.print_and_log("[UNSILENCE] No silenced nodes found in DB — nothing to do\n");
            return SUCCESS;
        }

        client.print_and_log("[UNSILENCE] Loaded %zu node(s) from DB\n", silenced_nodes.size());
    }

    // ================================================================
    // DEDUPLICATION: Keep only the highest hop_count per MAC address
    // ================================================================
    std::map<std::string, int> unique_map;
    for (const auto &entry : silenced_nodes)
    {
        const std::string &mac = entry.first;
        int hop = entry.second;
        auto it = unique_map.find(mac);
        if (it == unique_map.end() || hop > it->second)
        {
            unique_map[mac] = hop;
        }
    }

    if (unique_map.size() != silenced_nodes.size())
    {
        client.print_and_log("[UNSILENCE] Removed %zu duplicate(s)\n",
                             silenced_nodes.size() - unique_map.size());
        // Convert map back to vector
        silenced_nodes.clear();
        silenced_nodes.reserve(unique_map.size());
        for (const auto &pair : unique_map)
        {
            silenced_nodes.emplace_back(pair.first, pair.second);
        }
    }
    // ================================================================

    std::string gw_id_str(client.gateway_id);
    std::string gw_short_mac = gw_id_str.substr(gw_id_str.length() - static_cast<size_t>(SHORT_MAC_LEN));

    client.print_and_log("[UNSILENCE] Starting unsilence for %zu node(s)\n",
                         silenced_nodes.size());

    std::vector<std::pair<std::string, int>> nodes;
    nodes.reserve(silenced_nodes.size());
    for (const auto &entry : silenced_nodes)
        nodes.emplace_back(entry.first, entry.second);

    std::sort(nodes.begin(), nodes.end(),
              [&gw_short_mac](const auto &a, const auto &b)
              {
                  bool a_is_gw = (a.first == gw_short_mac);
                  bool b_is_gw = (b.first == gw_short_mac);
                  if (a_is_gw != b_is_gw)
                      return !a_is_gw;
                  return a.second > b.second;
              });

    for (const auto &node : nodes)
    {
        const std::string &mac = node.first;
        const int hop_count = node.second;
        bool is_gateway = (mac == gw_short_mac);

        client.print_and_log("[UNSILENCE] MAC=%s hop_count=%d is_gateway=%d\n",
                             mac.c_str(), hop_count, is_gateway);

        len = build_prettymesh_packet(
            buf, 0x2E, 0x03,
            this->pan_source_addr,
            hop_count,
            mac,
            fuota_disable_cmd, sizeof(fuota_disable_cmd));

        client.set_recv_timeout_for_client(12);

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[WARN] Send failed for unsilence of %s — skipping\n",
                                 mac.c_str());
            continue;
        }

        uint8_t poll_retry = 1;
        uint8_t timeout_retry = 1;
        uint8_t pmesh_retry = 1;
        bool unsilenced = false;
        bool done = false;
        bool invalid_resp = false;

        while (!done)
        {
            int ret = client.receive_data_and_validate_response();
            switch (ret)
            {
            case SUCCESS:
            {
                client.print_and_log("[✅ SUCCESS] Node %s unsilenced\n", mac.c_str());
                unsilenced = true;

                std::string dest_short = mac.substr(mac.length() - static_cast<size_t>(SHORT_MAC_LEN));
                uint8_t meter_mac_bytes[8] = {0};
                bool good_mac = parse_hex_mac(dest_short, meter_mac_bytes, sizeof(meter_mac_bytes));
                if (!good_mac)
                    client.print_and_log("[WARN] Invalid dest_short %s, using 0-reserved MAC\n",
                                         dest_short.c_str());

                if (good_mac && dest_short.length() == 8)
                {
                    meter_mac_bytes[0] = 0x3C;
                    meter_mac_bytes[1] = 0xC1;
                    meter_mac_bytes[2] = 0xF6;
                    meter_mac_bytes[3] = 0x01;
                }

                char query_buf[512] = {0};
                client.insert_fuota_Unsilenced_meter_details_in_db(
                    query_buf,
                    meter_mac_bytes,
                    (unsigned char *)client.gateway_id,
                    0,
                    hop_count);

                if (is_gateway)
                {
                    client.print_and_log("[UNSILENCE] Gateway unsilenced — waiting 30s...\n");
                    this->wait_after_flash(30, this->thread_run);
                    client.print_and_log("[UNSILENCE] Wait done — resuming\n");
                }

                done = true;
                break;
            }

            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    client.print_and_log("[⏰ POLL_TIMEOUT] Unsilence %s | Retry %d/3\n",
                                         mac.c_str(), poll_retry);
                    poll_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[⏰ POLL_TIMEOUT] Unsilence %s retry limit\n", mac.c_str());
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                done = true;
                break;

            case TIMEOUT_RECEIVED:
                if (timeout_retry < 3)
                {
                    client.print_and_log("[⏰ TIMEOUT] Unsilence %s | Retry %d/3\n",
                                         mac.c_str(), timeout_retry);
                    timeout_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[⏰ TIMEOUT] Unsilence %s retry limit\n", mac.c_str());
                done = true;
                break;

            case PMESH_ERROR:
                if (pmesh_retry < 3)
                {
                    client.print_and_log("[❌ PMESH_ERROR] Unsilence %s | Retry %d/3\n",
                                         mac.c_str(), pmesh_retry);
                    pmesh_retry++;
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[❌ PMESH_ERROR] Unsilence %s retry limit\n", mac.c_str());
                done = true;
                break;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = true;
                client.need_to_validate_src_addr = true;
                client.print_and_log("[ℹ️ INFO] Unsilence %s: waiting for valid response\n",
                                     mac.c_str());
                break;

            default:
                client.print_and_log("[WARN] Unknown response %d during unsilence of %s\n",
                                     ret, mac.c_str());
                done = true;
                break;
            }
        }

        if (!unsilenced)
        {
            client.print_and_log("❌[UNSILENCE FAILED FOR %s]\n", mac.c_str());
            continue;
        }
    }

    silenced_nodes.clear();
    client.print_and_log("✅[UNSILENCE] Done — silenced_nodes cleared\n");
    return SUCCESS;
}

int Fuota::calculate_page_subpage_count()
{
    client.print_and_log("(%s) -> Function : %s\n", client.gateway_id, __FUNCTION__);

    session.reset(); // Clear previous session data

    session.header_len = this->calculate_dynamic_header_len(this->Meter_hop_count); // 22012026
    session.file = this->latest_firmware_path;

    client.print_and_log("(%s) -> Firmware file found: %s\n", client.gateway_id, session.file.c_str());

    if (session.file.empty())
    {
        client.print_and_log("(%s) -> [ERROR] No firmware file available at runtime\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 1 /*success*/, this->current_active_request_id.load());
        return FAILURE;
    }
    else
    {
        // Close old file handle
        if (this->fouta_read_fd != nullptr)
        {
            fclose(this->fouta_read_fd);
            this->fouta_read_fd = nullptr;
        }

        // Open .bin
        client.print_and_log("(%s) -> Attempting to open firmware file: %s\n", client.gateway_id, session.file.c_str());
        session.file_ptr = fopen(session.file.c_str(), "rb");
        if (!session.file_ptr)
        {
            client.print_and_log("(%s) -> [ERROR] Unable to open firmware file: %s, error: %s\n", client.gateway_id, session.file.c_str(), strerror(errno));
            this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 1 /*success*/, this->current_active_request_id.load());
            return FAILURE;
        }

        this->set_latest_firmware_path(session.file);
        this->fouta_read_fd = session.file_ptr;

        // Get firmware size
        session.firmware_size = this->get_fw_size(session.file);
        this->total_firmwaresize = session.firmware_size;

        session.flash_page_count = this->get_max_page_count(session.firmware_size);
        session.flash_subpage_count = this->get_max_sub_page_count(session.header_len);

        client.print_and_log("(%s) -> Header Len:%d, FW Size:%ld, Pages:%d, SubPages:%d\n", client.gateway_id, session.header_len, session.firmware_size, session.flash_page_count, session.flash_subpage_count);
    }
    return SUCCESS;
}

uint16_t Fuota::calculate_crc(uint16_t crc, uint8_t byte)
{
    return (crc >> 8) ^ crc_tab16[(crc ^ byte) & 0xFF];
}

bool Fuota::query_last_sector_page(uint8_t *buf, int &len, int hop_count, const std::string &dest_path, int &out_page, int &out_subpage)
{
    client.print_and_log("[LAST_PAGE] Querying last sector/page from meter\n");

    const int LAST_RX_PAGE_HI = 15 + 5;
    const int LAST_RX_PAGE_LO = 15 + 6;
    const int LAST_RX_SUBPAGE = 15 + 7;
    const uint32_t LAST_RX_MIN_LEN = 15 + 9;

    client.meter_pkt_type = meter_lastsector_page_read[2];

    len = build_prettymesh_packet(
        buf, 0x2E, 0x09,
        this->pan_source_addr,
        hop_count, dest_path,
        meter_lastsector_page_read, sizeof(meter_lastsector_page_read));

    client.set_recv_timeout_for_client(12);

    if (client.write_to_client(buf, len) != SUCCESS)
    {
        client.print_and_log("[LAST_PAGE][❌] Send failed\n");
        return false;
    }

    uint8_t poll_retry = 1;
    uint8_t timeout_retry = 1;
    uint8_t pmesh_retry = 1;
    const uint8_t MAX_RETRY = 3;
    bool invalid_resp = false; // ← track invalid responses

    while (true)
    {
        int ret = client.receive_data_and_validate_response();
        switch (ret)
        {
        case SUCCESS:
            if (client.buffer_rx_length < LAST_RX_MIN_LEN)
            {
                client.print_and_log("[LAST_PAGE][❌] RX too short: %u < %u\n",
                                     client.buffer_rx_length, LAST_RX_MIN_LEN);
                return false;
            }
            out_page = (static_cast<int>(client.client_rx_buffer[LAST_RX_PAGE_HI]) << 8) | static_cast<int>(client.client_rx_buffer[LAST_RX_PAGE_LO]);
            out_subpage = static_cast<int>(client.client_rx_buffer[LAST_RX_SUBPAGE]);
            client.print_and_log("[LAST_PAGE][✅] Meter at Page=%d Sub=%d\n",
                                 out_page, out_subpage);
            return true;

        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            invalid_resp = true;
            client.need_to_validate_src_addr = true;
            client.print_and_log("[LAST_PAGE][ℹ️] Waiting for valid response\n");
            continue;

        case POLL_TIMEOUT:
            if (poll_retry < MAX_RETRY)
            {
                client.print_and_log("[LAST_PAGE][⏰ POLL_TIMEOUT] Retry %d/%d\n", poll_retry, MAX_RETRY);
                poll_retry++;
                client.set_recv_timeout_for_client(12);
                if (client.write_to_client(buf, len) != SUCCESS)
                    return false;
                continue;
            }
            client.print_and_log("[LAST_PAGE][❌] POLL_TIMEOUT retry limit reached\n");
            if (!invalid_resp)
            {
                client.gatewayStatus = Status::DISCONNECTED;
                return POLL_TIMEOUT;
            }
            return false;

        case TIMEOUT_RECEIVED:
            if (timeout_retry < MAX_RETRY)
            {
                client.print_and_log("[LAST_PAGE][⏰ TIMEOUT] Retry %d/%d\n", timeout_retry, MAX_RETRY);
                timeout_retry++;
                client.set_recv_timeout_for_client(12);
                if (client.write_to_client(buf, len) != SUCCESS)
                    return false;
                continue;
            }
            client.print_and_log("[LAST_PAGE][❌] TIMEOUT retry limit reached\n");
            return false;

        case PMESH_ERROR:
            if (pmesh_retry < MAX_RETRY)
            {
                client.print_and_log("[LAST_PAGE][❌ PMESH_ERROR] Retry %d/%d\n", pmesh_retry, MAX_RETRY);
                pmesh_retry++;
                client.set_recv_timeout_for_client(12);
                if (client.write_to_client(buf, len) != SUCCESS)
                    return false;
                continue;
            }
            client.print_and_log("[LAST_PAGE][❌] PMESH_ERROR retry limit reached\n");
            return false;

        default:
            client.print_and_log("[LAST_PAGE][WARN] Unknown response %d\n", ret);
            return false;
        }
    }
}

std::string Fuota::extract_dest_path(const std::string &path, int hop_count)
{
    const int FULL_MAC_LEN = 16; // full MAC in route_string e.g. "3CC1F60101348302"
    const int SHORT_MAC_LEN = 8; // short MAC for TX         e.g. "01348302"

    if (hop_count == 0)
    {
        // Direct / gateway — just the last short MAC
        if (path.length() < (size_t)SHORT_MAC_LEN)
            return "";
        return path.substr(path.length() - SHORT_MAC_LEN);
    }

    // Need hop_count full MACs from the END of path
    size_t full_chars_needed = (size_t)hop_count * FULL_MAC_LEN;
    if (path.length() < full_chars_needed)
        return "";

    std::string full_section = path.substr(path.length() - full_chars_needed);
    std::string dest_path;

    for (int h = 0; h < hop_count; h++)
    {
        std::string full_mac = full_section.substr(h * FULL_MAC_LEN, FULL_MAC_LEN);
        dest_path += full_mac.substr(FULL_MAC_LEN - SHORT_MAC_LEN); // last 8 chars
    }
    return dest_path;
}

int Fuota::handle_hop_parent_read(uint8_t *buf, int &len)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->meter_target_mac.empty())
    {
        client.print_and_log("[ERROR] Target MAC missing\n");
        return FAILURE;
    }

    uint8_t hop_parent_cmd[] = {0x00, 0x1F};
    const uint32_t RX_MIN_LEN = 21;

    std::vector<std::string> routes = client.split(this->route_string, ';');
    bool command_success = false;

    for (size_t r = 0; r < routes.size() && !command_success; r++)
    {
        client.print_and_log("[INFO] Hop/Parent Read: trying route %zu of %zu\n", r + 1, routes.size());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] Invalid route format at index %zu\n", r);
            continue;
        }

        int hop_count = std::stoi(hop_parts[0]);
        if (hop_count == 0)
        {
            client.print_and_log("TARGET NODE IS ROOT\n");
            return SUCCESS;
        }

        std::string path = hop_parts[1];
        std::string dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] Failed to extract destination path\n");
            continue;
        }

        client.print_and_log("[INFO] Sending Hop/Parent Read | hop=%d | dest=%s\n", hop_count, dest_path.c_str());

        len = build_prettymesh_packet(
            buf, 0x2E, 0x03,
            this->pan_source_addr,
            hop_count, dest_path,
            hop_parent_cmd, sizeof(hop_parent_cmd));

        client.meter_pkt_type = 0x03;
        client.set_recv_timeout_for_client(12);

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[ERROR] Failed to send Hop/Parent command\n");
            continue;
        }

        uint8_t poll_retry = 1;
        uint8_t timeout_retry = 1;
        uint8_t pmesh_retry = 1;
        bool done = false;
        bool invalid_resp = false; // ← track invalid responses

        while (!done)
        {
            int ret = client.receive_data_and_validate_response();
            switch (ret)
            {
            case SUCCESS:
            {
                if (client.buffer_rx_length < RX_MIN_LEN)
                {
                    client.print_and_log("[ERROR] Invalid RX length = %d\n", client.buffer_rx_length);
                    ret = INVALID_RESPONSE;
                    break;
                }

                uint8_t cmd = client.client_rx_buffer[client.buffer_rx_length - 7];
                uint8_t status = client.client_rx_buffer[client.buffer_rx_length - 6];
                uint8_t rx_hop_count = client.client_rx_buffer[client.buffer_rx_length - 5];

                if (cmd != 0x1F)
                {
                    client.print_and_log("[ERROR] Invalid CMD received = %02X\n", cmd);
                    break;
                }
                if (status != 0x00)
                {
                    client.print_and_log("[ERROR] Hop/Parent Read Failed | status=%02X\n", status);
                    return FAILURE;
                }

                char parent[16] = {0};
                snprintf(parent, sizeof(parent), "%02X%02X%02X%02X",
                         client.client_rx_buffer[client.buffer_rx_length - 4],
                         client.client_rx_buffer[client.buffer_rx_length - 3],
                         client.client_rx_buffer[client.buffer_rx_length - 2],
                         client.client_rx_buffer[client.buffer_rx_length - 1]);

                if (hop_count == rx_hop_count)
                {
                    client.print_and_log("[✅HOP COUNT MATCHED]\n");
                    command_success = true;
                    done = true;
                    break;
                }

                client.print_and_log("[❌HOP COUNT MISMATCH]\n");
                if (send_parent_set_command(buf, len) == SUCCESS)
                {
                    client.print_and_log("[✅PARENT SET SUCCESSFUL]\n");
                    command_success = true;
                    done = true;
                }
                else
                {
                    client.print_and_log("[❌PARENT SET FAILED]\n");
                    return FAILURE;
                }
                break;
            }

            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    client.print_and_log("[POLL_TIMEOUT] Retry %d/3\n", poll_retry);
                    poll_retry++;
                    client.write_to_client(buf, len);
                    break;
                }
                client.print_and_log("[POLL_TIMEOUT] Retry limit reached\n");
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                done = true;
                break;

            case TIMEOUT_RECEIVED:
                if (timeout_retry < 3)
                {
                    client.print_and_log("[TIMEOUT] Retry %d/3\n", timeout_retry);
                    timeout_retry++;
                    client.write_to_client(buf, len);
                    break;
                }
                client.print_and_log("[TIMEOUT] Retry limit reached\n");
                done = true;
                break;

            case PMESH_ERROR:
                if (pmesh_retry < 3)
                {
                    client.print_and_log("[PMESH_ERROR] Retry %d/3\n", pmesh_retry);
                    pmesh_retry++;
                    client.write_to_client(buf, len);
                    break;
                }
                client.print_and_log("[PMESH_ERROR] Retry limit reached\n");
                done = true;
                break;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = true;
                client.need_to_validate_src_addr = true;
                client.print_and_log("[INFO] Waiting for valid response\n");
                break;

            default:
                client.print_and_log("[WARN] Unknown response received = %d\n", ret);
                done = true;
                break;
            }
        }
    }

    if (!command_success)
    {
        client.print_and_log("[ERROR] Hop/Parent Read failed on all routes\n");
        return FAILURE;
    }

    client.print_and_log("[INFO] Hop/Parent Read completed successfully\n");
    return SUCCESS;
}

int Fuota::send_parent_set_command(uint8_t *buf, int &len)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);

    if (this->route_string.empty() || this->pan_source_addr.empty())
    {
        client.print_and_log("[ERROR] %s -> Empty route string or PAN source\n", __FUNCTION__);
        return FAILURE;
    }

    std::vector<std::string> routes = client.split(this->route_string, ';');
    if (routes.empty())
    {
        client.print_and_log("[ERROR] %s -> No routes found\n", __FUNCTION__);
        return FAILURE;
    }

    bool success = false;

    for (size_t r = 0; r < routes.size() && !success; r++)
    {
        client.print_and_log("[INFO] %s -> Trying route [%zu/%zu]: %s\n",
                             __FUNCTION__, r + 1, routes.size(), routes[r].c_str());

        std::vector<std::string> hop_parts = client.split(routes[r], '.');
        if (hop_parts.size() != 2)
        {
            client.print_and_log("[WARN] %s -> Invalid route format at index %zu\n", __FUNCTION__, r);
            continue;
        }

        int hop_count = 0;
        try
        {
            hop_count = std::stoi(hop_parts[0]);
        }
        catch (const std::exception &e)
        {
            client.print_and_log("[WARN] %s -> Failed to parse hop count '%s': %s\n",
                                 __FUNCTION__, hop_parts[0].c_str(), e.what());
            continue;
        }
        if (hop_count <= 0)
        {
            client.print_and_log("[WARN] %s -> Invalid hop count %d\n", __FUNCTION__, hop_count);
            continue;
        }

        const std::string &path = hop_parts[1];
        if (path.empty())
        {
            client.print_and_log("[WARN] %s -> Empty path\n", __FUNCTION__);
            continue;
        }

        std::string dest_path = extract_dest_path(path, hop_count);
        if (dest_path.empty())
        {
            client.print_and_log("[WARN] %s -> Failed to extract destination path\n", __FUNCTION__);
            continue;
        }

        uint8_t parent_set_cmd = 0x00;
        len = build_prettymesh_packet(
            buf, 0x2E, 0x11,
            this->pan_source_addr,
            hop_count, dest_path,
            &parent_set_cmd, 1);

        if (len <= 0)
        {
            client.print_and_log("[ERROR] %s -> build_prettymesh_packet failed\n", __FUNCTION__);
            continue;
        }

        client.meter_pkt_type = 0x11;
        client.set_recv_timeout_for_client(12);

        if (client.write_to_client(buf, len) != SUCCESS)
        {
            client.print_and_log("[ERROR] %s -> Initial write_to_client failed\n", __FUNCTION__);
            continue;
        }

        uint8_t poll_retry = 0;
        uint8_t timeout_retry = 0;
        uint8_t pmesh_retry = 0;
        const uint8_t MAX_RETRIES = 3;
        bool done = false;
        bool invalid_resp = false; // ← track invalid responses

        while (!done)
        {
            int ret = client.receive_data_and_validate_response();
            switch (ret)
            {
            case SUCCESS:
                if (client.buffer_rx_length >= 14 && client.client_rx_buffer[2] == 0x12)
                {
                    client.print_and_log("[SUCCESS] %s -> Parent set successful via route %zu\n",
                                         __FUNCTION__, r);
                    client.need_to_validate_src_addr = false;
                    success = true;
                    done = true;
                }
                else
                {
                    client.print_and_log("[ERROR] %s -> Invalid success response\n", __FUNCTION__);
                    done = true;
                }
                break;

            case POLL_TIMEOUT:
                if (poll_retry < MAX_RETRIES)
                {
                    poll_retry++;
                    client.print_and_log("[RETRY] %s -> POLL_TIMEOUT, attempt %u/%u\n",
                                         __FUNCTION__, poll_retry, MAX_RETRIES);
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[WARN] %s -> POLL_TIMEOUT max retries\n", __FUNCTION__);
                if (!invalid_resp)
                {
                    client.gatewayStatus = Status::DISCONNECTED;
                    return POLL_TIMEOUT;
                }
                done = true;
                break;

            case TIMEOUT_RECEIVED:
                if (timeout_retry < MAX_RETRIES)
                {
                    timeout_retry++;
                    client.print_and_log("[RETRY] %s -> TIMEOUT_RECEIVED, attempt %u/%u\n",
                                         __FUNCTION__, timeout_retry, MAX_RETRIES);
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[WARN] %s -> TIMEOUT_RECEIVED max retries\n", __FUNCTION__);
                done = true;
                break;

            case PMESH_ERROR:
                if (pmesh_retry < MAX_RETRIES)
                {
                    pmesh_retry++;
                    client.print_and_log("[RETRY] %s -> PMESH_ERROR, attempt %u/%u\n",
                                         __FUNCTION__, pmesh_retry, MAX_RETRIES);
                    if (client.write_to_client(buf, len) != SUCCESS)
                        done = true;
                    break;
                }
                client.print_and_log("[WARN] %s -> PMESH_ERROR max retries\n", __FUNCTION__);
                done = true;
                break;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = true;
                client.need_to_validate_src_addr = true;
                client.print_and_log("[%s] RESPONSE\n", ret == INVALID_RESPONSE ? "INVALID" : "COMMAND_IN_PROGRESS");
                break;

            default:
                client.print_and_log("[WARN] %s -> Unhandled return code %d\n", __FUNCTION__, ret);
                done = true;
                break;
            }
        }
    }

    return success ? SUCCESS : FAILURE;
}

/// Handle meter FUOTA cancel requests and failed requests.
void Fuota::handle_meter_fuota_cancel()
{
    if (client.has_pending_cancel_meter())
    {
        client.print_and_log(
            "⏹️ [METER FUOTA] 🔄 INTERRUPTING METER FUOTA | Processing CANCEL request\n");

        client.process_cancelled_meter_fuota_requests();
    }
    if (client.has_pending_cancel_rf())
    {
        client.print_and_log("⏹️ [RF FUOTA] 🔄 INTERRUPTING RF FUOTA | Processing CANCEL request\n");
        client.process_cancelled_rf_fuota_requests();
    }
    if (client.Failed_Req_flag)
    {
        client.print_and_log(
            "⏹️ [METER FUOTA]  PROCESSING FAILED REQUESTS\n");
        client.process_failed_requests();
        client.Failed_Req_flag = 0; // Reset failed request flag after processing
    }
}

// ============================================================================
//  SESSION CHECKPOINT — implementations (added 13/07/26)
// ============================================================================

bool Fuota::is_meter_fuota_in_progress() const
{
    return client.Meter_Fuota_flag && ondemand_fuota_state != FUOTA_STATE::IDLE;
}

void Fuota::snapshot(sc::FuotaCheckpoint &cp) const
{
    if (client.Meter_Fuota_flag)
    {
        cp.meter_active = true;

        client.print_and_log("[SNAPSHOT] Meter FUOTA in progress: request_id=%d state=%d hop_count=%d target_mac=%s\n",
                             this->ondemand_request_id, this->ondemand_fuota_state, this->Meter_hop_count, this->meter_target_mac.c_str());

        cp.meter_request_id = this->ondemand_request_id;
        cp.meter_state = this->ondemand_fuota_state;
        cp.meter_hop_count = this->Meter_hop_count;
        cp.meter_target_mac = this->meter_target_mac;
        cp.pan_source_addr = this->pan_source_addr;
        cp.route_string = this->route_string;
        cp.firmware_path = this->firmware_path;

        // Serialize key_command as hex
        cp.key_command_hex.clear();
        if (key_command_length > 0)
        {
            char hex[3];
            for (int i = 0; i < key_command_length; ++i)
            {
                snprintf(hex, sizeof(hex), "%02X", key_command[i]);
                cp.key_command_hex.push_back(hex[0]);
                cp.key_command_hex.push_back(hex[1]);
            }
        }
        cp.key_command_len = this->key_command_length;

        cp.firmware_size = this->total_firmwaresize;
        cp.sector_value = this->sector_value;
        cp.base_hdr_len = BASE_HDR_LEN;
        cp.max_sub_page_count = this->meter_max_sub_page_count;

        // Progress
        cp.current_page = static_cast<int>(page_count);
        cp.current_subpage = subpage_count;
        cp.total_pages = session.flash_page_count;
        cp.total_subpages = session.flash_subpage_count;

        // Pending activations (unscheduled)
        cp.pending_activations.clear();
        for (const auto &a : this->pending_meter_activations)
        {
            sc::ActivationItemSnapshot s;
            s.request_id = a.request_id;
            s.scheduled_epoch_ms = 0; // not yet scheduled
            cp.pending_activations.push_back(s);
        }
        print_checkpoint_table(cp, "SNAPSHOT");
    }
    else
    {
        client.print_and_log("No PENDING METER FUOTA TO RESUME LATER\n");
    }
}

bool Fuota::restore(const sc::FuotaCheckpoint &cp)
{
    if (!cp.meter_active)
    {
        meter_fuota_resuming = false;
        pending_meter_activations.clear();
        print_checkpoint_table(cp, "RESTORE");
        return true;
    }

    // Restore basic context
    this->ondemand_fuota_state = cp.meter_state;
    this->ondemand_request_id = cp.meter_request_id;
    this->Meter_hop_count = cp.meter_hop_count;
    this->meter_target_mac = cp.meter_target_mac;
    this->pan_source_addr = cp.pan_source_addr;
    this->route_string = cp.route_string;
    this->firmware_path = cp.firmware_path;
    dest_addr = cp.meter_target_mac;
    cntx_active = true;

    // Restore key_command
    if (!cp.key_command_hex.empty() && cp.key_command_len > 0)
    {
        size_t hex_len = cp.key_command_hex.length();
        if (hex_len >= (size_t)cp.key_command_len * 2)
        {
            Utility::convert_asc_hex_string_to_bytes(key_command,
                                                     (const uint8_t *)cp.key_command_hex.c_str(),
                                                     cp.key_command_len * 2);
        }
        key_command_length = cp.key_command_len;
    }
    else
    {
        key_command_length = 0;
    }

    // Restore firmware and progress
    this->total_firmwaresize = cp.firmware_size;
    this->sector_value = cp.sector_value;
    this->BASE_HDR_LEN = cp.base_hdr_len;
    this->meter_max_sub_page_count = cp.max_sub_page_count;

    page_count = static_cast<unsigned int>(cp.current_page);
    subpage_count = cp.current_subpage;
    session.flash_page_count = cp.total_pages;
    session.flash_subpage_count = cp.total_subpages;

    // ============================================================
    // FIX (defensive): if the saved page/subpage is clearly corrupt
    // (e.g. both 0xFFFF from an uninitialised struct), reset to 0 so
    // the transfer restarts from the first subpage of the first page.
    // This can only happen with a hand-edited or partial checkpoint.
    // ============================================================
    if (cp.current_page == 0xFFFF || cp.current_subpage == 0xFFFF)
    {
        client.print_and_log(
            "[RESTORE] WARNING: corrupt page/subpage (page=0x%X sub=0x%X) — resetting to 0\n",
            cp.current_page, cp.current_subpage);
        page_count = 0;
        subpage_count = 0;
    }

    // Restore pending activations
    pending_meter_activations.clear();
    for (const auto &s : cp.pending_activations)
    {
        PendingActivationRequest a;
        a.request_id = s.request_id;
        a.hop_count = 0; // can be inferred later from route_string
        pending_meter_activations.push_back(a);
    }

    // ============================================================
    // The flag tells handle_FW_image_transfer() NOT to wipe the
    // restored counters and rewind the firmware file. Set it
    // unconditionally — for early states (SECTOR_READ / ERASE_FLASH)
    // the flag is harmless because those states don't touch
    // page_count/subpage_count.
    // ============================================================
    meter_fuota_resuming = true;
    client.print_and_log(
        "[METER FUOTA RESTORE] Resuming request %d from state %d, %zu pending activations, "
        "page=%d/%d sub=%d/%d sector=%u base_hdr=%d\n",
        cp.meter_request_id, cp.meter_state, pending_meter_activations.size(),
        cp.current_page, cp.total_pages,
        cp.current_subpage, cp.total_subpages,
        (unsigned)cp.sector_value, cp.base_hdr_len);

    print_checkpoint_table(cp, "RESTORE");
    return true;
}

int64_t Fuota::stale_window_ms_for_state(int fuota_state)
{
    // Long-running states get a longer window. Anything past page-transfer
    // is "expensive" — don't drop the resume just because of a long flap.
    switch (fuota_state)
    {
    case FUOTA_STATE::FW_IMAGE_TRANSFER:
    case FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER:
    case FUOTA_STATE::ERASE_FLASH:
    case FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE:
    case FUOTA_STATE::ACTIVATE_NEW_FWIMAGE:
    case FUOTA_STATE::SEND_ACTIVATE_CMD:
        return 90LL * 60 * 1000; // 90 min
    case FUOTA_STATE::NETWORK_SILENCE:
    case FUOTA_STATE::TARGET_NODE_SILENCE:
    case FUOTA_STATE::GATEWAY_PATH_SILENCE:
        return 30LL * 60 * 1000; // 30 min
    case FUOTA_STATE::IDLE:
    default:
        return 5LL * 60 * 1000; // 5 min — short window, no real loss
    }
}

void Fuota::print_checkpoint_table(const sc::FuotaCheckpoint &cp, const char *tag) const
{
    const char *line =
        "+----------------------------+----------------------------------------------+";

    auto row_s = [&](const char *name, const char *val)
    {
        client.print_and_log("| %-26s | %-44.44s |\n", name, val);
    };
    auto row_i = [&](const char *name, long val)
    {
        char buf[24];
        snprintf(buf, sizeof(buf), "%ld", val);
        row_s(name, buf);
    };
    auto row_hex = [&](const char *name, const std::string &hex)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "(%zu ch) %.32s%s",
                 hex.size(), hex.c_str(), hex.size() > 32 ? "..." : "");
        row_s(name, buf);
    };

    client.print_and_log("\n[%s] METER FUOTA checkpoint\n%s\n", tag, line);
    client.print_and_log("| %-26s | %-44s |\n", "Field", "Value");
    client.print_and_log("%s\n", line);

    row_i("meter_active", cp.meter_active);
    if (cp.meter_active)
    {
        row_i("meter_request_id", cp.meter_request_id);
        row_i("meter_state", cp.meter_state);
        row_i("meter_hop_count", cp.meter_hop_count);
        row_s("meter_target_mac", cp.meter_target_mac.c_str());
        row_s("pan_source_addr", cp.pan_source_addr.c_str());
        row_s("route_string", cp.route_string.c_str());
        row_s("firmware_path", cp.firmware_path.c_str());
        row_i("key_command_len", cp.key_command_len);
        row_hex("key_command_hex", cp.key_command_hex);
        row_i("firmware_size", cp.firmware_size);
        row_i("sector_value", cp.sector_value);
        row_i("base_hdr_len", cp.base_hdr_len);
        row_i("max_sub_page_count", cp.max_sub_page_count);
        {
            char prog[48];
            snprintf(prog, sizeof(prog), "page %d/%d  subpage %d/%d",
                     cp.current_page, cp.total_pages,
                     cp.current_subpage, cp.total_subpages);
            row_s("progress", prog);
        }
        row_i("pending_activations", (long)cp.pending_activations.size());
        for (size_t i = 0; i < cp.pending_activations.size(); ++i)
        {
            char name[32], val[48];
            snprintf(name, sizeof(name), "  activation[%zu]", i);
            snprintf(val, sizeof(val), "req_id=%d sched_ms=%lld",
                     cp.pending_activations[i].request_id,
                     (long long)cp.pending_activations[i].scheduled_epoch_ms);
            row_s(name, val);
        }
    }
    client.print_and_log("%s\n", line);
}

#endif // __FUOTA_CPP__

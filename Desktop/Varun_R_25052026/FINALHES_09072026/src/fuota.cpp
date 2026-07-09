#ifndef __FUOTA_CPP__
#define __FUOTA_CPP__

#include "../inc/fuota.h"
#include "../inc/client.h"
#include "../inc/mqtt.h"
#include <cstring>

#define PHY_LAYER_PKT_SIZE 128
#define FUOTA_CMD_LEN 8 // Header (7 Byte) + Checksum (1 Byte)

Fuota::Fuota(Client &c) : client(c)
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
    active_requests[request_id] = ctx;

    client.print_and_log("(%s) -> [MULTI-GROUP] Created new request context for request_id=%d (total active=%zu)\n", client.gateway_id, request_id, active_requests.size());

    return &active_requests[request_id];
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

/**
 * @brief Cleanup a completed request context
 * @param request_id The request to clean up
 */
void Fuota::cleanup_request_context(int request_id)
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
}
// ================================================================

void Fuota::process_fuota_queue()
{
    client.print_and_log("(%s) -> Processing FUOTA queue...\n", client.gateway_id);

    // **FIRST PRIORITY: Check for pending Resume FUOTA**
    if (this->resume_fuota_flag == true)
    {
        client.print_and_log("(%s) -> [RESUME FUOTA] 🔄 Processing RESUME FUOTA (from RFMeterFUOTA queue after gateway reconnection)\n", client.gateway_id);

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
                if (!client.RF_Meter_FUOTA.empty())
                {
                    front_bytes_copy = client.RF_Meter_FUOTA.front();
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
                            if (!client.RF_Meter_FUOTA.empty())
                                client.RF_Meter_FUOTA.pop();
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

    // **STAGE 1: MAIN LOOP - Process On-Demand FUOTA from RF_Meter_FUOTA queue (from MQTT)**
    // Maintain while loop that processes queue: while(!rf_meter_fuota.empty() && fuota_flag == 1)
    while (true)
    {
        // **IMPORTANT (13022026): Check if STILL waiting for response on CURRENT request - don't process new requests**
        // CRITICAL FIX: Only block if waiting_for_response is true AND the active request is STILL in a non-terminal state
        // If ondemand_fuota_state is NETWORK_UNSILENCE or ROLLBACK_TO_NORMAL_COMM_MODE, request is completing → allow dequeue
        if (this->waiting_for_response == true &&
            this->ondemand_fuota_state != FUOTA_STATE::NETWORK_UNSILENCE &&
            this->ondemand_fuota_state != FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE &&
            this->ondemand_fuota_state != FUOTA_STATE::IDLE)
        {
            client.print_and_log("(%s) -> ⏳ Waiting for meter response (state=%d), skipping new requests - will retry when response arrives\n", client.gateway_id, (int)this->ondemand_fuota_state);
            return; // Exit to let response handler continue FSM
        }

        // Dequeue ONE command under lock and process it
        std::vector<uint8_t> dequeued_cmd;
        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            if (client.RF_Meter_FUOTA.empty() || client.FUOTA_flag != 1)
                break;
            dequeued_cmd = client.RF_Meter_FUOTA.front();
            client.RF_Meter_FUOTA.pop();
        }

        client.print_and_log("(%s) -> [ON-DEMAND FUOTA] 📥 Processing ON-DEMAND FUOTA request from MQTT (from RF_Meter_FUOTA queue)\n", client.gateway_id);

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
        if (semicolon_pos != std::string::npos)
        {
            std::string alternate = hop_part.substr(semicolon_pos + 1);
            dot_pos = alternate.find('.');
            if (dot_pos != std::string::npos)
            {
                client.print_and_log("(%s) -> FUOTA alternate path found\n", client.gateway_id);
                try
                {
                    int alt_hop_count = std::stoi(alternate.substr(0, dot_pos));
                    std::string alt_path_str = alternate.substr(dot_pos + 1);

                    // Convert alternate path to bytes
                    hex_len = alt_path_str.length();
                    if (hex_len % 2 == 0)
                    {
                        byte_len = hex_len / 2;
                        alternate_path_vector.resize(byte_len);
                        Utility::ascii_hex_to_bin(alternate_path_vector.data(), alt_path_str.c_str(), hex_len);

                        // Store alternate path for future use (NOT applying it yet)
                        this->alternate_hop_count = alt_hop_count;
                        memcpy(this->alternate_path, alternate_path_vector.data(), byte_len);
                        client.print_and_log("(%s) -> Alternate path stored: hop_count=%d\n", client.gateway_id, alt_hop_count);
                    }
                }
                catch (const std::exception &e)
                {
                    client.print_and_log("(%s) -> [ERROR] Failed to parse alternate path: %s\n", client.gateway_id, e.what());
                    // Continue with primary path only
                }
            }
        }

        this->firmware_path = parts[5];
        this->firmware_file = parts[6];

        client.print_and_log("[FUOTA] Dequeued REQ=%d HOP=%d FW=%s\n", client.request_id, client.hop_count, this->firmware_file.c_str());

        // --- 17042026 PATCH: Check for empty firmware filename and update status in DB before exit/dequeue ---
        if (this->firmware_file.empty() || this->firmware_file == ".")
        {
            client.print_and_log("(%s) -> [ERROR] Firmware filename is empty or invalid, updating status and skipping request\n", client.gateway_id);
            // Update request status to DB as failed due to file not found
            this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*failure*/, client.request_id);
            // Safely complete this request and process next if any
            this->waiting_for_response = false; // Clear waiting flag to allow next request processing
            this->handle_fuota_completion();
            // Check if queue is empty after this, disable FUOTA flag and exit
            bool queue_empty = false;
            {
                std::lock_guard<std::mutex> qlock(client.queue_mutex);
                queue_empty = client.RF_Meter_FUOTA.empty();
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
    if (client.RF_Meter_FUOTA.empty() && client.FUOTA_flag == 1)
    {
        if (ondemand_fuota_state == FUOTA_STATE::IDLE)
        {
            // FSM is idle AND queue is empty - safe to cleanup
            client.print_and_log("(%s) -> [FUOTA] Queue empty and FSM idle, switching to ROLLBACK_TO_NORMAL_COMM_MODE cleanup mode\n", client.gateway_id);
            ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
            this->cansend_fuota_next_command();
        }
        else
        {
            // FSM is still processing (waiting for response) - do NOT transition yet
            client.print_and_log("(%s) -> [FUOTA] Queue FSM still active (state=%d) - waiting for response before cleanup\n", client.gateway_id, (int)ondemand_fuota_state);
        }
    }

    // **Normal exit: return to normal state**
    if (client.RF_Meter_FUOTA.empty() && ondemand_fuota_state == FUOTA_STATE::IDLE)
    {
        client.print_and_log("[FUOTA] No pending FUOTA requests in queue and FSM idle — switching to ROLLBACK_TO_NORMAL_COMM_MODE (normal communications).\n");
        ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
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
    client.print_and_log("(%s) -> Checking firmware existence at: %s\n", client.gateway_id, firmware_path.c_str());

    // Validate directory existence
    if (!fs::exists(dcu_folder))
    {
        client.print_and_log("[ERROR] FUOTA directory not found: %s\n", dcu_folder.c_str());
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
        this->handle_fuota_completion();
        return;
    }

    if (!fs::exists(firmware_path))
    {
        client.print_and_log("[ERROR] Firmware not found: %s\n", firmware_path.c_str());
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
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
    client.print_and_log("Opening firmware file: %s\n", firmware_path.c_str());
    errno = 0;
    this->fouta_read_fd = fopen(firmware_path.c_str(), "rb");
    if (!this->fouta_read_fd)
    {
        client.print_and_log("(%s) -> [ERROR] fopen failed: %s (errno=%d)\n", client.gateway_id, strerror(errno), errno);
        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_OPEN_FAILED, 0, this->current_active_request_id.load());
        this->waiting_for_response = false;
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

    session.header_len = this->calculate_dynamic_header_len(client.hop_count); // 22012026
    session.file = client.firmware_path;

    client.print_and_log("(%s) -> Firmware file found: %s\n", client.gateway_id, session.file.c_str());

    if (session.file.empty())
    {
        client.print_and_log("(%s) -> [ERROR] No firmware file available at runtime\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::FILENOT_FOUND, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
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

    client.print_and_log(" -> Requested cmd len (%d) is: ", cmd_len);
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

    client.print_and_log("Packet length: %d", c->pkt_length);
    client.print_and_log(", Router Count: %d\n", this->router_path.hop_count);

    // Copy PAN ID
    memcpy(&c->panid[0], this->panid, 4);
    client.print_and_log("Panid: ");
    for (int i = 0; i < 4; i++)
        client.print_and_log("%02X ", ((unsigned char *)&c->panid)[i]);
    client.print_and_log("\n");

    c->flags = packet_type;
    t = pkt_buffer + sizeof(struct common_header);
    req_header = (struct data_query_header *)t;

    memcpy(req_header->source_address, this->dcu_short_addr, 4); // Source address is last 4 bytes of DCU ID
    client.print_and_log("Source Address: ");
    for (int i = 0; i < 4; i++)
        client.print_and_log("%02X ", ((unsigned char *)&req_header->source_address)[i]);
    client.print_and_log("\n");

    client.print_and_log("Destination Address: ");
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

    // Finalize buffer for output
    // client.print_and_log("OTA request_cmd is: ", sizeof(this->client_tx_buffer), this->client_tx_buffer);

    // client.print_and_log("OTA Arranged cmd Header: ");
    // for (int i = 0; i < c->pkt_length + 1; i++)
    // {
    //     client.print_and_log("%02X ", this->client_tx_buffer[i]);
    // }
    // client.print_and_log("\n");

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
    // for (int i = 0; i < 8; i++)
    // {
    //     client.print_and_log(" %02X", this->current_fuota_target_mac[i]);
    // }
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
    Utility::ascii_hex_to_bin(final_dest_mac, "3CC1F601", 8);

    /* CRITICAL: Always use requested_target_device directly as the authoritative final destination. */
    memcpy(&final_dest_mac[4], this->requested_target_device, 4);

    client.print_and_log("(%s) -> Lastsector read: Using authoritative FUOTA target = %02X%02X%02X%02X (from requested_target_device)\n",
                         client.gateway_id, final_dest_mac[4], final_dest_mac[5], final_dest_mac[6], final_dest_mac[7]);

    /* Look up the correct route from database for this target device */
    router_path_t correct_route;
    memset(&correct_route, 0, sizeof(correct_route));
    this->get_target_node_route(final_dest_mac, &correct_route);

    if (correct_route.hop_count > 0 && correct_route.hop_count <= 32)
    {
        client.print_and_log("(%s) -> Database route found: %d hop(s)\n", client.gateway_id, correct_route.hop_count);
        for (int i = 0; i < correct_route.hop_count; ++i)
        {
            client.print_and_log("(%s) ->   Hop[%d]: %02X %02X %02X %02X\n", client.gateway_id, i,
                                 correct_route.paths[i][0], correct_route.paths[i][1],
                                 correct_route.paths[i][2], correct_route.paths[i][3]);
        }
    }
    else
    {
        client.print_and_log("(%s) -> WARNING: No database route found, checking current_fuota_route\n", client.gateway_id);
    }

    memcpy(this->ondemand_mac_addr, final_dest_mac, 8);

    /* Use the database route (correct_route) if available, otherwise fallback to current_fuota_route */
    router_path_t *route_to_use = (correct_route.hop_count > 0) ? &correct_route : (router_path_t *)this->current_fuota_route;

    this->frame_pmesh_fuota_cmd_header_for_target_node_direct(FUOTA_DATA_QUERY, this->lastsector_page_read, sizeof(this->lastsector_page_read), this->ondemand_mac_addr, route_to_use);

    int length = this->client_tx_buffer[1] + 1;

    if (length <= 0)
    {
        client.print_and_log("(%s) -> frame headerbuild failed\n", client.gateway_id);
        return st;
    }

    const int MAX_RETRY = 3;
    for (int attempt = 1; attempt <= MAX_RETRY; ++attempt)
    {
        client.print_and_log("(%s) -> Attempt %d to read lastsector page\n", client.gateway_id, attempt);
        // --- TX ---
        ssize_t sent = write(client.get_client_socket(), this->client_tx_buffer, this->client_tx_buffer[1] + 1);
        if (sent < 0)
        {
            client.print_and_log("(%s) -> Error sending lastSector_page read failed:%d \n", client.gateway_id, strerror(errno));
            continue; // retry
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

        // --- RX ---
        uint8_t resp[512] = {0};
        ssize_t rlen = read(client.get_client_socket(), resp, sizeof(resp));

        if (rlen <= 0)
        {
            client.print_and_log("(%s) -> Read failed or timedout:%d resplen:%d (attempt:%d)\n", client.gateway_id, strerror(errno), rlen, attempt);
            continue; // retry up to MAX_RETRY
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

        // client.print_and_log("RX", rxdtime, millisec, resp, rlen);
        /*
        last page read recved delayed response with valid content with wrong packet type.
        */
        // Robust handling: if the meter indicates "device busy" or "command in
        // progress" the response may be malformed or truncated. Many devices
        // append a status byte (0x07 or 0x06) as the final byte. Treat these
        // cases as busy/in-progress and wait before retrying instead of
        // immediately retrying which floods the device.
        if (rlen > 0 && (resp[2] == 0x09 && (resp[rlen - 1] == 0x07 || resp[rlen - 1] == 0x06 || resp[rlen - 1] == 0x01)))
        {
            if (resp[rlen - 1] == 0x07)
            {
                client.print_and_log("(%s) -> Command-in-progress (status=0x07) received - waiting before retrying...\n", client.gateway_id);
                // Wait longer (12s) for the device to finish its internal operation
                this->wait_after_flash(12, this->thread_run);
            }
            else
            {
                client.print_and_log("(%s) -> Device busy (status=0x06) received go for retrying...\n", client.gateway_id);
            }
            continue; // retry after waiting
        }

        const int MIN_LASTSECTOR_RESP_LEN = 8;
        if (rlen < MIN_LASTSECTOR_RESP_LEN || resp[rlen - 7] != 0x0D)
        {
            client.print_and_log("(%s) -> Invalid Packet of response or packet too short (len=%zd)\n", client.gateway_id, rlen);
            if (rlen >= 8)
                client.print_and_log("(%s) -> Treating as invalid/delayed/noresp/timeout and retrying...%02X %02X\n", client.gateway_id, resp[rlen - 8], resp[rlen - 7]);
            else
                client.print_and_log("(%s) -> Treating as invalid/delayed/noresp/timeout and retrying... (short response)\n", client.gateway_id);
            continue; // retry
        }

        // --- Check content validity ---
        if (resp[2] == 0x0A && (resp[rlen - 1] != 0x06 && resp[rlen - 1] != 0x07))
        {
            // valid response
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

            // client.set_poll_timeout(20);
            this->wait_after_flash(12, this->thread_run);
            continue;
        }
        else if (resp[2] != 0x0A)
        {
            client.print_and_log("(%s) -> Received response with status: 0x%02X\n", client.gateway_id, resp[2]);
            continue; // retry
        }

        // --- Parse valid response ---
        int expected_hdr_len = this->update_fuota_response_buff(); // 2F 6E 06 01 17 00 0A
        ssize_t idx_subpage = expected_hdr_len + 7;
        ssize_t idx_page_hi = expected_hdr_len + 5;
        ssize_t idx_page_lo = expected_hdr_len + 6;

        int max_subpage = this->meter_max_sub_page_count > 0 ? this->meter_max_sub_page_count : this->get_max_sub_page_count(this->FUOTA_Cmd_Header_Len);
        unsigned int max_page = 0;
        if (this->total_firmwaresize > 0 && this->sector_value > 0)
            max_page = this->get_max_page_count(this->total_firmwaresize);

        auto is_invalid_response = [&](int page, int subpage)
        {
            return page == 0xFFFF || subpage == 0xFF ||
                   (max_page > 0 && (unsigned int)page >= max_page) ||
                   (max_subpage > 0 && subpage >= max_subpage);
        };

        if (rlen > idx_page_lo)
        {
            client.print_and_log("--------------valid responses----------\n");
            int page = (resp[idx_page_hi] << 8) | resp[idx_page_lo];
            int subpage = resp[idx_subpage];

            if (is_invalid_response(page, subpage))
            {
                client.print_and_log("(%s) -> Invalid lastsector response values: page = 0x%04X subpage = 0x%02X; retrying...\n", client.gateway_id, page, subpage);
                continue;
            }

            st.subpage = subpage;
            st.page = page;
            client.print_and_log("(%s) -> subPage:%d\n", client.gateway_id, st.subpage);
            client.print_and_log("(%s) -> Page:%d\n", client.gateway_id, st.page);
            st.valid = true;
            break; // success
        }
        else
        {

            client.print_and_log("FUOTA page mis-match framing the response\n");

            if (rlen >= 6)
            {
                st.subpage = resp[rlen - 2];
                st.page = resp[rlen - 3];
                client.print_and_log("(%s) -> Fallback parsed page:%d subpage:%d\n", client.gateway_id, st.page, st.subpage);

                if (is_invalid_response(st.page, st.subpage))
                {
                    client.print_and_log("(%s) -> Invalid fallback lastsector response values: page=0x%04X subpage=0x%02X; retrying...\n", client.gateway_id, st.page, st.subpage);
                    continue;
                }
                st.valid = true;
            }
            break; // we still consider it valid enough to continue
        }
    }

    if (!st.valid)
    {
        // Failed to read lastsector page after MAX_RETRY (3) internal retries
        // Increment consecutive failure counter
        this->lastsector_read_failure_count++;

        client.print_and_log("(%s) -> [LASTSECTOR_READ] Failed after %d internal retries. Failure count: %d/%d\n", client.gateway_id, MAX_RETRY, this->lastsector_read_failure_count, MAX_LASTSECTOR_READ_FAILURES);

        // Check if we've exceeded maximum allowed consecutive failures
        if (this->lastsector_read_failure_count >= MAX_LASTSECTOR_READ_FAILURES)
        {
            client.print_and_log("(%s) -> [LASTSECTOR_READ] CRITICAL: Failed %d consecutive requests to read lastsector page. Exiting FUOTA mode.\n", client.gateway_id, MAX_LASTSECTOR_READ_FAILURES);

            // Update FUOTA status to indicate failure to get page/subpage count
            this->ondemand_fuota_update_status(FuotaProgStatus::GET_P_SUB_PAGE_COUNT, 0 /* error_code */, this->current_active_request_id.load());

            // Exit FUOTA mode by calling completion handler
            this->waiting_for_response = false;
            this->stop_retry_context();
            this->lastsector_read_failure_count = 0; // Reset for next request
            // Mark that this path triggered a terminal FUOTA abort so callers can return FUOTA_ABORT
            this->lastsector_triggered_fuota_abort = true;
            // this->handle_fuota_completion(); // Check queue and process next request

            return st; // Return invalid status (will not be used as we already handled completion)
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

void Fuota::insert_alternate_path(const unsigned char *mac_address, const unsigned char *route_path_full, unsigned char hop_count)
{
    client.print_and_log("Function:%s\n", __FUNCTION__);
    auto new_path = std::make_unique<alternate_path_info>();

    // Copy target meter MAC (8 bytes)
    memcpy(new_path->meter_mac_address, mac_address, 8);

    // Each hop is 8 bytes in DB → we store last 4 bytes only
    size_t total_full_bytes = (size_t)hop_count * 8; // DB format
    // size_t total_compressed = (size_t)hop_count * 4; // Our stored format

    // Clear buffer first
    memset(new_path->route_path, 0, sizeof(new_path->route_path));

    for (int i = 0; i < hop_count; ++i)
    {
        size_t src_offset = (size_t)i * 8 + 4; // LAST 4 bytes of 8-byte hop
        size_t dst_offset = (size_t)i * 4;

        if (src_offset + 4 <= total_full_bytes &&
            dst_offset + 4 <= sizeof(new_path->route_path))
        {
            memcpy(&new_path->route_path[dst_offset], &route_path_full[src_offset], 4);
        }
        else
        {
            client.print_and_log("(%s) ->  Warning: invalid hop offset while compressing route!", client.gateway_id);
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
    client.print_and_log("Command Data Length: %d\n", cmd_len);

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

    int desired_hop_count = client.hop_count;
    if (desired_hop_count < 0)
        desired_hop_count = 0;
    if (desired_hop_count > 32)
        desired_hop_count = 32;

    route_entry *db_route = nullptr;
    if (this->gateway_route_info && desired_hop_count > 0)
    {
        // Look up matching DB route for this target MAC
        for (auto e : *(this->gateway_route_info))
        {
            if (memcmp(e->target_mac, target_mac, 8) == 0)
            {
                db_route = e;
                break;
            }
        }
    }

    if (db_route)
    {
        actual_hop_count = std::min((int)db_route->hop_count, desired_hop_count);
    }
    else if (target_route)
    {
        actual_hop_count = (int)target_route->hop_count;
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
        // Copy intermediate router hops from DB route if available, else from provided route
        if (db_route)
        {
            for (int i = 0; i < actual_hop_count; ++i)
            {
                memcpy(&ptr->addr_array[i * 4], &db_route->route_path[i * 4], 4);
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
                    memcpy(&ptr->addr_array[i * 4], target_route->paths[i], 4);
                    client.print_and_log("  Hop[%d]: %02X %02X %02X %02X\n", i,
                                         target_route->paths[i][0], target_route->paths[i][1], target_route->paths[i][2], target_route->paths[i][3]);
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
    client.print_and_log("(%s) -> Debug: hop_count:%d\n", client.gateway_id, actual_hop_count);

    if (actual_hop_count > 0)
    {
        client.print_and_log(" Next-hop (wire-destination) = %02X:%02X:%02X:%02X\n",
                             ptr->addr_array[0], ptr->addr_array[1], ptr->addr_array[2], ptr->addr_array[3]);
        client.print_and_log(" Final-hop = %02X:%02X:%02X:%02X\n",
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 0],
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 1],
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 2],
                             ptr->addr_array[(actual_hop_count - 1) * 4 + 3]);
    }
    else
    {
        client.print_and_log(" No hops, addr_array[0..3] = %02X:%02X:%02X:%02X\n", ptr->addr_array[0], ptr->addr_array[1], ptr->addr_array[2], ptr->addr_array[3]);
    }

    // print final packet
    client.print_and_log("Base length: %d, Command length: %d\n", base_len, cmd_len);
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
    client.print_and_log("Function:%s\n", __FUNCTION__);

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
        client.print_and_log("Error sending FUOTA command: %s\n", strerror(errno));
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*success*/, this->current_active_request_id.load());
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        client.gatewayStatus = Status::DISCONNECTED; // mark gateway as disconnected to trigger cleanup

        return e_failure;
    }

    this->waiting_for_response = true;
    // mark the client state so poll_timeout_handler will check FUOTA branch
    client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
    client.print_and_log("(%s) -> [DEBUG] timeoutState set to %d after send\n", client.gateway_id, client.stateInfo.timeoutState);
    this->start_fuota_response_timer(FUOTA_TIMEOUT_SEC);
    return e_success_1;
}

// step 2: command building for gateway node silence
int Fuota::prepare_gateway_silence_cmd()
{
    client.print_and_log("(%s)", client.gateway_id, ": \n", __FUNCTION__);

    if (this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
    {
        switch (this->fuota_gateway_silence_state)
        {
        case PATH_SILENCE_STATE::AT_FUOTA_ENABLE:
        {
            int retValue = this->frame_pmesh_ota_cmd_header(MESH_COMMISSION_PACKET_TYPE, fuota_enable, sizeof(fuota_enable));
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
        client.print_and_log("Network Silence State - Preparing FUOTA command\n");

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
    if (!valid_target)
    {
        client.print_and_log("(%s) -> ERROR: requested_target_device invalid (all zero)!\n", client.gateway_id);
        client.print_Tx_Rx("(%s) -> Requested Target Device: ", client.gateway_id);

        this->ondemand_fuota_update_status(FuotaProgStatus::SILENCE_TARGET_NODE, 0 /*success*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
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

    if (client.gatewayStatus != Status::CONNECTED)
        return e_failure;

    if (!thread_run.load(std::memory_order_acquire))
        return e_failure;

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
        this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_READ_FAILED, 0 /*failure*/, this->current_active_request_id.load());
        this->waiting_for_response = false;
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
            this->wait_after_flash(12, this->thread_run);
        }
        {
            std::lock_guard<std::mutex> lock(this->target_route_mutex);
            this->current_target_route = saved_route;
        }
    }
    // If parent read failed after all retries, go for parent write
    client.print_and_log("(%s) -> Parent read failed after all retries, attempting parent write.\n", client.gateway_id);
    return this->prepare_parent_set_target_node_cmd();
}

int Fuota::prepare_parent_set_target_node_cmd()
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    if (client.gatewayStatus != Status::CONNECTED)
        return e_failure;

    if (!thread_run.load(std::memory_order_acquire))
        return e_failure;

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
        // Check queue: if empty, go for gateway path unsilence, else handle_fuota_completion
        bool queue_empty = false;
        {
            std::lock_guard<std::mutex> qlock(client.queue_mutex);
            queue_empty = client.RF_Meter_FUOTA.empty();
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
    // this->wait_after_flash(30, this->thread_run);
    this->target_node_mac_address();

    router_path_t target_route;
    this->get_target_node_route(ondemand_mac_addr, &target_route);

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
    this->get_target_node_route(ondemand_mac_addr, &target_route);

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
        // this->ondemand_fuota_update_status(FuotaProgStatus::ENDOF_IMAGE_TF, 1 /*in progress*/, this->current_active_request_id.load());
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
        // this->ondemand_fuota_update_status(FuotaProgStatus::ACTIVATE_IMAGE, 1 /*in progress*/, this->current_active_request_id.load());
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
        // this->ondemand_fuota_update_status(FuotaProgStatus::GET_ACTIVATE_STS, 1 /*in progress*/, this->current_active_request_id.load());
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
        // this->ondemand_fuota_update_status(FuotaProgStatus::READ_FW_TARGET_NODE, 1 /*in progress*/, this->current_active_request_id.load());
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
        switch (this->fuota_gateway_Unsilence_state)
        {
        case PATH_UNSILENCE_STATE::AT_FUOTA_DISABLE:
            this->frame_pmesh_ota_cmd_header(MESH_COMMISSION_PACKET_TYPE, fuota_disable_cmd, sizeof(fuota_disable_cmd));
            break;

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
FuotaTimeoutResult Fuota::decide_timeout_action()
{
    client.print_and_log("Function: %s \n", __FUNCTION__);
    // Debug: print alternate/route/use_alternate flags when making timeout decision
    {
        int route_hop = 0;
        router_path_t *route = (router_path_t *)this->current_fuota_route;
        if (route)
            route_hop = route->hop_count;
        client.print_and_log("(%s) -> [DEBUG decide_timeout] alternate_hop_count=%d use_alternate_fuota_route=%d current_route_hop_count=%d cntx.retry_count=%d\n", client.gateway_id, this->alternate_hop_count, this->use_alternate_fuota_route ? 1 : 0, route_hop, this->cntx.retry_count);
    }
    if (!cntx_active)
    {
        client.print_and_log("[FUOTA][FATAL] Retry context inactive — aborting\n");
        return FuotaTimeoutResult::TERMINATE;
    }

    // Increment the active retry counter for the currently selected route.
    // This avoids double-counting when the caller already logged/checked a retry
    // budget before invoking the timeout handler.
    bool on_primary_path = !this->use_alternate_fuota_route;
    int &active_retry_counter = on_primary_path ? cntx.retry_count : cntx.alternate_retry;
    int active_max_retries = on_primary_path ? cntx.max_retries : cntx.alternate_maxcnt;

    active_retry_counter++;
    if (active_retry_counter < active_max_retries)
    {
        client.print_and_log("(%s) -> [FUOTA] Retry %s route (%d/%d)\n", client.gateway_id,
                             on_primary_path ? "same" : "alternate",
                             active_retry_counter, active_max_retries);
        return FuotaTimeoutResult::RETRY_SAME_ROUTE;
    }

    // After 3 primary retries exhausted:
    // - If NO RESPONSE (timeout) → Disconnect gateway
    // - If INVALID RESPONSE → Try alternate paths (if available)
    //   - If alternate paths fail → handle_fuota_completion() for next request

    client.print_and_log("(%s) -> [FUOTA] Primary retries exhausted (%d/%d)\n", client.gateway_id, cntx.retry_count, cntx.max_retries);

    // Check if last failure was due to invalid response (vs timeout/no response)
    // If cntx stores whether it was a response validation error, use that
    // For now, assume that alternate paths should be attempted if available
    router_path_t *route = (router_path_t *)this->current_fuota_route;

    // Only attempt alternate paths if hop_count > 1 (multi-hop paths have alternates)
    // For hop_count == 0 (direct to gateway) or hop_count == 1 (single intermediate),
    // there's no meaningful alternate path, so skip to next request
    if (route && route->hop_count > 1 && this->alternate_hop_count > 0)
    {
        // Alternate path exists (either ready to send or already being retried)
        if (!this->use_alternate_fuota_route)
        {
            // First time attempting alternate - reset alternate retry counter and send
            client.print_and_log("(%s) -> Alternate path available (hop_count=%d) — will attempt retry via alternate path\n", client.gateway_id, route->hop_count);
            cntx.alternate_retry = 0; // Reset alternate retry counter for first alternate attempt
            return FuotaTimeoutResult::RETRY_ALTERNATE_ROUTE;
        }
        else
        {
            // Alternate is already being retried - check if we've exhausted alternate retries (0-3)
            if (cntx.alternate_retry < cntx.alternate_maxcnt)
            {
                // Still have alternate retries left
                this->advance_retry_counter(false);
                client.print_and_log("(%s) -> Alternate path retry ongoing (%d/%d) — continuing\n", client.gateway_id, cntx.alternate_retry, cntx.alternate_maxcnt);
                return FuotaTimeoutResult::RETRY_SAME_ROUTE; // Continue with alternate
            }
            else
            {
                // Alternate retries exhausted (3/3) - record AP failure and move to next request
                client.print_and_log("(%s) -> Alternate path retries exhausted (%d/%d) — marking AP failure and moving to next request\n", client.gateway_id, cntx.alternate_retry, cntx.alternate_maxcnt);
                this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 0 /*Failure*/, this->current_active_request_id.load());
                return FuotaTimeoutResult::NEXT_FROM_QUEUE;
            }
        }
    }

    // No alternate paths available, or hop_count <= 1 (single/direct path no meaningful alternates)
    // For invalid responses with no alternate path: process next request
    // For timeout/no response: disconnect only for direct gateway silence failure
    if ((route && route->hop_count == 0 /*|| this->alternate_hop_count == -1*/) && this->ondemand_fuota_state == FUOTA_STATE::GATEWAY_PATH_SILENCE)
    {
        client.print_and_log("(%s) -> Gateway silence failure after retries exceeded, will disconnect gateway\n", client.gateway_id);
        return FuotaTimeoutResult::DISCONNECT;
    }
    else if (route && route->hop_count <= 1)
    {
        client.print_and_log("(%s) -> Single/direct path (hop_count=%d) — no alternate route was attempted, moving to next request\n", client.gateway_id, route->hop_count);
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
    client.print_and_log("Function: %s\n", __FUNCTION__);

    if (!payload || payload_len == 0)
    {
        client.print_and_log("(%s) -> ERROR: Alternate retry with empty payload\n", client.gateway_id);
        return false;
    }

    this->ondemand_fuota_update_status(FuotaProgStatus::RETRY_VIA_AP, 1, this->current_active_request_id.load());

    router_path_t *route = (router_path_t *)this->current_fuota_route;

    /*---------------for gateway no alternate path--------*/
    if (route->hop_count == 0)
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
            this->stop_retry_context();
            this->handle_fuota_completion(); // Check queue for next request OR cleanup if empty
            return false;
        }
        return false;
    }

    // Do NOT attempt alternate routes for single-hop paths (hop_count == 1).
    // Alternates are only meaningful for multi-hop routes (hop_count > 1).
    if (route->hop_count == 1)
    {
        client.print_and_log("(%s) -> Primary route hop_count==1 — no alternate route meaningful, skipping alternates\n", client.gateway_id);
        this->waiting_for_response = false;
        client.print_and_log("(%s) -> Cleared waiting_for_response before completion handler (single-hop)\n", client.gateway_id);
        this->stop_retry_context();
        this->handle_fuota_completion();
        return false;
    }

    unsigned char last_router_mac[4];
    memcpy(last_router_mac, route->paths[route->hop_count - 1], 4);

    client.print_and_log("(%s) -> Last Router MAC = %02X%02X%02X%02X\n", client.gateway_id, last_router_mac[0], last_router_mac[1], last_router_mac[2], last_router_mac[3]);

    this->target_node_mac_address();

    // **STEP 1: Fetch alternate paths from DB if not already populated**
    // This is needed for on-demand FUOTA requests that don't have embedded alternates
    if (this->alternate_hop_count <= 0)
    {
        client.print_and_log("(%s) -> Attempting to fetch alternate paths from DB for on-demand FUOTA\n", client.gateway_id);
        char qbuf_local[1024] = {0};
        char target_mac_hex[17] = {0};
        snprintf(target_mac_hex, sizeof(target_mac_hex), "%02X%02X%02X%02X%02X%02X%02X%02X",
                 this->ondemand_mac_addr[0], this->ondemand_mac_addr[1], this->ondemand_mac_addr[2], this->ondemand_mac_addr[3],
                 this->ondemand_mac_addr[4], this->ondemand_mac_addr[5], this->ondemand_mac_addr[6], this->ondemand_mac_addr[7]);

        int rc = client.get_alternate_source_route_network_from_db(qbuf_local, (unsigned char *)client.gateway_id, (unsigned char *)target_mac_hex, this);
        if (rc == SUCCESS || rc == e_success_0 || rc == 0)
        {
            client.print_and_log("(%s) -> DB query succeeded for alternates\n", client.gateway_id);
            if (this->alternatepaths)
            {
                // Find alternate with same hop_count as primary route
                int primary_hop_count = route->hop_count;
                alternate_path_info *cur = this->alternatepaths.get();
                while (cur)
                {
                    if (cur->hop_count == primary_hop_count)
                    {
                        client.print_and_log("(%s) -> Found alternate with matching hop_count=%d\n", client.gateway_id, primary_hop_count);
                        // Copy selected alternate into alternate_path buffer
                        memset(this->alternate_path, 0, sizeof(this->alternate_path));
                        int bytes = std::min((int)cur->hop_count * 4, (int)sizeof(this->alternate_path));
                        memcpy(this->alternate_path, cur->route_path, bytes);
                        this->alternate_hop_count = cur->hop_count;
                        client.print_and_log("(%s) -> Populated alternate_path (hop_count=%d) from DB for retry\n", client.gateway_id, this->alternate_hop_count);

                        // Validate: ensure the alternate route's final hop matches the requested target node.
                        // If alternate's last hop does not match the target node, skip alternate retry.
                        if (this->alternate_hop_count > 0)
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
                                client.print_and_log("(%s) -> [ALT SKIP] Alternate path buffer corrupted (offset=%d) — skipping alternates\n", client.gateway_id, last_off);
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
            client.print_and_log("(%s) -> DB query failed or returned no alternates (rc=%d)\n", client.gateway_id, rc);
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
        client.print_and_log("(%s) -> Extracted inner payload (len=%d) for alternate-route retry\n", client.gateway_id, inner_len);
        // debug print bytes
        client.print_and_log("Inner payload bytes:");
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

        this->stop_retry_context();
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

    // If it's a known FUOTA/MESH packet and trailing status byte is a valid error code (0x00-0x0C),
    // strip that trailing status byte so retries don't resend the error code.//17012026
    if ((pkt_type == MESH_COMMISSION_PACKET_TYPE || pkt_type == FUOTA_DATA_QUERY) && inner_len > 0 && inner_payload[inner_len - 1] >= 0x00 && inner_payload[inner_len - 1] <= 0x0C)
    {
        client.print_and_log("(%s) -> Stripping trailing error/status byte (0x%02X) from inner payload before retry\n", client.gateway_id, inner_payload[inner_len - 1]);
        inner_len -= 1;
    }
    client.print_and_log("(%s) -> Final inner payload for alternate-route retry (len=%d):", client.gateway_id, inner_len);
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

    client.print_and_log("Prepared FUOTA alternate route retry (len=%d, alt_retry=%d)\n", length, cntx.alternate_retry);
    client.print_and_log("(%s) -> Alternate retry TX buffer (len=%d):", client.gateway_id, length);
    for (int i = 0; i < length; ++i)
        client.print_and_log(" %02X", this->client_tx_buffer[i]);
    client.print_and_log("\n");

    return true; // Alternate route preparation succeeded
}

void Fuota::prepare_same_route_retry()
{
    client.print_and_log("Function: %s \n", __FUNCTION__);
    // Retry counters are managed centrally by decide_timeout_action()

    // this->current_fuota_command = &this->client_tx_buffer[0];
    client.print_and_log("Before send Tx:");
    client.print_Tx_Rx("Before send Tx:");
    for (int i = 0; i < this->client_tx_buffer[1] + 1; i++)
    {
        client.print_and_log("%02X ", this->client_tx_buffer[i]);
        client.print_Tx_Rx("%02X ", this->client_tx_buffer[i]);
    }
    client.print_and_log("\n");
    client.print_Tx_Rx("\n");

    this->build_and_store_fuota_cmd();

    client.print_and_log("Retrying FUOTA on same route\n");
}

void Fuota::start_retry_context()
{
    cntx = Fuota_retry_contex{}; // value reset
    cntx_active = true;

    // Ensure alternate retry policy matches desired sequence: 3 primary retries after the
    // original send, then up to 3 alternate retries before moving on.
    cntx.retry_count = 0;
    cntx.max_retries = 3;
    cntx.alternate_maxcnt = 3;

    client.print_and_log("[FUOTA] Retry context initialized (primary max=%d alt=%d)\n", cntx.max_retries, cntx.alternate_maxcnt);
}

void Fuota::stop_retry_context()
{
    client.print_and_log("Function: %s \n", __FUNCTION__);
    // Reset all retry counters to initial state (0), not to max_retries
    cntx.retry_count = 0;
    cntx.alternate_retry = 0;
    cntx.alternate_route_retry = 0;
    cntx_active = false;
}

int Fuota::command_response_timeout_at_fuota()
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);
    cntx_active = true; // 13012026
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
            client.print_and_log("null this->current_fuota_command\n");
        }
        int length = this->client_tx_buffer[1] + 1;
        bool alt_prepared = this->prepare_alternate_route_retry(this->client_tx_buffer, length);

        if (!alt_prepared)
        {
            // Alternate retry preparation failed (no alternate found, etc.)
            // handle_fuota_completion() has already been called within prepare_alternate_route_retry()
            // Do NOT call build_and_store_fuota_cmd() again — return immediately
            client.print_and_log("[FUOTA] Alternate route preparation failed — completion handler already called\n");
            return SUCCESS;
        }

        this->build_and_store_fuota_cmd();
        return client.set_recv_timeout_for_client(12);
    }

    case FuotaTimeoutResult::NEXT_FROM_QUEUE:
    {
        client.print_and_log("[FUOTA] Retries exhausted — next queue entry\n");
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
            status_to_update = FuotaProgStatus::WAITING_OF_ACTIVATE_STS;
            break;
        case FUOTA_STATE::READ_AND_COMPARE_FW_VERSION:
            status_to_update = FuotaProgStatus::READ_FW_TARGET_NODE;
            break;
        case FUOTA_STATE::NETWORK_UNSILENCE:
        case FUOTA_STATE::TARGET_NODE_UNSILENCE:
        case FUOTA_STATE::GATEWAY_PATH_UNSILENCE:
            status_to_update = FuotaProgStatus::NETWORK_UNSILENCE;
            break;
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
        client.print_and_log("(%s) -> [FUOTA] Moving to next request in queue after retry exhaustion,current state: %d\n", client.gateway_id, static_cast<int>(this->ondemand_fuota_state));
        this->handle_fuota_completion();

        return SUCCESS;
    }

    case FuotaTimeoutResult::DISCONNECT:
    {
        client.print_and_log("[FUOTA] No response after primary retries — disconnecting gateway\n");
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3 /*further attempts*/, this->current_active_request_id.load());
        this->stop_retry_context();

        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

        client.gatewayStatus = Status::DISCONNECTED;
        client.print_and_log("(%s) -> [FUOTA] Gateway disconnected at state and no response (main retry exhaustion)\n", client.gateway_id);
        return e_failure;
    }

    case FuotaTimeoutResult::TERMINATE:
    default:
    {
        client.print_and_log("[FUOTA] Fatal timeout — aborting FUOTA\n");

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

            client.print_and_log("l_written ", l_written);
            client.print_and_log("this->current_fuotacommand[] ", sizeof(this->current_fuota_command), (unsigned char *)&this->current_fuota_command[0]);

            if (l_written == -1) // socket error
            {
                client.print_and_log("send() error: %s\n", strerror(errno));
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
            client.print_and_log("l_written %d\n", l_written);
            client.print_and_log("Tx Retry Command:");

            client.print_and_log("(%s) ->[%s.%03d] = ", client.gateway_id, txd_time, millisec);

            client.print_and_log("client.gateway_id ", client.gateway_id);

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
                client.print_and_log("Negative valueof l_len: ", client.gateway_id);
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

    // Check if gateway is disconnected and abort FUOTA if so
    if (client.gatewayStatus == Status::DISCONNECTED)
    {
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
            this->get_resumefuota_for_requestedfirmware_filepath(this->resumed_target_mac, this->firmware_path, client.request_id);

            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
        }
        else
        {
            client.print_and_log("(%s) -> [MQTT] FUOTArequest Interpreting\n", client.gateway_id);
            this->open_requested_firmware(this->get_app_base_path(), this->firmware_file, this->firmware_path);

            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
        }

        client.print_and_log("(%s) -> [FUOTA] File opened, state set to GATEWAY_PATH_SILENCE - continuing FSM\n", client.gateway_id);
        return this->cansend_fuota_next_command(); // Recursively process GATEWAY_PATH_SILENCE
    }
    break;

    case FUOTA_STATE::PARENT_READ_TARGET_NODE:
    {
        client.print_and_log("(%s) -> Parent Read Target Node State - Preparing FUOTA command\n", client.gateway_id);
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
        return prepare_parent_read_target_node_cmd();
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
            client.print_and_log("Gateway node list is empty,proceed with Gateway Only FUOTA\n");

            memcpy(&this->current_fuota_target_mac[4], this->dcu_short_addr, 4);
            for (int i = 0; i < 4; i++)
            {
                client.print_and_log("%02X ", this->current_fuota_target_mac[i]);
            }
            client.print_and_log("\n");
            // this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ; // skip silencing if no under nodes
            this->ondemand_fuota_state = FUOTA_STATE::PARENT_READ_TARGET_NODE; // skip silencing if no under nodes
            return this->prepare_parent_read_target_node_cmd();
        }
        return this->prepare_silence_the_entire_network_for_fuota();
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
            client.print_and_log("Gateway node list is empty, Move to gateway Path Un-silence Only\n");
            memcpy(&this->current_fuota_target_mac[4], this->dcu_short_addr, 4);
            for (int i = 0; i < 4; i++)
            {
                client.print_and_log("%02X ", this->current_fuota_target_mac[i]);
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
    };

    // --------------------------------------------------
    // 2. Snapshot queue sizes (diagnostic)
    // --------------------------------------------------
    size_t normal_q = 0, resume_q = 0;
    {
        std::lock_guard<std::mutex> qlock(client.queue_mutex);
        normal_q = client.RF_Meter_FUOTA.size();
        resume_q = client.RFMeterFUOTA.size();
    }

    client.print_and_log("(%s) -> NormalQ=%zu ResumeQ=%zu ResumeFlag=%d\n", client.gateway_id, normal_q, resume_q, resume_fuota_flag);

    // --------------------------------------------------
    // 3. Resume Queue Handling (Highest Priority)
    // --------------------------------------------------
    // 3.1 If resume flag is set, prioritize processing resume queue before normal queue. This ensures pending resume requests are handled promptly without being blocked by new normal requests 23022026.
    if (!client.RFMeterFUOTA.empty())
    {
        resume_fuota_flag = true;
    }
    else if (!client.RF_Meter_FUOTA.empty())
    {
        resume_fuota_flag = false;
    }

    if (resume_fuota_flag)
    {
        // if (!client.RFMeterFUOTA.empty())
        std::vector<uint8_t> cmd;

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
                cansend_fuota_next_command();
                return;
            }

            if (!client.RFMeterFUOTA.empty())
            {
                cmd = client.RFMeterFUOTA.front();
                client.RFMeterFUOTA.pop();
            }
        }

        if (cmd.empty())
            return;

        client.print_and_log("(%s) -> Processing RESUME request\n", client.gateway_id);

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
            cleanup_request_context(client.request_id);
            return;
        }

        // Resume always restart from silence
        ondemand_fuota_state = FUOTA_STATE::OPEN_FILE;
        resume_fuota_flag = false;

        cansend_fuota_next_command();
        return;
    }

    // --------------------------------------------------
    // 4. Normal Queue Empty → Cleanup
    // NormalQ=0 ResumeQ=1 ResumeFlag=0 means we are in a state where a resume request is pending but not yet processed (resume_fuota_flag should be true in this case). We should NOT proceed to cleanup until the resume request is processed. Only when both queues are empty and no resume is pending do we cleanup.
    // --------------------------------------------------
    if (normal_q == 0)
    {
        client.print_and_log("(%s) -> Normal queue empty → NETWORK_UNSILENCE\n", client.gateway_id);

        reset_retry_state();
        ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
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
        if (!client.RF_Meter_FUOTA.empty())
        {
            cmd = client.RF_Meter_FUOTA.front();
            client.RF_Meter_FUOTA.pop();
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
        cleanup_request_context(old_req);
        client.print_and_log("(%s) -> Cleaned old context REQ=%d\n", client.gateway_id, old_req);
    }
    client.print_and_log("(%s) -> Creating/switching context for new REQ=%d\n", client.gateway_id, client.request_id);
    FuotaRequestContext *ctx = create_request_context(client.request_id);
    if (!ctx || !switch_to_request(client.request_id))
    {
        client.print_and_log("(%s) -> Failed to switch to REQ=%d\n", client.gateway_id, client.request_id);
        cleanup_request_context(client.request_id);
        return;
    }
    client.print_and_log("(%s) -> Context created/switched for REQ=%d\n", client.gateway_id, client.request_id);
    ctx->request_id = client.request_id;
    ctx->firmware_file = this->firmware_file;
    ctx->fuota_state = FUOTA_STATE::OPEN_FILE;

    ondemand_fuota_state = FUOTA_STATE::OPEN_FILE;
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

bool Fuota::parse_and_update_fuota_request(const std::string &cmd)
{
    client.print_and_log("(%s) -> Function:%s\n", client.gateway_id, __FUNCTION__);

    std::vector<std::string> parts = client.split(cmd, ':');
    client.print_and_log("FUOTAcmd, parts=%zu, cmd=%s\n\n", parts.size(), cmd.c_str());

    if (parts.size() < 7)
    {
        client.print_and_log("[FUOTA ERROR] Invalid FUOTA cmd, parts=%zu, cmd=%s\n", parts.size(), cmd.c_str());
        return false;
    }

    try
    {
        client.request_id = std::stoi(parts[0]);
    }
    catch (const std::exception &e)
    {
        client.print_and_log("[FUOTA ERROR] Invalid request_id in FUOTA cmd: %s\n", parts[0].c_str());
        return false;
    }

    client.request_id = std::stoi(parts[0]);
    client.firmware_path = parts[5];
    client.firmware_filename = parts[6];

    /* 🔑 CRITICAL */
    this->firmware_file = client.firmware_filename;

    client.print_and_log("[FUOTA] Parsed REQ=%d ,route_from_post_dequeue=%d FWFILE=%s\n\n", client.request_id, route_from_post_dequeue, this->firmware_file.c_str());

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

    if (us != std::string::npos && dot != std::string::npos && dot > us)
    {
        std::string mac_str = this->firmware_file.substr(us + 1, dot - us - 1);
        if (mac_str.length() != 8)
        {
            client.print_and_log("ERROR: Invalid MAC length in filename: %s\n", mac_str.c_str());
            return false;
        }
        memset(requested_target_device, 0, 4);
        Utility::ascii_hex_to_bin(requested_target_device, mac_str.c_str(), mac_str.length());

        client.print_and_log("Requested Target MAC = %02X:%02X:%02X:%02X\n", requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
    }
    else
    {
        client.print_and_log("ERROR: Unable to extract target MAC from firmware filename\n");
        return false;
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
    if (use_alternate_fuota_route && this->alternate_hop_count > 0)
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

int Fuota::client_process_rf_fuota_data(unsigned char *data, int len)
{
    client.print_and_log("(%s) -> Function:%s, next state:%d\n", client.gateway_id, __FUNCTION__, this->ondemand_fuota_state);

    handle_meter_fuota_cancel(); // If a Meter FUOTA request comes in during RF FUOTA processing, we need to cancel the current RF FUOTA and handle the Meter FUOTA request instead. This is because the Meter FUOTA request takes precedence and may require different handling than the ongoing RF FUOTA process. By calling this function at the start of processing any RF FUOTA response, we ensure that if a Meter FUOTA request is pending, we can gracefully exit the current RF FUOTA flow and transition to handling the Meter FUOTA request without conflicts or resource contention between the two processes.

    if (client.Meter_Fuota_flag == 1)
    {
        client.print_and_log("(%s) -> During RF FUOTA , Meter Fuota request invoked\n", client.gateway_id);
        client.during_rfFuota_meterFuota_requestscancelled();
    }

    // **GUARD (13022026)**: Skip processing if FSM is in terminal/idle state
    // This prevents stale/delayed responses from earlier retries interfering with current state
    if (this->ondemand_fuota_state == FUOTA_STATE::IDLE ||
        this->ondemand_fuota_state == FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE)
    {
        client.print_and_log("(%s) -> [STALE RESPONSE] FSM in terminal state (%d), ignoring late response\n", client.gateway_id, (int)this->ondemand_fuota_state);
        return e_success_0; // Silently discard stale response
    }
    if (client.FUOTA_flag != 0)
    {
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
    }

    // ------------------------------------------------------------------
    // GENERIC COMMAND-IN-PROGRESS CHECK 110320226
    // If the last byte of the returned ANT response is 0x07 the device is
    // still working on the previous command.  The FSM should not advance or
    // count this as a failure; instead wait twelve seconds and retry the
    // same command from whatever state we're currently in.  This early
    // catch makes the behaviour consistent across *all* states.
    // ------------------------------------------------------------------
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
        bool is_valid_response = this->validate_fuota_response_from_target(data, len, COMMISSION_RESP_PACKET_TYPE);

        if (!is_valid_response)
        {
            client.print_and_log("(%s) -> [RETRY] Response from unexpected source, treating as invalid. Retry count: %d/%d\n", client.gateway_id, cntx.retry_count, cntx.max_retries);

            // Invalid response from wrong node - increment retry and trigger timeout handler
            this->waiting_for_response = false; // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
            // cntx.retry_count++; //30062026

            if (cntx.retry_count > cntx.max_retries)
            {
                client.print_and_log("(%s) -> [TIMEOUT] Primary path retries exhausted (%d/%d), will attempt alternate path\n", client.gateway_id, cntx.retry_count, cntx.max_retries);
                cntx.is_using_alternate = false; // Reset to try alternate
            }
            this->command_response_timeout_at_fuota();
        }

        // **Valid response - proceed with processing**
        this->fuota_resp_status = data[2];
        if (this->fuota_resp_status == COMMISSION_RESP_PACKET_TYPE)
        {
            this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 1, this->current_active_request_id.load());
            if (data[len - 1] == 0x00 && (data[len - 2] == 0x9B || data[len - 2] == 0x9D || data[len - 2] == 0x02 || data[len - 2] == 0x01))
            {
                client.print_and_log("(%s) -> ✓ Gateway Path Silence successful, CRC/Status OK, wait for 30sec...\n", client.gateway_id);
                client.insert_fuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)client.gateway_id, (unsigned char *)client.gateway_id, 1 /*gateway silenced*/, 0);

                // Reset retry counters on success
                cntx.retry_count = 0;
                cntx.alternate_retry = 0;
                use_alternate_fuota_route = false;

                // After flash exit wait for particular period of time then move forward
                this->wait_after_flash(30, this->thread_run);
                client.print_and_log("(%s) -> Moving to next state after successful gateway silence, hop_count = %d\n", client.gateway_id, client.hop_count);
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
                this->waiting_for_response = false;
            }
            else
            {
                // Status/CRC mismatch - go for retry
                client.print_and_log("(%s) -> [RETRY] Gateway Path Silence - Invalid CRC/Status byte (len=%d, [len-2]=0x%02X, [len-1]=0x%02X)\n", client.gateway_id, len, data[len - 2], data[len - 1]);
                // Insert failure status for gateway node
                client.insert_fuota_Unsilenced_meter_details_in_db((char *)client_query_buffer, (unsigned char *)client.gateway_id, (unsigned char *)client.gateway_id, 0 /*gateway silence failed*/, 0);
                this->waiting_for_response = false; // Reset flag before retry
                this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
                this->advance_retry_counter(true);
                this->command_response_timeout_at_fuota();
            }
        }
        else if (this->fuota_resp_status == FUOTA_RESP_PACKET_TYPE)
        {
            client.print_and_log("(%s) -> [RETRY] Unexpected response packet type as Fuota pkt type wait & retry: 0x%02X (expected 0x%02X)\n", client.gateway_id, this->fuota_resp_status, COMMISSION_RESP_PACKET_TYPE);
            this->wait_after_flash(12, this->thread_run);
            this->waiting_for_response = false; // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
            this->advance_retry_counter(true);
            this->command_response_timeout_at_fuota();
        }
        else
        {
            // Unexpected packet type - go for retry
            client.print_and_log("(%s) -> [RETRY] Unexpected response packet type: 0x%02X (expected 0x%02X)\n", client.gateway_id, this->fuota_resp_status, COMMISSION_RESP_PACKET_TYPE);
            this->waiting_for_response = false; // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
            this->advance_retry_counter(true);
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
            // Categorize the type of response failure (05052026)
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
                break;
            case ResponseFailureType::DELAYED_RESPONSE:
                failure_counter = &cntx.silence_response_state.delayed_response_count;
                failure_type_str = "DELAYED_RESPONSE";
                break;
            case ResponseFailureType::VALIDATION_FAILED:
                failure_counter = &cntx.silence_response_state.invalid_response_count;
                failure_type_str = "VALIDATION_FAILED";
                break;
            case ResponseFailureType::NO_RESPONSE:
                failure_counter = &cntx.silence_response_state.no_response_count;
                failure_type_str = "NO_RESPONSE";
                break;
            default:
                failure_counter = &cntx.silence_response_state.invalid_response_count;
                failure_type_str = "UNKNOWN";
            }

            if (failure_counter)
            {
                (*failure_counter)++;
                client.print_and_log("(%s) -> [RESPONSE_STATE] Type=%s Count=%d/%d (Route=%s)\n",
                                     client.gateway_id, failure_type_str, *failure_counter,
                                     cntx.silence_response_state.max_retries_per_state,
                                     on_primary_path ? "PRIMARY" : "ALTERNATE");
            }

            client.print_and_log("(%s) -> [RETRY] Target Node Silence - Response from unexpected source. Type=%s Retry: %d/%d (%s path)\n",
                                 client.gateway_id, failure_type_str, current_retry_count, max_retries,
                                 on_primary_path ? "PRIMARY" : "ALTERNATE");

            this->waiting_for_response = false; // Reset flag before retry
            this->ondemand_fuota_state = FUOTA_STATE::TARGET_NODE_SILENCE;

            if (current_retry_count < max_retries)
            {
                this->advance_retry_counter(on_primary_path);
                this->command_response_timeout_at_fuota();
            }
            else
            {
                if (on_primary_path && cntx.alternate_maxcnt > 0)
                {
                    client.print_and_log("(%s) -> [RETRY] Primary path exhausted, switching to ALTERNATE path for Target Node Silence\n", client.gateway_id);
                    this->use_alternate_fuota_route = true;
                    cntx.alternate_retry = 0;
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
                    this->handle_fuota_completion();
                    return e_success_0;
                }
            }
            return e_success_0;
        }

        // **Valid response - Success**
        client.print_and_log("(%s) -> ✓ Network Silence successful, checking parent read/write hop count\n", client.gateway_id);
        this->wait_after_flash(30, this->thread_run);

        // Reset retry counters on success
        cntx.retry_count = 0;
        cntx.alternate_retry = 0;
        this->fuota_retry_count = 0;
        use_alternate_fuota_route = false;
        this->waiting_for_response = false;

        this->ondemand_fuota_state = FUOTA_STATE::PARENT_READ_TARGET_NODE;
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
                this->handle_fuota_completion();
                return SUCCESS;
            }
            client.print_and_log("(%s) -> Parent Read Target Node response received. Reported hop count: %d, Payload command Type:%02X\n", client.gateway_id, rx_hop_count, cmd);

            if (rx_hop_count == local_route.route.hop_count && (cmd == 0x1F))
            {
                client.print_and_log("(%s) -> [✅PARENT VERIFY] Hop count matches (%d). Advancing to SECTOR_READ.\n", client.gateway_id, rx_hop_count);
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                cntx.alternate_retry = 0;
                use_alternate_fuota_route = false;
                this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                // CRITICAL: Must call cansend_fuota_next_command() to prepare and send sector read command
                return this->cansend_fuota_next_command();
            }

            client.print_and_log("(%s) -> [❌PARENT VERIFY] Hop count mismatch expected = %d rx = %d, switching to parent write\n", client.gateway_id, local_route.route.hop_count, rx_hop_count);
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
                this->handle_fuota_completion();
                return e_success_0;
            }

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
                client.print_and_log("(%s) -> [RETRY] %s path retries exhausted (%d/%d), attempting next action\n",
                                     client.gateway_id, on_primary_path ? "Primary" : "Alternate", current_retry_count, max_retries);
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
                    this->handle_fuota_completion(); // go for check queue if empty network unsilence
                    return e_success_0;
                }
                else
                {
                    client.print_and_log("(%s) -> [TERMINAL] Timeout decision: TERMINATE at SECTOR_READ\n", client.gateway_id);
                    this->ondemand_fuota_update_status(FuotaProgStatus::SECTOR_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->handle_fuota_completion();
                    return e_success_0;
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
            waiting_for_response = false;

            cntx.retry_count = 0;
            cntx.alternate_retry = 0;
            this->fuota_retry_count = 0;
            use_alternate_fuota_route = false;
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
                client.print_and_log("(%s) -> [RETRY] Retry firmware image sector count (Attempt %d/%d) on %s path\n", client.gateway_id, current_retry_count + 1, max_retries, on_primary_path ? "PRIMARY" : "ALTERNATE");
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
                    this->handle_fuota_completion(); // go for check queue if empty network unsilence
                    return e_success_0;
                }
                else
                {
                    client.print_and_log("(%s) -> [TERMINAL] Timeout decision: TERMINATE at FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);
                    this->ondemand_fuota_update_status(FuotaProgStatus::INTIMATE_FW_SIZE, 0 /*Failure*/, this->current_active_request_id.load());
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    this->handle_fuota_completion();
                    return e_success_0;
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
            this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER;
            // this->ondemand_fuota_state = FUOTA_STATE::NETWORK_UNSILENCE;
        }
        else
        {
            // go for retry
            if (cntx.retry_count < 2)
            {
                client.print_and_log("(%s) -> Retry count at erase flash: %d\n", client.gateway_id, cntx.retry_count);
                this->waiting_for_response = true;
                this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 1 /*success*/, this->current_active_request_id.load());
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
            }
            else
            {
                client.print_and_log("(%s) -> Max retry exceeded at erase flash,Moving to network unsilence\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::ERASEFLASH, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->handle_fuota_completion(); // go for check queue if empty network unsilence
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
            this->reset_crc(this->crc); // To reset the crc upon success
            this->ondemand_fuota_state = FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE;
        }
        else
        {
            client.print_and_log("(%s) -> Endof image Retry state\n", client.gateway_id);
            // go for retry
            if (cntx.retry_count < 2)
            {
                client.print_and_log("Retry count at endof page transfer: %d\n", cntx.retry_count);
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
                this->handle_fuota_completion(); // go for check queue if empty network unsilence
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
            this->reset_crc(this->crc); // To reset the crc upon success
            this->ondemand_fuota_state = FUOTA_STATE::ACTIVATE_NEW_FWIMAGE;
            // wait for 30sec
        }
        else
        {
            // go for retry with alternate path support
            if (cntx.retry_count < 2)
            {
                client.print_and_log("(%s) -> Retry of crc verify status\n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::VERIFYIMAGE, 1 /*success*/, this->current_active_request_id.load());
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                cntx.alternate_retry = 0;
                use_alternate_fuota_route = false;
                this->ondemand_fuota_state = FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE;
            }
            else
            {
                // ✅ CRC verify failed after primary retries - try alternate path or give up
                client.print_and_log("(%s) -> CRC verification failed \n", client.gateway_id);
                this->ondemand_fuota_update_status(FuotaProgStatus::VERIFYIMAGE, 0 /*Failure*/, this->current_active_request_id.load());
                this->reset_crc(this->crc);
                this->waiting_for_response = false;
                cntx.retry_count = 0;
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
            this->ondemand_fuota_state = FUOTA_STATE::SEND_ACTIVATE_CMD;
        }
        else
        {
            client.print_and_log("(%s) -> Retry of activate image status:%d\n", client.gateway_id, cntx.retry_count);

            // go for retry
            if (cntx.retry_count < 2)
            {
                client.print_and_log("Retry count at activate new firmware image: %d\n", cntx.retry_count);
                this->ondemand_fuota_update_status(FuotaProgStatus::WAITING_OF_ACTIVATE_STS, 1 /*success*/, this->current_active_request_id.load());
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::ACTIVATE_NEW_FWIMAGE;
            }
            else
            {
                client.print_and_log("Max retry exceeded at activate new firmware image,Moving to network unsilence\n");
                this->ondemand_fuota_update_status(FuotaProgStatus::WAITING_OF_ACTIVATE_STS, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->fuota_retry_count = 0;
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
            this->handle_fuota_completion();
        }
        else
        {
            // go for retry at activate image read state
            if (cntx.retry_count < 2)
            {
                client.print_and_log("Retry count at send activate command: %d\n", cntx.retry_count);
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
                client.print_and_log("Max retry exceeded at send activate command,Moving to network unsilence\n");
                this->ondemand_fuota_update_status(FuotaProgStatus::GET_ACTIVATE_STS, 0 /*Failure*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;
                this->fuota_retry_count = 0;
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
            this->handle_fuota_completion(); // check for queue if empty network unsilence else dequeue next request
        }
        else
        {
            // go for retry
            if (cntx.retry_count < 2)
            {
                client.print_and_log("Retry count at read and compare firmware version: %d\n", cntx.retry_count);
                this->waiting_for_response = true;
                this->advance_retry_counter(true);
                this->ondemand_fuota_state = FUOTA_STATE::READ_AND_COMPARE_FW_VERSION;
            }
            else
            {
                client.print_and_log("Max retry exceeded at read and compare firmware version,Moving to network unsilence\n");
                // Irrespective of the failure or success at firmware version comparision moving to network unsilence as the target node is already flashed with new firmware and to avoid bricking of device
                this->ondemand_fuota_update_status(FuotaProgStatus::FUOTA_SUCCESS, 2 /*success*/, this->current_active_request_id.load());
                this->waiting_for_response = false;
                cntx.retry_count = 0;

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
                                 client.gateway_id, data[2], COMMISSION_RESP_PACKET_TYPE, cntx.retry_count + 1, cntx.max_retries);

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
                client.print_and_log("(%s) -> [RETRY] Network Unsilence - Invalid CRC/Status: [len-2]=0x%02X, [len-1]=0x%02X. Attempt %d/%d\n", client.gateway_id, data[len - 2], data[len - 1], cntx.retry_count + 1, cntx.max_retries);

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
            client.print_and_log("(%s) -> [RETRY] Target Node Unsilence - Invalid CRC/Status: [len-2]=0x%02X, [len-1]=0x%02X. Attempt %d/%d\n",
                                 client.gateway_id, data[len - 2], data[len - 1], cntx.retry_count + 1, cntx.max_retries);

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
            client.print_and_log("(%s) -> [RETRY] Gateway Path Unsilence - Invalid packet type: 0x%02X, expected 0x%02X. Attempt %d/%d\n",
                                 client.gateway_id, data[2], COMMISSION_RESP_PACKET_TYPE, cntx.retry_count + 1, cntx.max_retries);

            // Invalid packet type - increment retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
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
                    client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate) at GATEWAY_PATH_UNSILENCE, checking queue\n", client.gateway_id);
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    // If this was a resume FUOTA flow, perform the resume rollback sequence
                    if (this->resume_fuota_flag || resume_post_initiation)
                    {
                        client.print_and_log("(%s) -> Resume FUOTA retries exhausted at GATEWAY_PATH_UNSILENCE, performing rollback after gateway reconnection\n", client.gateway_id);
                        resume_post_initiation = false;
                        this->resume_fuota_flag = false;
                        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

                        client.stateInfo.currentState = ClientCurrentState::IDLE;
                        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                        this->resume_rollback_fuota_after_gateway_reconnection();
                    }
                    else
                    {
                        client.print_and_log("(%s) -> Non-resume: all retries exhausted at GATEWAY_PATH_UNSILENCE, moving to ROLLBACK_TO_NORMAL_COMM_MODE\n", client.gateway_id);
                        this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
                    }
                    return e_success_0;
                }
            }
            this->command_response_timeout_at_fuota();
            return e_success_0;
        }

        // **Step 2: Validate CRC/Status bytes**
        if (data[len - 1] != 0x00 || (data[len - 2] != 0x9B && data[len - 2] != 0x9D && data[len - 2] != 0x02 && data[len - 2] != 0x01))
        {
            client.print_and_log("(%s) -> [RETRY] Gateway Path Unsilence - Invalid CRC/Status: [len-2]=0x%02X, [len-1]=0x%02X. Attempt %d/%d\n",
                                 client.gateway_id, data[len - 2], data[len - 1], cntx.retry_count + 1, cntx.max_retries);

            // CRC/Status mismatch - increment retry
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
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
                    client.print_and_log("(%s) -> [TERMINAL] All retries exhausted (primary + alternate) at GATEWAY_PATH_UNSILENCE, checking queue\n", client.gateway_id);
                    this->waiting_for_response = false;
                    this->stop_retry_context();
                    // If this was a resume FUOTA flow, perform the resume rollback sequence
                    if (this->resume_fuota_flag || resume_post_initiation)
                    {
                        client.print_and_log("(%s) -> Resume FUOTA retries exhausted at GATEWAY_PATH_UNSILENCE, performing rollback after gateway reconnection\n", client.gateway_id);
                        resume_post_initiation = false;
                        this->resume_fuota_flag = false;
                        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

                        client.stateInfo.currentState = ClientCurrentState::IDLE;
                        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
                        this->resume_rollback_fuota_after_gateway_reconnection();
                    }
                    else
                    {
                        client.print_and_log("(%s) -> Nonresume: all retries exhausted at GATEWAY_PATH_UNSILENCE, moving to ROLLBACK_TO_NORMAL_COMM_MODE\n", client.gateway_id);
                        this->ondemand_fuota_state = FUOTA_STATE::ROLLBACK_TO_NORMAL_COMM_MODE;
                    }
                    return e_success_0;
                }
            }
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

        // Check if this is a RESUME FUOTA flow or normal completion
        if (this->resume_fuota_flag || resume_post_initiation)
        {
            client.print_and_log("(%s) -> ✓ RESUME FUOTA completed at GATEWAY_PATH_UNSILENCE, executing post-resume rollback sequence\n", client.gateway_id);

            // Clear resume flags
            resume_post_initiation = false;
            this->resume_fuota_flag = false;

            client.stateInfo.currentState = ClientCurrentState::IDLE;
            client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;

            // Execute the resume rollback procedure
            this->resume_rollback_fuota_after_gateway_reconnection();
            client.print_and_log("(%s) -> ✓ Post-resume rollback sequence completed, client state reset to IDLE\n", client.gateway_id);
        }
        else
        {
            client.print_and_log("(%s) -> ✓ FUOTA DISABLE completed, clearing RF FUOTA FSM\n", client.gateway_id);

            // Normal completion path (no resume) - clear client state, FSM remains in GATEWAY_PATH_UNSILENCE
            // Next RF FUOTA request will transition through proper states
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
            if (!client.RFMeterFUOTA.empty())
            {
                client.print_and_log("(%s) -> [ROLLBACK] Resume FUOTA detected, dequeuing from RFMeterFUOTA queue\n", client.gateway_id);
                client.RFMeterFUOTA.pop();
            }
            // Clear resume flags
            this->resume_fuota_flag = false;
            resume_post_initiation = false;

            client.print_and_log("(%s) -> [ROLLBACK] Executing post-resume rollback sequence\n", client.gateway_id);
            this->resume_rollback_fuota_after_gateway_reconnection();
            return SUCCESS;
        }

        // ---------- STAGE 5: SESSION & STATE CLEANUP (normal flow) ----------
        client.FUOTA_flag = 0;
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

        // ---------- STAGE 6: CLIENT STATE RESET ----------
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
        client.print_and_log("[CRC] CRC16 table initialized\n");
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
        client.print_and_log("[CRC] Reusing cached CRC = 0x%04X\n", this->CRC);
        return;
    }

    /* ---------- VALIDATION ---------- */
    if (!this->fouta_read_fd || this->total_firmwaresize == 0)
    {
        client.print_and_log("[CRC][ERROR] Invalid file or size\n");
        return;
    }

    fseek(this->fouta_read_fd, 0, SEEK_SET);

    uint32_t remaining = this->total_firmwaresize;
    uint8_t buffer[this->sector_value];

    client.print_and_log("[CRC] Start FW size = %u sector = %u\n", remaining, this->sector_value);

    while (remaining > 0)
    {
        uint32_t chunk = (remaining > this->sector_value) ? this->sector_value : remaining;

        size_t readBytes = fread(buffer, 1, chunk, this->fouta_read_fd);

        if (readBytes == 0)
        {
            client.print_and_log("FW file pointer = %p\n", this->fouta_read_fd);
            client.print_and_log("[CRC][ERROR] fread failed: %s\n", strerror(errno));
            return;
        }

        crc = crc16_update(buffer, readBytes, crc);
        client.print_and_log("[CRC][DBG] chunk=%u crc=0x%04X\n", readBytes, crc);
        remaining -= readBytes;
    }

    /* ---------- STORE FOR RETRY / RESUME ---------- */
    this->CRC = crc;
    this->rf_fuota_crc_value = crc;
    this->rf_fuota_crc_calculated = true;

    client.print_and_log("[CRC][SUCCESS] RF FUOTA CRC = 0x%04X\n", this->CRC);
}

uint8_t Fuota::update_fuota_response_buff()
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);
    int index = 0;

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
    int index = 0;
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
    if (memcmp(this->fuota_rbuf, this->rf_fuota_expected_resp_header, this->response_length) == 0)
    {
        client.print_and_log("[RX] Response matched\n");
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
    }
    /* ================= READ FAILURE ================= */
    if (bytes_read <= 0)
    {
        client.print_and_log("(%s) -> Read Failed: %s\n", client.gateway_id, strerror(errno));
        client.print_Tx_Rx("(%s) -> Read Failed: %s\n", client.gateway_id, strerror(errno));
        // try alternate path
        this->fuota_imagetf_retry_count++;
        this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());

        return (this->fuota_imagetf_retry_count >= this->MAX_FUOTA_RETRIES) ? FuotaStatus::FUOTA_ABORT : FuotaStatus::FUOTA_RETRY;
    }

    /* ================= ERROR CLASSIFICATION ================= */
    // response_length to be used instead of no_of_bytes_read_serial
    bool timeout = (this->fuota_rbuf[2] == 0x09 && this->fuota_rbuf[this->no_of_bytes_read_serial - 1] == 0x06);

    bool cmd_progress = (this->fuota_rbuf[2] == 0x09 && this->fuota_rbuf[this->no_of_bytes_read_serial - 1] == 0x07);

    bool subpage_mismatch = (this->fuota_rbuf[2] == 0x0A && this->fuota_rbuf[this->no_of_bytes_read_serial - 2] == 0x02);

    bool page_mismatch = (this->fuota_rbuf[2] == 0x0A && this->fuota_rbuf[this->no_of_bytes_read_serial - 2] == 0x03);

    // Temporary storage failure is a special case that can occur due to transient issues with the device's storage subsystem so, retry the same page/subpage without classifying it as a mismatch. This is identified by a specific error code in the response (0x04) while the command indicates a storage issue (0x0A) on 24032026
    bool temporary_storage_failure = (this->fuota_rbuf[2] == 0x0A && (this->fuota_rbuf[this->no_of_bytes_read_serial - 2] == 0x04 || this->fuota_rbuf[this->no_of_bytes_read_serial - 2] == 0x05));

    /* ================= JUMP CASES (NO RETRY COUNT) ================= */
    client.print_and_log("(%s) -> FUOTA Response Error Classification: timeout=%d, cmd_progress=%d, page_mismatch=%d, subpage_mismatch=%d, temporary_storage_failure=%d\n", client.gateway_id, timeout, cmd_progress, page_mismatch, subpage_mismatch, temporary_storage_failure);

    client.print_Tx_Rx("(%s) -> FUOTA Response Error Classification: timeout=%d, cmd_progress=%d, page_mismatch=%d, subpage_mismatch=%d, temporary_storage_failure=%d\n", client.gateway_id, timeout, cmd_progress, page_mismatch, subpage_mismatch, temporary_storage_failure);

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

        if (this->lastsector_page_mismatch_count >= MAX_LASTSECTOR_MISMATCHES)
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

        if (this->lastsector_page_mismatch_count >= MAX_LASTSECTOR_MISMATCHES)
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

            bool alternate_prepared = this->prepare_alternate_sameroute_retry(&this->image_tf_command[BASE_HDR_LEN], this->image_tf_command[BASE_HDR_LEN + 1]);
            if (!alternate_prepared)
            {
                // No alternate available (router_count <= 1, no DB matches, etc)
                // Abort image transfer and move to next request
                client.print_and_log("(%s) -> Alternate sameroute unavailable for image transfer → FUOTA ABORT\n", client.gateway_id);
                this->waiting_for_response = false;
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

    /* ---------- BUILD RX HEADER TEMPLATE ---------- */
    this->FUOTA_Resp_Header_Len = update_fuota_response_buff();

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
                this->handle_fuota_completion();
                return e_success_1;
            }

            if (decision == FuotaStatus::FUOTA_ABORT)
            {
                client.print_and_log("(%s) -> [ABORT] FUOTA_ABORT detected, clearing waiting_for_response\n", client.gateway_id);

                // **CRITICAL**: Clear waiting_for_response before calling handle_fuota_completion()
                this->waiting_for_response = false; // 30052026

                this->ondemand_fuota_update_status(FuotaProgStatus::IMAGE_TRANSFER, 0, this->current_active_request_id.load());
                client.print_and_log("(%s) -> [ABORT] Invoking handle_fuota_completion() to dequeue next request\n", client.gateway_id);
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
                // this->ondemand_fuota_update_status(FuotaProgStatus::GATEWAY_DISCONNECTED, 3, this->current_active_request_id.load());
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
                    if (client.RF_Meter_FUOTA.empty())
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

    client.print_and_log("\n========== FUOTA IMAGE UPLOAD COMPLETED ==========\n");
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
    client.print_and_log("Function: %s\n", __FUNCTION__);
    uint16_t idx = 0;
    if (exp == nullptr)
    {
        client.print_and_log("rf_fuota_expected_resp_header null\n");
    }
    if (base_hdr_len > 0)
    {
        client.print_and_log("base_hdr_len not null\n");
    }
    client.print_and_log("received P:%d, SP:%d, LP:%d\n", page, subpage, last_subpage);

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
    client.print_and_log("Function: %s\n", __FUNCTION__);
    // Create temporary Fuota to getr DB API
    Fuota *pan_list_ptr = this;
    if (!pan_list_ptr)
    {
        client.print_and_log("fetch_and_copy_meter_list_from_db: new Fuota failed\n");
        return false;
    }

    // call existing DB function that populates pan_list_ptr->gate_node->meter_list
    if (client.get_the_gateway_undernodes_details_for_fuota((char *)client_query_buffer, (unsigned char *)client.gateway_id, pan_list_ptr) != e_success_0)
    {
        client.print_and_log("DB call failed inside fetch_and_copy_meter_list_from_db\n");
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
        client.print_and_log("No meter list returned by DB for DCU: %s\n", client.gateway_id);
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

    client.print_and_log("Fetched and copied %zu meter entries from DB\n", out_meters.size());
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
    client.print_and_log("Function: %s\n", __FUNCTION__);
    this->gateway_route_info = new std::vector<route_entry *>();
    if (!this->gateway_route_info)
    {
        client.print_and_log("Failed to allocate gateway_route_info vector\n");
        return false;
    }

    for (const auto &m : meters)
    {
        route_entry *entry = new (std::nothrow) route_entry();
        if (!entry)
        {
            client.print_and_log("Failed to allocate route_entry for meter\n");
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
    client.print_and_log("Function: %s\n", __FUNCTION__);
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
        return;
    }

    memset(out_route, 0, sizeof(router_path_t));

    // Try to get the correct route from database for the actual target node
    if (this->gateway_route_info && !this->gateway_route_info->empty())
    {
        for (auto &entry : *(this->gateway_route_info))
        {
            if (memcmp(entry->target_mac, target_mac, 8) == 0)
            {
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

bool Fuota::compute_router_path(unsigned char *target_mac, router_path_t *out_path)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    // out_path->hop_count = 0;//commented on 30122025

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
    else if (((router_path_t *)this->current_fuota_route)->hop_count > 1 && this->alternate_hop_count > 0)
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
    client.print_and_log("On-demand FUOTA TargetMAC For Silence: %s\n", readable_mac.c_str());

    // 1) Fetch and copy meters from DB
    std::vector<meter_vital_info> meters;
    if (!this->fetch_and_copy_meter_list_from_db(meters))
    {
        client.print_and_log("Failed to fetch meter list from DB\n");
        return e_failure;
    }
    if (meters.empty())
    {
        client.print_and_log("PAN not found or meter list is empty for DCU: %s\n", client.gateway_id);
        return e_failure;
    }

    // 2) Build gateway route info (allocates this->gateway_route_info)
    if (!this->build_gateway_route_info_from_meters(meters))
    {
        client.print_and_log("Failed to build gateway_route_info\n");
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
            client.print_and_log("Leaf FUOTA enable failed for %s (will continue with next leaf)\n", Utility::mac_to_string(leaf.meter_mac_address).c_str());
        }
    }
    client.print_and_log("\n(%s) = RF FUOTA enable sequence (refactored) completed successfully\n", client.gateway_id);

    // 6) After finishing leaf enabling, prepare to transfer image to on-demand node
    client.print_and_log("\n Starting FUOTA imagetransfer state of on-demand node: %s\n", readable_mac.c_str());
    this->ondemand_fuota_state = FUOTA_STATE::PARENT_READ_TARGET_NODE;
    int retval = this->cansend_fuota_next_command(); // added on 05012026 for immediate start
    if (retval == -1)
    {
        client.print_and_log("Failed to start FUOTA image transfer for on-demand node: %s\n", readable_mac.c_str());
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
        client.print_and_log("perform_fuotasequence_with_paths: invalid arguments\n");
        return e_failure;
    }

    client.print_and_log("Starting FUOTA sequence (primary path) for %s\n", Utility::mac_to_string(target_mac).c_str());

    // 1) Build primary route and attempt
    if (this->build_primary_route(target_mac))
    {
        int rc = this->execute_fuotasequence_to_silence_network();
        if (rc == e_success_1)
        {
            client.print_and_log("FUOTA succeeded on PRIMARY path for %s\n", Utility::mac_to_string(target_mac).c_str());
            return e_success_1;
        }
        else
        {
            client.print_and_log("PRIMARY path attempt failed for %s (rc = %d)\n", Utility::mac_to_string(target_mac).c_str(), rc);
        }
    }
    else
    {
        client.print_and_log("Failed to build PRIMARY route for %s\n", Utility::mac_to_string(target_mac).c_str());
    }

    // 2) Try alternate path(s) of same hopcount fetched from DB
    client.print_and_log("Attempting ALTERNATE routes for %s\n", Utility::mac_to_string(target_mac).c_str());
    if (this->build_alternate_route(target_mac))
    {
        int rc_alt = this->execute_fuotasequence_to_silence_network();
        if (rc_alt == e_success_1)
        {
            client.print_and_log("FUOTA succeeded on ALTERNATE path for %s\n", Utility::mac_to_string(target_mac).c_str());
            return e_success_1;
        }
        else
        {
            client.print_and_log("ALTERNATE path attempt failed for %s (rc = %d)\n", Utility::mac_to_string(target_mac).c_str(), rc_alt);
        }
    }
    else
    {
        client.print_and_log("No ALTERNATE routes found for %s\n", Utility::mac_to_string(target_mac).c_str());
    }

    client.print_and_log("FUOTA failed on both PRIMARY and ALTERNATE paths for %s\n", Utility::mac_to_string(target_mac).c_str());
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
        client.print_and_log("DB call failed!\n");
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
        client.print_and_log("build_primaryroute: computerouter_path failed for %s\n", Utility::mac_to_string(target_mac).c_str());
        return false;
    }

    // copy target mac to current target
    memcpy(this->current_fuota_target_mac, target_mac, 8);

    client.print_and_log("build_primaryroute: primary route built for %s\n", Utility::mac_to_string(target_mac).c_str());
    return true;
}

// ---------- build_alternateroute ----------
bool Fuota::build_alternate_route(unsigned char *target_mac)
{
    client.print_and_log("(%s) -> Function: %s\n", client.gateway_id, __FUNCTION__);

    if (!target_mac)
    {
        client.print_and_log("target_mac is NULL!");
        return false;
    }

    // char qbuf[1024] = {0};
    Fuota *pan_list_ptr = this;
    if (!pan_list_ptr)
    {
        client.print_and_log("Failed to allocate pmesh_pan!\n");
        return false;
    }
    client.print_and_log("Alternate hop count = %d and respected\n", this->alternate_hop_count);
    // Instead of DB, use the alternate path from the request
    if (this->alternate_hop_count > 1)
    {
        // Insert the alternate path
        this->insert_alternate_path(target_mac, this->alternate_path, this->alternate_hop_count);
    }
    else
    {
        client.print_and_log("No alternate path from request!\n");
        return false;
    }

    if (!this->alternatepaths)
    {
        client.print_and_log("No alternate paths found!\n");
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
                client.print_and_log("Checking entry for target_mac %s\n", Utility::mac_to_string(entry->target_mac).c_str());
                client.print_and_log("requested targetmac %s\n", Utility::mac_to_string(target_mac).c_str());

                if (memcmp(entry->target_mac, target_mac, 8) == 0)
                {
                    primary_hop_count = entry->hop_count;
                    break;
                }
            }
        }
        client.print_and_log("Primary hop_count = %d\n", primary_hop_count);

        // -----------------------------
        // Step 3: Select alternate path
        // -----------------------------
        alternate_path_info *cur = pan_list_ptr->alternatepaths.get();
        alternate_path_info *chosen = nullptr;

        while (cur)
        {
            client.print_and_log("Checking alternate path with hop_count = %d\n", (int)cur->hop_count);
            if ((int)cur->hop_count == primary_hop_count)
            {
                chosen = cur;
                break;
            }
            cur = cur->next.get();
        }

        // If none matched hop_count → pick first one
        if (!chosen)
            chosen = pan_list_ptr->alternatepaths.get();

        if (!chosen)
        {
            client.print_and_log("ERROR: No valid alternate path chosen!\n");
            // delete pan_list_ptr;
            return false;
        }

        // **CRITICAL VALIDATION**: Ensure the alternate path's final hop matches the target node address
        // Extract target node address (last 4 bytes of target_mac)
        uint8_t target_node_addr[4];
        memcpy(target_node_addr, &target_mac[4], 4);

        // Extract the last hop of the chosen alternate path
        uint8_t alt_last_hop[4] = {0};
        if (chosen->hop_count > 1)
        {
            client.print_and_log("checking the alternate path of hop_count = %d\n", (int)chosen->hop_count);
            int last_off = (chosen->hop_count - 1) * 4;
            if (last_off + 4 <= (int)sizeof(chosen->route_path))
            {
                memcpy(alt_last_hop, &chosen->route_path[last_off], 4);
            }
        }

        // Validate: alternate's final hop must match target node address
        if (memcmp(alt_last_hop, target_node_addr, 4) != 0)
        {
            client.print_and_log("(%s) -> [ALTERNATE VALIDATION FAILED] Selected alternate path final hop (%02X%02X%02X%02X) does not match target node (%02X%02X%02X%02X). Rejecting alternate retry.\n", client.gateway_id, alt_last_hop[0], alt_last_hop[1], alt_last_hop[2], alt_last_hop[3], target_node_addr[0], target_node_addr[1], target_node_addr[2], target_node_addr[3]);
            return false;
        }

        client.print_and_log("(%s) -> [ALTERNATE VALIDATION PASSED] Alternate path final hop (%02X%02X%02X%02X) matches target node. Proceeding with alternate retry.\n", client.gateway_id, alt_last_hop[0], alt_last_hop[1], alt_last_hop[2], alt_last_hop[3]);

        // -----------------------------
        // Step 4: Copy selected alternate path into current_fuota_route
        // -----------------------------
        router_path_t *dst = (router_path_t *)this->current_fuota_route;
        memset(dst, 0, sizeof(router_path_t));

        size_t bytes_to_copy = chosen->hop_count * 4;
        if (bytes_to_copy > sizeof(dst->paths))
            bytes_to_copy = sizeof(dst->paths);

        memcpy(dst->paths, chosen->route_path, bytes_to_copy);

        dst->hop_count = chosen->hop_count;

        memcpy(this->current_fuota_target_mac, chosen->meter_mac_address, 8);

        // -----------------------------
        // Step 5: Debug print selected route
        // -----------------------------
        client.print_and_log("Chosen alternate path (hop_count = %d): ", (int)dst->hop_count);
        for (int i = 0; i < dst->hop_count; i++)
        {
            client.print_and_log("[%02X%02X%02X%02X] ", dst->paths[i][0], dst->paths[i][1], dst->paths[i][2], dst->paths[i][3]);
        }
        client.print_and_log("\n");

        // delete pan_list_ptr;
        return true;
    }
}

int Fuota::write_fuota_sequnce_of_commands()
{
    client.print_and_log("Writing FUOTA Sequence of command to Silence Network client socket\n");

    memcpy(this->nodeinfo_tx, this->client_tx_buffer, this->client_tx_buffer[1] + 1);
    ssize_t sent = client.write_to_client(this->nodeinfo_tx, this->nodeinfo_tx[1] + 1);
    if (sent < 0)
    {
        client.print_and_log("Error sending FUOTA command: %s\n", strerror(errno));
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);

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
        client.print_and_log("this->current_fuota_command null\n");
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
                client.print_and_log("Tx:(%s -> %s) -> (Attempt %d/%d)\n", client.gateway_id, start_time.c_str(), poll_timeout_count, RFMAX_RETRIES);
                client.print_Tx_Rx("(%s) -> Resent command after polltimeout: ", client.gateway_id);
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
                this->last_wait_result = WaitForSocketResult::WSR_POLL_TIMEOUT;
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
                client.print_and_log("Peer closed socket\n");
            else
                client.print_and_log("recv error: %s\n", strerror(errno));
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
        client.print_and_log("recvbuf size: %zu\n", recvbuf.size());

        // Attempt to parse one or more frames. Protocol: total_length = recvbuf[1] + 1
        while (recvbuf.size() >= 2)
        {
            std::string start_time;
            client.client_get_time(start_time, 1);

            size_t frame_len = static_cast<size_t>(recvbuf[1]) + 1;
            client.print_and_log("Rx received silenced frame_len: %zu\n", frame_len);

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
                            this->last_wait_result = WaitForSocketResult::WSR_SUCCESS;
                            return true;
                        }
                        else if (last_byte == 0x00 && (resp_opcode == 0x02 || resp_opcode == 0x01) && (serialcmdopcode == 0x01 || serialcmdopcode == 0x02))
                        {
                            client.print_and_log("(%s) -> ✓ [SUCCESS] Valid response with matching serial opcode (0x%02X)\n", client.gateway_id, serialcmdopcode);
                            recvbuf.erase(recvbuf.begin(), recvbuf.begin() + frame_len);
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
        client.print_and_log("(%s) -> [TIMEOUT] Max poll timeout retries reached in wait_socket_response() - resetting waiting_for_response flag\n", client.gateway_id);
    }
    else if (device_timeout_count >= RFMAX_RETRIES)
    {
        client.print_and_log("(%s) -> [TIMEOUT] Max device timeout retries reached in wait_socket_response() - resetting waiting_for_response flag\n", client.gateway_id);
    }
    else if (inprogress_count >= RFMAX_RETRIES)
    {
        client.print_and_log("(%s) -> [TIMEOUT] Max in-progress retries reached in wait_socket_response() - resetting waiting_for_response flag\n", client.gateway_id);
    }
    else if (invalid_response_count >= RFMAX_RETRIES)
    {
        client.print_and_log("(%s) -> [TIMEOUT] Max invalid-response retries reached in wait_socket_response() - resetting waiting_for_response flag\n", client.gateway_id);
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

    /* 6) Next: unsilence on-demand node only if enabled */
    if (enable_targetnode_unsilence != 1)
    {
        client.print_and_log("\nProceeding to FUOTA DISABLE for ON-DEMAND node: %s\n", readable_mac.c_str());

        this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_UNSILENCE;
        cansend_fuota_next_command();
    }
    else
    {
        client.print_and_log("\nOn-demand node unsilence skipped (flag disabled)\n");
    }

    client.print_and_log("\n(%s) -> RF FUOTA disable leaf sequence completed.\n", client.gateway_id);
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
    // 1️⃣ Lock if already success
    // =====================================================
    if (prev_status == FuotaProgStatus::FUOTA_SUCCESS)
    {
        client.print_and_log("(%s) Already in FUOTA_SUCCESS. Ignoring update.\n", client.gateway_id);
        return e_success_0;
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

    // 24032026 If entering alternate retry (status 22) and there is a valid previous status, update previous status with error_code=0
    if (request_status == FuotaProgStatus::RETRY_VIA_AP && prev_status > 0)
    {
        client.print_and_log("(%s) Entering RETRY_VIA_AP with valid previous status. Updating previous status %d with error_code=0\n", client.gateway_id, prev_status);
        bzero(this->client_query_buffer, sizeof this->client_query_buffer);
        client.update_ondemand_RF_Fuota_upload_status((char *)this->client_query_buffer, ondemand_request_id, prev_status, 0);
        client.print_and_log("(%s) Updated previous status %d with error_code=0 for ReqID=%d\n", client.gateway_id, prev_status, ondemand_request_id);
    }

    if (!(request_status == FuotaProgStatus::RETRY_VIA_AP && error_code == 1))
    {
        bzero(this->client_query_buffer, sizeof this->client_query_buffer);
        client.print_and_log("(%s) Updating current status %d with error_code=%d for ReqID=%d\n", client.gateway_id, request_status, error_code, ondemand_request_id);
        client.update_ondemand_RF_Fuota_upload_status((char *)this->client_query_buffer, ondemand_request_id, request_status, error_code);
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

    // Prefer the provided target_mac parameter (already parsed by caller)
    if (target_mac != nullptr)
    {
        // Convert binary MAC to hex string without colons (e.g. 3CC1F601A3535588)
        std::string mac_hex = Utility::mac_to_string_nocolon(target_mac);
        strncpy(reinterpret_cast<char *>(this->resumed_target_mac), mac_hex.c_str(), mac_hex.length());
        this->resumed_target_mac[mac_hex.length()] = '\0';
    }
    else
    {
        // Fallback: robust extraction from resume_file_name (handle full paths)
        std::string base = this->resume_file_name;
        size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos)
            base = base.substr(slash + 1); // basename

        // Look for 8 or 16 hex-char sequence (common filename encodings)
        std::string mac_candidate;
        for (size_t i = 0; i + 8 <= base.length(); ++i)
        {
            bool ok8 = true;
            for (size_t j = 0; j < 8; ++j)
            {
                char c = base[i + j];
                if (!isxdigit((unsigned char)c))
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

        if (mac_candidate.empty())
        {
            client.print_and_log("(%s) -> [ERROR] Unable to extract target MAC from resume filename: %s\n", client.gateway_id, this->resume_file_name.c_str());
            this->ondemand_fuota_update_status(FuotaProgStatus::RESUME_REQUEST_FAILED, 0, this->current_active_request_id.load());
            this->resume_fuota_flag = false;
            client.FUOTA_flag = 0;
            return e_success_0;
        }

        strncpy(reinterpret_cast<char *>(this->resumed_target_mac), mac_candidate.c_str(), mac_candidate.length());
        this->resumed_target_mac[mac_candidate.length()] = '\0';
    }

    client.print_and_log(" (%s) Trigger FUOTA → MAC = %s req_id = %d\n ", client.gateway_id, this->resumed_target_mac, req_id);

    this->resume_fuota_flag = true;
    int ret = this->get_resumefuota_for_requestedfirmware_filepath(this->resumed_target_mac, this->resume_fwpath, req_id);
    if (ret == e_success_0)
    {
        // Set FSM entry state for resume processing
        // DO NOT call cansend_fuota_next_command() here during init_connection()
        // to avoid blocking the gateway thread
        client.print_and_log("(%s) -> resume fetch succeeded, FUOTA FSM ready (state GATEWAY_PATH_SILENCE)\n", client.gateway_id);
        client.print_and_log("(%s) -> ⚠️  Resume FUOTA will be processed when process_ondemand_request() is called\n", client.gateway_id);
        this->ondemand_fuota_update_status(FuotaProgStatus::NETWORK_SILENCE, 1 /*initial*/, this->current_active_request_id.load());
        client.FUOTA_flag = 1; // Flag for processing by process_fuota_queue()

        /*...................commented on 23032026............*/
        // this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;
        // int retValue = this->cansend_fuota_next_command(); // 26022026
        // if (retValue != e_success_1)
        // {
        //     client.print_and_log("(%s) -> cansend_fuota_next_command() returned %d\n", client.gateway_id, retValue);
        // }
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
        client.stateInfo.currentState = ClientCurrentState::IDLE;
        client.stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
        client.update_fuota_upload_sync_status((char *)this->client_query_buffer, (unsigned char *)client.gateway_id);
        resume_rollback_fuota_after_gateway_reconnection();
    }
    return e_success_0;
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

    client.print_and_log("[RESUME] Firmware Path from DB: %s\n", fw_path.c_str());
    client.print_and_log("[RESUME] Firmware File from DB: %s\n", this->resume_file_name.c_str());

    std::string file_name = this->resume_file_name; // from DB
    if (file_name.empty())
    {
        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_SIZE_NULL, 0 /*success*/, reqid);
        client.print_and_log("[RESUME] No filename returned from DB!%s\n", client.gateway_id);
        this->waiting_for_response = false;
        this->handle_fuota_completion();
        return e_failure;
    }

    // Build DCU FUOTA folder path
    std::string base_dir = this->get_app_base_path();
    this->dcu_folder = base_dir + "/FUOTA/RF/" + client.gateway_id;
    client.print_and_log("Resume FUOTA folder: %s\n", this->dcu_folder.c_str());

    this->firmware_path.clear();
    // Build full firmware path
    this->firmware_path = this->dcu_folder + "/" + file_name;
    client.print_and_log("Full firmware file path: %s\n", this->firmware_path.c_str());

    // Validate existence
    if (!fs::exists(this->firmware_path))
    {
        client.print_and_log("[RESUME -> ERROR] Firmware not found: %s\n", this->firmware_path.c_str());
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

    // Extract target MAC from firmware filename
    size_t us = this->firmware_file.find_last_of('_');
    size_t dot = this->firmware_file.find_last_of('.');
    if (us != std::string::npos && dot != std::string::npos && dot > us)
    {
        std::string mac_str = this->firmware_file.substr(us + 1, dot - us - 1);
        if (mac_str.length() == 8)
        {
            memset(requested_target_device, 0, 4);
            Utility::ascii_hex_to_bin(requested_target_device, mac_str.c_str(), mac_str.length());
            client.print_and_log("Resume Requested TargetMAC = %02X:%02X:%02X:%02X\n", requested_target_device[0], requested_target_device[1], requested_target_device[2], requested_target_device[3]);
        }
        else
        {
            client.print_and_log("ERROR: Invalid MAC length in resume firmware filename: %s\n", mac_str.c_str());
        }
    }
    else
    {
        client.print_and_log("ERROR[RESUME]: Unable to extract target MAC from resume firmware filename\n");
    }

    // Close previous file if any
    if (this->fouta_read_fd != nullptr)
    {
        fclose(this->fouta_read_fd);
        this->fouta_read_fd = nullptr;
    }

    // Open BIN file
    client.print_and_log("Opening firmware file for RESUME FUOTA: %s\n", this->firmware_path.c_str());
    this->fouta_read_fd = fopen(this->firmware_path.c_str(), "rb");
    if (!this->fouta_read_fd)
    {
        client.print_and_log("[RESUME -> FUOTA] Failed to open file:%d\n", strerror(errno));
        this->ondemand_fuota_update_status(FuotaProgStatus::FILE_OPEN_FAILED, 0 /*failure*/, reqid);
        return e_failure;
    }
    else
    {
        client.print_and_log("Firmware file opened successfully for RESUME FUOTA\n");
        this->set_latest_firmware_path(this->firmware_path);
        this->total_firmwaresize = this->get_fw_size(this->firmware_path);

        client.print_and_log("Resume FUOTA %s → File Ready: %d bytes\n ", this->firmware_path.c_str(), this->total_firmwaresize);
        if (client.FUOTA_flag == 0)
        {
            client.FUOTA_flag = 1;
        }
        ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE;

        size_t retValue = this->cansend_fuota_next_command();
        if (retValue != e_success_1)
        {
            client.print_and_log("(%s) -> cansend_fuota_next_command() returned %d\n", client.gateway_id, retValue);
        }
    }
    return e_success_0;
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

    int rc = client.get_alternate_source_route_network_from_db(qbuf, (unsigned char *)client.gateway_id, (unsigned char *)target_mac_hex, this);

    if (rc != SUCCESS && rc != e_success_0 && rc != 0)
    {
        client.print_and_log("(%s) -> ERROR: get_alternate_source_route_network_from_db returned %d\n", client.gateway_id, rc);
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

    while (cur)
    {
        if (cur->hop_count == router_count)
        {
            chosen = cur;
            break;
        }
        cur = cur->next.get();
    }

    if (!chosen)
    {
        client.print_and_log("(%s) -> No alternate path with hop_count=%d\n", client.gateway_id, router_count);
        return false;
    }

    /* Copy chosen route */
    router_path_t *dst = (router_path_t *)this->current_fuota_route;
    memset(dst, 0, sizeof(router_path_t));

    memcpy(dst->paths, chosen->route_path, chosen->hop_count * 4);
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
                break;
            }
            else
            {
                client.print_and_log("(%s) -> wait_for_socket_response failed with result %d\n", client.gateway_id, static_cast<int>(this->last_wait_result));
                switch (this->last_wait_result)
                {
                case WaitForSocketResult::WSR_POLL_TIMEOUT:
                case WaitForSocketResult::WSR_DEVICE_TIMEOUT:
                case WaitForSocketResult::WSR_IN_PROGRESS_EXHAUSTED:
                    // Retryable: allow next attempt immediately
                    client.print_and_log("(%s) -> Retryable wait result, will retry (attempt %d)\n", client.gateway_id, attempt + 1);
                    continue;
                default:
                    // Non-retryable: stop retrying this node and move to next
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
    client.print_and_log("(%s) Building TX pmesh frame PAN ID = %02X%02X%02X%02X, SRC = %02X%02X%02X%02X, route_index = %d,hop = %d\n", client.gateway_id,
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
    client.print_and_log("(%s) pkt_type = %02X, hop_count = %d\n", client.gateway_id, pkt_type, hop);

    // Path / Dest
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
        client.print_and_log("(%s) Route paths in TX frame: ", client.gateway_id);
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
        client.print_and_log("TX frame too large!\n");
        this->client_tx_len = 0;
        return;
    }

    memcpy(this->client_tx_buffer, tx.data(), tx.size());
    this->client_tx_len = tx.size();

    // Debug print
    client.print_and_log("FINAL TX FRAME: ");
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
            client.print_and_log("[COMMAND TYPE] = 0x%02X\n", header->cmd_type);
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
                client.print_and_log("[DEST ADDRESS]: ");
                client.print_data_in_hex(this->addr_check_buffer, 4);
            }
        }
    }
}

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
        this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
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
    case 17:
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

    std::vector<PendingActivationRequest> pending_activation_requests;
    uint8_t buf[512] = {0};
    int len = 0;
    // Initialize request_id to invalid/default value
    int request_id = -1;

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

        // Convert the vector of bytes into a std::string for easier processing and
        // parsing
        std::string cmd_str(cmd_bytes_copy.begin(), cmd_bytes_copy.end());
        // Split the converted command string by ':' delimiter into individual
        // parts/fields
        std::vector<std::string> parts = client.split(cmd_str, ':');
        // Extract command from parts
        uint8_t download_data_type = 0;
        download_data_type = static_cast<uint8_t>(std::stoi(parts[4]));
        if (download_data_type != DATA_TYPE_METER_FIRMWARE_UPGRADE)
        {
            client.print_and_log("(%s) -> Unsupported download data type %d, skipping\n", client.gateway_id, download_data_type);
            continue;
        }

        // If the parts vector is non-empty and first part is not empty, convert
        // first part to integer request ID
        if (parts.size() > 0 && !parts[0].empty())
            request_id = std::stoi(parts[0]);

        this->filepath = parts[5];      // filepath is at index 5 based on command format
        this->firmware_file = parts[6]; // firmware filename is at index 6 based on command format
        if (!this->validate_file_path(request_id))
        {
            client.print_and_log("(%s) -> Firmware file validation failed, skipping request_id %d\n", client.gateway_id, request_id);
            client.Meter_Fuota_flag = 0; // Reset flag to allow future requests
            continue;
        }
        Store_packet_details(parts); // Extract and store PAN+Source and Meter Target MAC for later use in FUOTA sequence
        if (client.resume_ctx.active)
        {
            client.resume_ctx.request_id = request_id; // Store the current request ID in resume context for later use
            if (client.get_meter_fuota_status(client.resume_ctx.request_id, client.resume_ctx.last_status) == SUCCESS)
            {
                map_status_to_state(client.resume_ctx.last_status); // Resume from last known state
                client.print_and_log("(%s) -> Resuming FUOTA request_id %d from last known state %d\n", client.gateway_id, request_id, client.resume_ctx.last_status);
                this->sector_value = 0x100;
            }
            else
            {
                client.print_and_log("(%s) -> Failed to fetch last FUOTA status for request_id %d, starting from GATEWAY_PATH_SILENCE\n", client.gateway_id, request_id);
                this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE; // Start with silence state for on-demand FUOTA
            }
        }
        else
        {
            this->ondemand_fuota_state = FUOTA_STATE::GATEWAY_PATH_SILENCE; // Start with silence state for on-demand FUOTA
        }

        this->Meter_fuota_completed = false; // Reset completion flag for this request
        while (!this->Meter_fuota_completed)
        {
            // ===== (added by Amith KN 27/06/26) =====
            // Hold the channel lock for exactly ONE state transition (one
            // switch-case below) at a time, rather than for the whole
            // multi-state request. Activation is given priority over this
            // loop: the activation timer thread sets
            // client.activation_wants_comm and waits on this same mutex,
            // so releasing it after every single state — instead of only
            // after the entire request completes — is what lets an
            // overdue activation actually preempt an in-flight FUOTA
            // request between states, rather than waiting behind it.
            {
                std::unique_lock<std::mutex> comm_lock(client.meter_comm_mutex);
                if (client.gatewayStatus == DISCONNECTED)
                {
                    break; // Exit processing loop if gateway got disconnected during FUOTA processing
                }
                switch (this->ondemand_fuota_state)
                {
                case FUOTA_STATE::GATEWAY_PATH_SILENCE:
                    handle_meter_fuota_cancel(); // Check and handle any pending cancel requests at the start of each state to allow interruption before starting the state processing
                    client.print_and_log("(%s) -> State: GATEWAY_PATH_SILENCE\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 1); // Update DB with current state for this request
                    if (handle_gateway_silence(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during GATEWAY_PATH_SILENCE\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed.

                        client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 0); // Update DB with failure status for this state
                        break;
                    }

                    this->ondemand_fuota_state = FUOTA_STATE::NETWORK_SILENCE;
                    break;
                case FUOTA_STATE::NETWORK_SILENCE:
                    handle_meter_fuota_cancel(); // Check and handle any pending cancel requests at the start of each state to allow interruption before starting the state processing

                    client.print_and_log("(%s) -> State: NETWORK_SILENCE\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 1);
                    if (handle_target_and_network_silence(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during NETWORK_SILENCE\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed.

                        client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 0); // Update DB with failure status for this state
                        break;
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::KEY_COMMAND;
                    break;
                case FUOTA_STATE::KEY_COMMAND:
                    handle_meter_fuota_cancel(); // Check and handle any pending cancel requests at the start of each state to allow interruption before starting the state processing

                    client.print_and_log("(%s) -> State: KEY_COMMAND\n", client.gateway_id);
                    if (handle_key_command(buf, len) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during KEY_COMMAND\n", client.gateway_id);
                        client.dlms_meter_fuota_upload(request_id, NETWORK_SILENCE, 0); // Update DB with failure status for this state due to key command failure
                        this->Meter_fuota_completed = true;                             // Mark as completed to exit loop, even though it failed.
                        break;                                                          // For key command failure, we break without updating DB because it's an internal error rather than a state failure that the DB needs to track.
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::HOP_PARENT_READ;
                    break;
                case FUOTA_STATE::HOP_PARENT_READ:
                    handle_meter_fuota_cancel(); // Check and handle any pending cancel requests at the start of each state to allow interruption before starting the state processing
                    client.print_and_log("(%s) -> State: HOP_PARENT_READ\n", client.gateway_id);
                    if (handle_hop_parent_read(buf, len) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during HOP_PARENT_READ\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed.

                        client.dlms_meter_fuota_upload(request_id, PARENT_SET_FAILED, 0); // Update DB with failure status for this state
                        break;
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::SECTOR_READ;
                    break;
                case FUOTA_STATE::SECTOR_READ:
                    handle_meter_fuota_cancel(); // Check and handle any pending cancel requests at the start of each state to allow interruption before starting the state processing
                    client.print_and_log("(%s) -> State: SECTOR_READ\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, SECTOR_SIZE, 1);
                    if (handle_sector_read(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during SECTOR_READ\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed. Alternatively, could set a separate failure flag if we want to distinguish.

                        client.dlms_meter_fuota_upload(request_id, SECTOR_SIZE, 0); // Update DB with failure status for this state
                        break;
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT;
                    break;
                case FUOTA_STATE::FWIMAGE_OF_SECTOR_COUNT:
                    handle_meter_fuota_cancel(); // Check and handle any pending cancel requests at the start of each state to allow interruption before starting the state processing
                    client.print_and_log("(%s) -> State: FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, SEND_FIRMWAREINFO, 1);
                    if (handle_FW_sector_count_read(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during FWIMAGE_OF_SECTOR_COUNT\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed. Alternatively, could set a separate failure flag if we want to distinguish.

                        client.dlms_meter_fuota_upload(request_id, SEND_FIRMWAREINFO, 0); // Update DB with failure status for this state
                        break;
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::ERASE_FLASH;
                    break;
                case FUOTA_STATE::ERASE_FLASH:
                    handle_meter_fuota_cancel(); // Check and handle any pending cancel requests at the start of each state to allow interruption before starting the state processing
                    client.print_and_log("(%s) -> State: ERASE_FLASH\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, ERASEFLASH, 1);
                    if (handle_erase_flash(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during ERASE_FLASH\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed. Alternatively, could set a separate failure flag if we want to distinguish.

                        client.dlms_meter_fuota_upload(request_id, ERASEFLASH, 0); // Update DB with failure status for this state
                        break;
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_TRANSFER;
                    // this->ondemand_fuota_state = FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE;
                    break;
                case FUOTA_STATE::FW_IMAGE_TRANSFER:
                    handle_meter_fuota_cancel();
                    client.print_and_log("(%s) -> State: FW_IMAGE_TRANSFER\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, IMAGE_TRANSFER, 1);
                    if (handle_FW_image_transfer(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during FW_IMAGE_TRANSFER\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed. Alternatively, could set a separate failure flag if we want to distinguish.

                        client.dlms_meter_fuota_upload(request_id, IMAGE_TRANSFER, 0); // Update DB with failure status for this state
                        break;
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER;
                    break;
                case FUOTA_STATE::FW_IMAGE_ENDOF_PAGE_TRANSFER:
                    handle_meter_fuota_cancel();
                    client.print_and_log("(%s) -> State: FW_IMAGE_ENDOF_PAGE_TRANSFER\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, ENDOF_IMAGE_TF, 1);
                    if (handle_endof_image_transfer(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during FW_IMAGE_ENDOF_PAGE_TRANSFER\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed. Alternatively, could set a separate failure flag if we want to distinguish.

                        client.dlms_meter_fuota_upload(request_id, ENDOF_IMAGE_TF, 0); // Update DB with failure status for this state
                        break;
                    }
                    this->ondemand_fuota_state = FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE;
                    break;
                case FUOTA_STATE::NEW_FWIMAGE_CRC_CALCULATE:
                    handle_meter_fuota_cancel();

                    client.print_and_log("(%s) -> State: NEW_FWIMAGE_CRC_CALCULATE\n", client.gateway_id);
                    client.dlms_meter_fuota_upload(request_id, VERIFYIMAGE, 1);
                    if (handle_FW_image_crc_calculate(buf, len, request_id) == FAILURE)
                    {
                        client.print_and_log("(%s) -> FUOTA sequence failed during NEW_FWIMAGE_CRC_CALCULATE\n", client.gateway_id);
                        this->Meter_fuota_completed = true; // Mark as completed to exit loop, even though it failed. Alternatively, could set a separate failure flag if we want to distinguish.

                        client.dlms_meter_fuota_upload(request_id, VERIFYIMAGE, 0); // Update DB with failure status for this state
                        break;
                    }
                    // ===== (added by Amith KN 30/06/26) =====
                    // Phase 1 stops here. ACTIVATE_NEW_FWIMAGE is no longer issued
                    // inline per-request. Instead, every request in this batch must
                    // finish NEW_FWIMAGE_CRC_CALCULATE first; activation for all of
                    // them is then issued together, strictly in queue order, as a
                    // separate Phase 2 pass below (see "ACTIVATION PHASE 2" further
                    // down in this function). This request's hop count is captured
                    // here (from route_string, the same source
                    // handle_activate_new_FW_image() itself reads) so Phase 2 can
                    // stagger each request's activation timer by hop position
                    // (hop 0 -> T+20min, hop 1 -> T+21min, hop 2 -> T+22min, ...).
                    {
                        int crc_hop_count = 0;
                        std::vector<std::string> __crc_routes = client.split(this->route_string, ';');
                        if (!__crc_routes.empty())
                        {
                            std::vector<std::string> __crc_hop_parts = client.split(__crc_routes[0], '.');
                            if (__crc_hop_parts.size() == 2)
                            {
                                try
                                {
                                    crc_hop_count = std::stoi(__crc_hop_parts[0]);
                                }
                                catch (const std::exception &e)
                                {
                                    client.print_and_log("(%s) -> [WARN] Failed to parse hop count for req=%d: %s (defaulting hop=0)\n",
                                                         client.gateway_id, request_id, e.what());
                                    crc_hop_count = 0;
                                }
                            }
                        }
                        pending_activation_requests.push_back({request_id, parts, crc_hop_count});
                        client.print_and_log("(%s) -> [FUOTA] req_id=%d completed NEW_FWIMAGE_CRC_CALCULATE, hop=%d, queued for Phase-2 activation\n",
                                             client.gateway_id, request_id, crc_hop_count);
                    }
                    this->Meter_fuota_completed = true; // exit Phase-1 loop for this request; activation deferred to Phase 2
                    break;
                case FUOTA_STATE::ACTIVATE_NEW_FWIMAGE:
                    client.print_and_log("(%s) -> State: ACTIVATE_NEW_FWIMAGE (req=%d)\n", client.gateway_id, request_id);
                    continue; // Phase 2 activation is handled separately below, not inline per-request anymore
                default:
                    client.print_and_log("default\n");
                    break;
                }
            }
        }

        client.Meter_FUOTA.pop(); // Remove the processed command from the queue after completion (whether success or failure, since we've already updated DB with the appropriate status for this request)
    }

    // Sort pending activation requests by hop count descending (highest hop first)
    std::sort(pending_activation_requests.begin(), pending_activation_requests.end(),
              [](const PendingActivationRequest &a, const PendingActivationRequest &b)
              {
                  return a.hop_count > b.hop_count; // descending
              });

    // ===================== ACTIVATION PHASE 2 (added by Amith KN 28/06/26) =====================
    // All requests are activated in descending hop count order (highest hop first).
    // All requests that were queued together have now finished
    // NEW_FWIMAGE_CRC_CALCULATE (Phase 1, above). Issue ACTIVATE_NEW_FWIMAGE for
    // each of them now, strictly in the same order they were originally queued,
    // and schedule each one's activation timer staggered by hop count:
    //   hop 0 -> T+20min, hop 1 -> T+21min, hop 2 -> T+22min, ...
    // Requests are processed one at a time (this gateway has a single comm
    // channel), but each is independent: a failure on one request does not
    // block activation of the others still pending in this batch, unless the
    // gateway itself drops, in which case there is no channel left to use.
    if (!pending_activation_requests.empty() && client.gatewayStatus != DISCONNECTED)
    {
        client.print_and_log("(%s) -> [FUOTA] Phase 2: issuing ACTIVATE_NEW_FWIMAGE for %zu request(s), in queue order\n",
                             client.gateway_id, pending_activation_requests.size());
        // Determine max hop count (already computed before the loop)
        int maxHop = 0;
        for (const auto &p : pending_activation_requests)
        {
            if (p.hop_count > maxHop)
                maxHop = p.hop_count;
        }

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
            int activate_ret = FAILURE;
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
                {
                    client.dlms_meter_fuota_upload(pending.request_id, ACTIVATE_IMAGE, 0);
                }
                if (client.activation_wants_comm.load())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                continue;
            }

            const int base_minutes = 20;
            const int step_seconds = 30; // stagger step in seconds
            auto total_delay = std::chrono::minutes(base_minutes) + std::chrono::seconds((maxHop - pending.hop_count) * step_seconds);
            auto fire_time = std::chrono::steady_clock::now() + total_delay;

            client.dlms_meter_fuota_upload(pending.request_id, WAITING_OF_ACTIVATE_STS, 1);
            client.Activation_flag = 1;
            client.schedule_activation_at(pending.request_id, fire_time);

            client.print_and_log("(%s) -> [FUOTA] req_id=%d activated, activation timer set for %d minutes + %d seconds (hop=%d)\n",
                                 client.gateway_id, pending.request_id,
                                 base_minutes, (maxHop - pending.hop_count) * step_seconds,
                                 pending.hop_count);
        }
    }
    else
    {
        client.print_and_log("(%s) -> [FUOTA] ALL REQUESTS FAILED or GATEWAY DISCONNECTED, skipping Phase 2 activation\n", client.gateway_id);
    }
    // =================== END ACTIVATION PHASE 2 ===================

    if (!client.Activation_flag)
    {
        client.Meter_Fuota_flag = 0;
    }
    if (client.Meter_FUOTA.empty())
    {
        client.print_and_log("(%s) -> Meter FUOTA queue is now empty\n", client.gateway_id);
        client.resume_ctx.active = false;
        client.resume_ctx.request_id = -1;
        client.resume_ctx.last_status = -1;
    }
    if (client.Meter_Fuota_flag == 0)
        client.Update_odm_fuota_status_flag(client.gateway_id, 0, 0);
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
        unsilence_all_nodes(buf, len, request_id);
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

        unsilence_all_nodes(buf, len, request_id); // ← replaces entire for loop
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

        /* --- reset file position for each route attempt --- */
        fseek(this->fouta_read_fd, 0, SEEK_SET);
        this->page_count = 0;
        this->subpage_count = 0;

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

                        int max_sub = this->meter_max_sub_page_count;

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

                        client.meter_pkt_type = 0x06;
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
        return FAILURE; // or return FAILURE depending on context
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
                client.print_and_log("[RX] Activate FW status=0x%02X\n", rx_status);

                if (rx_status != 0x00)
                {
                    client.print_and_log("[❌ ERROR] Meter activation status read failed status=0x%04X\n",
                                         rx_status);
                    return FAILURE;
                }
            }
            client.print_and_log("[✅ SUCCESS] activate_status_read \n");
            result = SUCCESS;
            rx_done = true;
            break;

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
        bool invalid_resp = false; // ← track if any invalid response seen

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
            // Do NOT clear or return – just continue to the next node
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

//=================================RF Fuota Handlers=================================
/*
 * Parent Read for Target Node to verify the hop count and parent before starting the FUOTA process.
 * This function constructs and sends a Hop/Parent Read command to the target node using the current route information. It builds the PrettyMesh packet with the appropriate headers and payload, then copies it into the client transmission buffer for sending. The function also includes detailed logging for debugging purposes.
 */
int Fuota::parent_read_for_targetnode_at_rf_fuota_state(uint8_t *buf, int &len)
{
    client.print_and_log("(%s) -> %s\n", client.gateway_id, __FUNCTION__);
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
    client.print_and_log("(%s) Building TX for parent frame: pkt_type = %02X, hop_count = %d\n", client.gateway_id, pkt_type, hop);

    // Path / Dest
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
        client.print_and_log("(%s) Route paths in TX frame: ", client.gateway_id);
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

        int ret = (rxLen < 0) ? POLL_TIMEOUT : client.FUOTA_resp_validate(client.client_rx_buffer, client.buffer_rx_length);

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
                client.print_and_log("(%s) -> [ERROR] Invalid CMD received = %02X\n", client.gateway_id, cmd);
                ret = INVALID_RESPONSE;
                break;
            }

            if (status != 0x00)
            {
                client.print_and_log("(%s) -> [ERROR] Hop/Parent Read Failed | status = %02X\n", client.gateway_id, status);
                this->ondemand_fuota_update_status(FuotaProgStatus::PARENT_READ_FAILED, 0 /*failure*/, this->current_active_request_id.load());
                return FAILURE;
            }

            client.print_and_log("(%s) -> [PARENT_READ] TX hop = %d RX hop = %d PAN/SRC/DST validated\n", client.gateway_id, hop, rx_hop_count);

            // Hop count matches -> success
            if (hop == rx_hop_count)
            {
                client.print_and_log("(%s) -> [✅HOP COUNT MATCHED]\n", client.gateway_id);
                this->waiting_for_response = false;
                return SUCCESS;
            }
            else
            {
                client.print_and_log("(%s) -> [❌HOP COUNT MISMATCH] expected = %d rx = %d -> sending parent write\n", client.gateway_id, hop, rx_hop_count);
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
                client.print_and_log("(%s) -> [POLL_TIMEOUT] Retry %d/3\n", client.gateway_id, poll_retry);
                poll_retry++;
                this->waiting_for_response = false;
                client.poll_timeout = 12;
                client.set_recv_timeout_for_client(12);
                client.write_to_client(this->client_tx_buffer, this->client_tx_len);
                this->waiting_for_response = true;
                break;
            }
            client.print_and_log("(%s) -> [POLL_TIMEOUT] Retry limit reached\n", client.gateway_id);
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
        case COMMAND_IN_PROGRESS:
        {
            client.need_to_validate_src_addr = true;
            client.print_and_log("(%s) -> [INFO] Waiting for valid response (invalid/command-in-progress)\n", client.gateway_id);
            break;
        }

        default:
        {
            client.print_and_log("(%s) -> [WARNING] Unknown response received = %d\n", client.gateway_id, ret);
            done = true;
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
            return FAILURE;
        }

        int ret = (rxLen < 0) ? POLL_TIMEOUT : client.FUOTA_resp_validate(client.client_rx_buffer, client.buffer_rx_length);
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
            break;
        }
    }

    client.print_and_log("(%s) -> Parent write failed after retries\n", client.gateway_id);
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
        normal_queue_empty = client.RF_Meter_FUOTA.empty();
        resume_queue_empty = client.RFMeterFUOTA.empty();
    }
    if (normal_queue_empty && resume_queue_empty)
    {
        // Reset all FUOTA state variables, counters, file pointers, etc.
        this->stop_retry_context();
        fuota_imagetf_retry_count = 4;
        fuotaimagetf_alternate_count = 0;
        using_alternate_path = false;
        waiting_for_response = false;
        this->resume_fuota_flag = false; // Prevent resume logic from re-triggering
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
        // There are more requests, continue processing
        this->handle_fuota_completion();
    }
}
//=================================End RF Fuota Handlers=================================

#endif // __FUOTA_CPP__